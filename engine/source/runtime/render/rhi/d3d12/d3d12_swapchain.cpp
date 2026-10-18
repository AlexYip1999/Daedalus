//
// D3D12 后端：交换链与资源解析
//
// 【本文件实现 M2 的核心：DXGI flip-model 交换链】
//
// 分成两个部分：
//   1. 交换链生命周期（创建 / 重建 / 销毁 / Present）
//   2. 句柄解析（把 RHI 的 TextureHandle 映射回 D3D12 对象与描述符）
//
// 第二部分本来可以晚点做，但 M2 的 Transition / SetRenderTargets /
// ClearRenderTarget 都需要它 —— 没有解析就没有"整资源"的抽象，
// 那几个函数就只能收裸指针。所以它必须在这一步一起落地。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/render/rhi/d3d12/d3d12_device.hpp"
// 【这个包含是必需的，原因值得记下来】
//
// 本文件在 ResizeSwapChain / 设备销毁路径里有
// `m_frame_slots[slot].wrapper.reset()` —— 而 reset() 一个
// unique_ptr<D3D12CommandList> **需要完整类型**（否则 MSVC 报
// "can't delete an incomplete type"）。
//
// 也就是说：交换链在负责销毁命令列表。那是历史原因（M2 做交换链时
// 命令列表还是每帧重建的），而职责上它属于帧生命周期管理。
// 这处耦合是“为什么交换链要认识命令列表”的全部理由，
// 移除它需要先把命令列表的销毁搬回 D3D12Device。
// 记在这里，免得下次又有人以为这个包含是无用的。
#include "runtime/render/rhi/d3d12/d3d12_command_list.hpp"
#include "runtime/core/thread/thread_affinity.hpp"

#include <d3d12sdklayers.h>
#include <windows.h>

#include <cstdio>

namespace Daedalus::RHI
{

namespace
{
// DXGI 格式映射。目前只覆盖交换链与常见渲染目标用得到的。
// 【陷阱】flip model 不支持 B8G8R8A8 以外的 8 位格式作为后备缓冲；
// 用 R8G8B8A8_UNORM 会得到 DXGI_ERROR_INVALID_CALL，且不提示原因。
DXGI_FORMAT ToDXGIFormat(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::R8_UNORM: return DXGI_FORMAT_R8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case TextureFormat::B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case TextureFormat::R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        case TextureFormat::R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
        case TextureFormat::R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case TextureFormat::R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case TextureFormat::R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
        case TextureFormat::R32G32B32_FLOAT: return DXGI_FORMAT_R32G32B32_FLOAT;
        case TextureFormat::R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case TextureFormat::D32_FLOAT: return DXGI_FORMAT_D32_FLOAT;
        case TextureFormat::D24_UNORM_S8_UINT: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case TextureFormat::Unknown: return DXGI_FORMAT_UNKNOWN;
    }
    return DXGI_FORMAT_UNKNOWN;
}
}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 交换链创建
// ─────────────────────────────────────────────────────────────────────
SwapChainHandle D3D12Device::CreateSwapChain(const SwapChainDesc& desc)
{
    // 【D09：RenderOwner 档】调用点决定了它 —— 两种模式下它都跑在归属线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "CreateSwapChain"))
    {
        return {};
    }
    if (desc.native_window == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: native_window is null\n");
        return {};
    }

    // 【零尺寸必须在创建时也拒绝 —— 这条以前只在 Vulkan 侧和 resize 路径上有】
    //
    // D3D12 自己的 resize 路径早就有这一条（"窗口最小化时尺寸会是 0，
    // 交换链不允许 0 尺寸"），只有创建路径漏了。
    //
    // 【这一条的收益是**报错信息**，不是"拦住了一个本来会成功的调用" —— 实测修正】
    // 我一开始写下的理由是"DXGI 会把 0 解释成窗口客户区大小，于是静默建出一个
    // 尺寸不一致的交换链"。**那是错的**：把这一条检查注入掉之后实测，
    // 这台机器上 `CreateSwapChainForHwnd` 自己就失败了，返回
    // `0x80070005`（E_ACCESSDENIED），进程根本没走到记录尺寸那一步。
    //
    // 所以真实收益是：原来调用方看到的是一句**方向完全错误**的
    // "E_ACCESSDENIED"（它会让人去查窗口所有权 / 权限），现在是一句
    // "zero extent (0x0)"。这两者之间没有任何提示关系，而这类误导能把人
    // 带到很远的地方。
    //
    // 【顺带一条关于判据的实话】
    // 探针里那条 `!zero_chain.IsValid()` 断言**在本机不可证伪** ——
    // DXGI 自己也会拒绝，所以去掉我们的检查它照样通过。
    // 真正的判据是**日志里有没有那句 "zero extent"**，验收脚本查的正是它。
    // 把一条不可证伪的断言当成验证，是这一批差点犯下的错。
    if (desc.width == 0 || desc.height == 0)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateSwapChain: zero extent (%ux%u). DXGI's own failure for "
                     "this is E_ACCESSDENIED, which points at window ownership rather than at the "
                     "size -- so we report the actual reason. Vulkan refuses this too.\n",
                     desc.width,
                     desc.height);
        return {};
    }

    auto chain = std::make_shared<D3D12SwapChain>();
    chain->hwnd = static_cast<HWND>(desc.native_window);
    chain->width = desc.width;
    chain->height = desc.height;
    chain->buffer_count = (desc.buffer_count < 2) ? 2 : desc.buffer_count;
    chain->format = desc.format;
    chain->vsync = desc.vsync;

    // ── ① 检查是否支持 tearing ────────────────────────────────────
    //
    // 【必须检查，不能想当然】
    // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING 在驱动不支持时会让
    // CreateSwapChainForHwnd **直接失败**，而不是忽略这个标志。
    // 所以要先用 CheckFeatureSupport 问一次。
    {
        ComPtr<IDXGIFactory6> factory;
        if (SUCCEEDED(m_factory.As(&factory)))
        {
            BOOL allow_tearing = FALSE;
            if (SUCCEEDED(factory->CheckFeatureSupport(
                    DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof(allow_tearing))))
            {
                chain->allow_tearing = (allow_tearing != FALSE);
            }
        }
    }

    // ── ② 描述交换链 ──────────────────────────────────────────────
    DXGI_SWAP_CHAIN_DESC1 swap_desc{};
    swap_desc.Width = desc.width;
    swap_desc.Height = desc.height;
    swap_desc.Format = ToDXGIFormat(desc.format);
    swap_desc.Stereo = FALSE;
    // flip model 不支持 MSAA —— 采样数必须是 1。多重采样要靠离屏目标自己做。
    swap_desc.SampleDesc = {1, 0};
    swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_desc.BufferCount = chain->buffer_count;
    // FLIP_DISCARD 是现代唯一正确选择：不保留上一帧内容，且没有旧的
    // DXGI_SWAP_EFFECT_DISCARD 那次隐式拷贝。
    swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap_desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    swap_desc.Scaling = DXGI_SCALING_STRETCH;
    swap_desc.Flags = 0;
    if (chain->allow_tearing && !desc.vsync)
    {
        swap_desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    // ── 【试过并撤回：DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT】
    //
    // 加它是为了给"销毁前等到 Present 排空"提供手段（见 known-issue 文档里
    // 建议的下一步第 4 条）。动机是：`WaitIdle()` 等的是我们自己 Signal 的
    // fence，而 Present 是 DXGI 内部的异步操作，不经过我们的 fence。
    //
    // 【结果：既无效，又有害】
    //   * 退出仍然崩 —— 加了等待、而且等待**成功返回**（没有超时），
    //     崩溃点依然是 `chain.reset()`
    //   * resize 路径**坏了** —— 之前 "a frame renders after resize" 是 ok，
    //     加了之后那次断言不再通过
    //
    // 所以它被完整撤回。这里留一条记录，而不是悄悄删掉 ——
    // "试过 X，它不行，原因是 Y" 与 "没试过 X" 对下一个人的价值完全不同。
    //
    // 【它同时暴露了一个真问题，那个问题留下了】
    // `ResizeBuffers` 的 Flags 参数语义是"新交换链的 flags"而**不是增量**，
    // 传少了会静默丢掉创建时的 flag。原来那里是现算的
    // `allow_tearing && !vsync ? ALLOW_TEARING : 0`。这个隐患是独立于本次
    // 实验的，修法见 `chain.create_flags` 的说明。
    chain->create_flags = swap_desc.Flags;

    if (swap_desc.Format == DXGI_FORMAT_UNKNOWN)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: unsupported format\n");
        return {};
    }

    // ── ③ 创建交换链 ──────────────────────────────────────────────
    //
    // 【第一个参数是命令队列，不是设备】
    // DXGI 需要队列来调度呈现。而 IDXGIFactory6 不继承
    // IDXGIFactory2 的 CreateSwapChainForHwnd 吗？继承 —— 但需要通过
    // IDXGIFactory2* 调用，因为该方法的声明在 IDXGIFactory2 上。
    {
        ComPtr<IDXGIFactory2> factory2;
        if (FAILED(m_factory.As(&factory2)))
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: factory has no IDXGIFactory2\n");
            return {};
        }

        ComPtr<IDXGISwapChain1> swap_chain1;
        const HRESULT hr =
            factory2->CreateSwapChainForHwnd(m_command_queue.Get(),  // ← 命令队列
                                             chain->hwnd,
                                             &swap_desc,
                                             nullptr,  // 全屏描述，窗口模式传 nullptr
                                             nullptr,  // 输出限制，传 nullptr 用默认
                                             &swap_chain1);

        if (FAILED(hr))
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] CreateSwapChainForHwnd failed (hr=0x%08lX).\n"
                         "             Most likely causes: format not supported by flip model\n"
                         "             (only B8G8R8A8_* works), or an invalid HWND.\n",
                         static_cast<unsigned long>(hr));
            return {};
        }

        if (FAILED(swap_chain1.As(&chain->swap_chain)))
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: no IDXGISwapChain3\n");
            return {};
        }

        // ── 【已撤回的实验】帧延迟等待对象 ─────────────────────────
        //
        // 这里曾经取 `GetFrameLatencyWaitableObject()` 并
        // `SetMaximumFrameLatency(1)`，为的是在销毁前能等到 Present 排空。
        // 它需要创建时的 `FRAME_LATENCY_WAITABLE_OBJECT` flag ——
        // 那个 flag 现在也一起撤回了，理由是"没修好崩溃，却弄坏了 resize"。
        // 完整记录见上面 `swap_desc.Flags` 那段注释。
    }

    // ── ④ 关掉 Alt+Enter 全屏 ─────────────────────────────────────
    //
    // 不做这一步，Alt+Enter 会绕过我们的 resize 逻辑直接改交换链，
    // 表现是"按下 Alt+Enter 之后画面卡死或崩溃"，而调试层不报错。
    {
        ComPtr<IDXGIFactory2> factory2;
        if (SUCCEEDED(m_factory.As(&factory2)))
        {
            factory2->MakeWindowAssociation(chain->hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
    }

    // ── ⑤ 取出后备缓冲并建 RTV ────────────────────────────────────
    //
    // 【为什么要一次全取出来，而不是每帧 GetBuffer】
    // GetBuffer 每次都增加引用计数。每帧调两次而不释放就是一路泄漏，
    // 而且要到显存耗尽才暴露。
    //
    // 【为什么每个缓冲一个 RTV，而不是一个 RTV 每帧重指】
    // flip model 下 GetCurrentBackBufferIndex() 每帧可能不同（轮转）。
    // RTV 是按缓冲下标建的，渲染时用当前下标的那个。
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        // 非着色器可见：RTV 只被命令列表的 OM 阶段使用，不需要被着色器采样。
        // 开成 SHADER_VISIBLE 会白白占用一个描述符堆名额。
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_desc.NumDescriptors = chain->buffer_count;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        heap_desc.NodeMask = 0;

        if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&chain->rtv_heap))))
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: RTV heap creation failed\n");
            return {};
        }

        const UINT rtv_size =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_CPU_DESCRIPTOR_HANDLE handle = chain->rtv_heap->GetCPUDescriptorHandleForHeapStart();

        chain->back_buffer_handles.resize(chain->buffer_count);

        // 【交换链在池里的下标 —— 后备缓冲条目要用它反查回来】
        // 取的是"即将 push 进去"的位置。
        const uint32_t swap_chain_index = static_cast<uint32_t>(m_swap_chains.size());

        chain->swap_chain_index = swap_chain_index;

        for (uint32_t i = 0; i < chain->buffer_count; ++i)
        {
            // ── 后备缓冲直接建成纹理池条目 ───────────────────────
            //
            // 原来这里是"五套数组各填一遍"，句柄还得手工分配
            // （`m_next_handle_index++`）。现在池负责分配句柄与世代，
            // 而资源、RTV、状态、尺寸全都落在这一个条目里 ——
            // 它们天然同步，不存在"漏改一处"的可能。
            D3D12TextureEntry entry;
            if (FAILED(chain->swap_chain->GetBuffer(i, IID_PPV_ARGS(&entry.resource))))
            {
                std::fprintf(stderr, "[RHI][D3D12] CreateSwapChain: GetBuffer(%u) failed\n", i);
                return {};
            }

            entry.rtvs.push_back(handle);
            m_device->CreateRenderTargetView(entry.resource.Get(), nullptr, handle);
            handle.ptr += rtv_size;

            entry.info.width = desc.width;
            entry.info.height = desc.height;
            entry.info.depth = 1;
            entry.info.mip_levels = 1;
            entry.info.array_size = 1;
            entry.info.format = desc.format;
            entry.info.is_valid = true;
            entry.info.current_state = ResourceState::Present;

            entry.state = ResourceState::Present;
            entry.name = "SwapChain::BackBuffer[" + std::to_string(i) + "]";
            entry.is_back_buffer = true;
            entry.swap_chain_index = swap_chain_index;

            chain->back_buffer_handles[i] = AddTexture(std::move(entry));
        }
    }

    if (m_caps.debug_layer_enabled)
    {
        for (uint32_t i = 0; i < chain->buffer_count; ++i)
        {
            const std::wstring name =
                L"Daedalus::SwapChain::BackBuffer[" + std::to_wstring(i) + L"]";
            D3D12TextureEntry* entry = m_textures.Get(chain->back_buffer_handles[i]);
            if (entry != nullptr && entry->resource != nullptr)
            {
                entry->resource->SetName(name.c_str());
            }
        }
    }

    m_swap_chains.push_back(chain);
    m_active_swap_chain = chain.get();

    std::printf("[RHI][D3D12] swap chain created: %ux%u, %u buffers, %s, vsync=%s, tearing=%s\n",
                desc.width,
                desc.height,
                chain->buffer_count,
                ToString(desc.format),
                desc.vsync ? "on" : "off",
                chain->allow_tearing ? "supported" : "unsupported");

    return SwapChainHandle{static_cast<uint32_t>(m_swap_chains.size() - 1), 1};
}

// ─────────────────────────────────────────────────────────────────────
// 释放交换链持有的后备缓冲引用
//
// 【它是同一份"释放引用清单"的唯一实现】
// `ResizeSwapChain`（重建前）与 `DestroySwapChain`（销毁前）需要做的事
// 完全一样，所以必须共用这一份 —— 抄成两份就会漏项，而这一次漏的
// 恰好是那个从不 resize 的程序才会走到的路径。
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::ReleaseBackBufferReferences(D3D12SwapChain& chain)
{
    // ── 先排空队列：等**包括 Present 在内**的工作全部结束 ──────────
    //
    // 【为什么调用方已经 WaitIdle 过了，这里还要再做一次】
    //
    // `WaitIdle()` 等的是我们自己的 fence，而 `EndFrame` 的顺序是
    // 「提交 → **Signal** → Present」—— Signal 在 Present **之前**。
    // 那个顺序对帧循环是正确的（BeginFrame 不该顺带把呈现也等了，
    // 否则 N-buffering 的 CPU/GPU 重叠就没了），代价是
    // **fence 从来不覆盖 Present**。
    //
    // 所以 WaitIdle 返回 ≠ Present 结束。而 Present 是 DXGI 的操作，
    // 它同样引用后备缓冲 —— 在那之后释放后备缓冲/析构交换链，
    // DXGI 会看到"资源仍在使用"并直接终止进程（退出码 2173）。
    //
    // `DrainQueue()` 再 Signal 一次并等待；因为 Signal **队列有序**，
    // 它排在已入队的 Present 之后，所以等到它就等于等到 Present 收尾。
    //
    // 【放在这个函数里，而不是放在两个调用方里】
    // 这是共享的"释放引用"入口，`ResizeSwapChain` 与 `DestroySwapChain`
    // 都经过它。放在这里，"排空"就不可能只在其中一条路径上生效 ——
    // 而那正是这个函数上一次漏掉释放时踩过的坑。
    DrainQueue();

    for (TextureHandle& back_buffer : chain.back_buffer_handles)
    {
        D3D12TextureEntry released;
        m_textures.Release(back_buffer, released);
        // released 在这里析构 -> 里面的 ComPtr 释放 DXGI 资源引用
    }
    chain.back_buffer_handles.clear();

    // RTV 是对后备缓冲的**视图**，描述符堆内部也持有对底层资源的引用。
    // 只释放资源而不放堆，DXGI 在销毁/重建后备缓冲时仍会看到引用计数不为零。
    chain.rtv_heap.Reset();
}

// ─────────────────────────────────────────────────────────────────────
// 交换链创建
// ─────────────────────────────────────────────────────────────────────

void D3D12Device::DestroySwapChain(SwapChainHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "DestroySwapChain"))
    {
        return;
    }
    if (!handle.IsValid() || handle.index >= m_swap_chains.size())
    {
        return;
    }

    // ── 为什么这里必须先把分配器回收掉 ───────────────────────────
    //
    // 【根因，靠崩溃转储定位】命令分配器**持有它所记录过的后备缓冲的引用**。
    // 而分配器的生命周期比交换链长（它按 frame slot 存活，贯穿整个设备生命期）。
    // 于是交换链析构、要释放后背缓冲时，分配器仍然存在且被判定为"在使用中"：
    //
    //     dxgi!CDXGISwapChain::DestroyBackBuffers
    //     dxgi!CD3D12Resource::~CD3D12Resource
    //     D3D12SDKLayers!NDebug::CDeviceChild<ID3D12CommandAllocator>::VerifyNotInUse
    //     D3D12SDKLayers!NDebug::ReportCorruption   <- 直接抛异常终止进程
    //
    // 表现是退出码 0x0000087D，没有任何可读错误信息。
    //
    // 【修法】先等 GPU 停下、关掉命令列表，然后 Reset 分配器把它们
    // 与后备缓冲的关系切断，最后才让交换链去析构。
    // 这与 ResizeSwapChain 是同一个问题的两个面 —— 那里是"重建前"，
    // 这里是"销毁前"。
    WaitIdle();

    for (uint32_t slot = 0; slot < m_frames_in_flight && slot < m_frame_slots.size(); ++slot)
    {
        D3D12FrameSlot& s = m_frame_slots[slot];
        if (s.list && s.state->is_open)
        {
            s.list->Close();
            s.state->is_open = false;
        }
        s.wrapper.reset();
        s.list.Reset();

        // Reset 而不是释放：分配器要继续为后续帧服务，
        // 而且释放它同样会撞上 VerifyNotInUse（见 ResizeSwapChain 的说明）。
        s.allocator->Reset();
    }

    // 【不是立即释放】
    // GPU 可能还在引用后备缓冲。交给退役队列，第 N + frames_in_flight 帧后释放。
    // 立即 Reset() 是最经典的一类 use-after-free，而且往往几十帧后才崩。
    std::shared_ptr<D3D12SwapChain> chain = m_swap_chains[handle.index];
    m_swap_chains[handle.index].reset();

    if (m_active_swap_chain == chain.get())
    {
        m_active_swap_chain = nullptr;
    }

    if (!chain)
    {
        return;
    }

    // ── 释放后备缓冲引用（这里曾经漏掉，是退出崩溃的根因）─────────
    //
    // 【为什么必须在交给退役队列**之前**做】
    //
    // 退役队列里那个 lambda 只 `chain.reset()` —— 它释放的是**交换链**，
    // 不碰纹理池里的条目。而那些条目的 `ComPtr` 同样持有后备缓冲的引用。
    //
    // 漏掉这一步的症状（调试器里的完整栈）：
    //     D3D12TextureEntry::~D3D12TextureEntry
    //     ResourcePool<D3D12TextureEntry,TextureTag>::~ResourcePool
    //     D3D12Device::~D3D12Device          <- 崩溃在这里
    // 即：后备缓冲的引用活到了**设备析构**，比交换链还晚，
    // 而释放它的路径上 DXGI 已经不能再接受"资源仍被引用"。
    //
    // 【为什么以前只有 ResizeSwapChain 有这段】
    // 因为写它是为了修 resize 的崩溃，而 `rhi_clear` 这类程序从不 resize ——
    // 于是那条路径上的同一个缺陷没有任何东西去暴露它。
    // 这与本项目其它几次事故同一个形态：**修好一条路径不等于修好了机制。**
    ReleaseBackBufferReferences(*chain);

    // ── 诊断：销毁前量出每个后备缓冲还剩几个引用 ──────────────────
    //
    // 【测量结果：三个后备缓冲都是 2 = 干净】
    //
    // 这是本项目**第一次**在销毁路径上拿到这个数（之前只在 resize 路径上量过）。
    // 它推翻了一整类假设：**后备缓冲并没有被谁额外握着**。
    // `known-issue-dxgi-teardown.md` 里那九个"次序"方向的猜测，
    // 以及"纹理池条目泄漏引用"这个我刚修掉的真实缺陷，都不是本次崩溃的原因
    // —— 后者是真的（live_textures 从非 0 变成 0），但它不是这一个崩溃。
    //
    // 保留这段代码的理由：它把"谁还握着引用"从猜测变成数字，
    // 而下一个读到这里的人应当先看这个数，而不是先想一个假设。
    // 代价是每次销毁多三次 GetBuffer/AddRef/Release —— 在销毁路径上可忽略。
    if (chain->swap_chain)
    {
        for (uint32_t i = 0; i < chain->buffer_count; ++i)
        {
            ComPtr<ID3D12Resource> probe;
            if (SUCCEEDED(chain->swap_chain->GetBuffer(i, IID_PPV_ARGS(&probe))) && probe)
            {
                const ULONG refs = probe->AddRef();
                probe->Release();
                std::fprintf(stderr,
                             "[RHI][D3D12] DestroySwapChain: back_buffer[%u] refcount=%lu "
                             "(2 means clean; anything higher is an outstanding reference)\n",
                             i,
                             static_cast<unsigned long>(refs));
            }
        }
        std::fflush(stderr);
    }

    // 交换链必须在窗口销毁之前释放 —— 否则 DXGI 会在窗口没了之后
    // 还想往里画，退出时崩溃。
    RetireObject(
        [chain]() mutable
        {
            chain.reset();
        });
}

// ─────────────────────────────────────────────────────────────────────
// 交换链重建
//
// 【顺序不能错，而且"释放引用"的范围比想象的广】
//
// 这一步实际踩过坑，崩溃栈如下（D3D12 调试层直接抛异常终止进程，
// 连日志都没来得及打，退出码 2173 = 0x0000087D）：
//
//     dxgi!CDXGISwapChain::DestroyBackBuffers
//     dxgi!CDXGISwapChain::ResizeBuffers
//     rhi_probe!Daedalus::RHI::D3D12Device::ResizeSwapChain
//
// 原因：我释放了 back_buffers 自己持有的引用，但**命令分配器与命令列表
// 仍然活着** —— 它们同样引用着后备缓冲。DXGI 检测到"后备缓冲仍在使用"，
// 调试层报 corruption。
//
// 所以正确顺序里，"释放引用"要覆盖全部持有者：
//   ① WaitIdle()                     等 GPU 停下
//   ② 释放本帧的命令列表与包装对象     它们引用着命令分配器
//   ③ 释放命令分配器                  它们引用着后备缓冲
//   ④ 释放后备缓冲引用
//   ⑤ ResizeBuffers
//   ⑥ 重新取缓冲、重建 RTV
//
// 【教训】"释放引用"不是一句话，而是一份清单。
// 每引入一个持有资源的对象，这份清单就要多一项 —— 而漏项的表现
// 往往是一个与真实原因无关的 HRESULT。
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::ResizeSwapChain(SwapChainHandle handle, uint32_t width, uint32_t height)
{
    // 【D09：RenderOwner 档】调用点决定了它 —— 两种模式下它都跑在归属线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "ResizeSwapChain"))
    {
        return;
    }
    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return;
    }
    if (width == 0 || height == 0)
    {
        // 窗口最小化时尺寸会是 0。交换链不允许 0 尺寸，直接跳过。
        return;
    }

    D3D12SwapChain& chain = *m_swap_chains[handle.index];

    // ① 等 GPU 停下。所有后备缓冲的引用都必须已经不被 GPU 使用。
    WaitIdle();

    // ② 在**保持分配器与列表存活**的前提下，走一遍完整的重置序列。
    //
    //    【为什么不是"释放再重建"】
    //    试过释放帧槽里的分配器再重建，结果是调试层在
    //    ID3D12CommandAllocator::FinalRelease 里抛 VerifyNotInUse 直接
    //    终止进程（0x0000087D）。原因：分配器的释放**必须**有配对的
    //    重置序列，而且命令列表必须活着参与其中 —— 单纯的
    //    ComPtr::Reset() 不构成合法回收。
    //
    //    改成"Reset 而不是释放"之后：
    //      - 销毁的对象少得多，出错面也小得多
    //      - 分配器仍然是有效的 D3D12 对象，语义上也没有问题
    //
    //    【顺序】先把列表关掉（如果还开着），再 Reset 分配器，最后丢弃列表。
    //    Reset 需要该分配器上没有正在录制的列表。
    for (uint32_t slot = 0; slot < m_frames_in_flight; ++slot)
    {
        D3D12FrameSlot& s = m_frame_slots[slot];
        if (s.list && s.state->is_open)
        {
            s.list->Close();
            s.state->is_open = false;
        }
        s.wrapper.reset();
        s.list.Reset();

        // GPU 已停（step 1），所以这里 Reset 是安全的。
        // 失败只打印不中断 —— 后续的 ResizeBuffers 会给出更明确的错误。
        const HRESULT reset_hr = s.allocator->Reset();
        if (FAILED(reset_hr))
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] ResizeSwapChain: allocator[%u] Reset failed (hr=0x%08lX)\n",
                         slot,
                         static_cast<unsigned long>(reset_hr));
        }
    }

    // ③ 释放我们自己持有的后备缓冲引用，以及 RTV 描述符堆。
    //    【为什么 RTV 堆也要放掉】
    //    RTV 是对后备缓冲的**视图**，描述符堆内部持有对底层资源的引用。
    //    只释放资源而不放堆，DXGI 在 ResizeBuffers 里销毁后背缓冲时
    //    仍会看到引用计数不为零 —— 表现就是调试层报 CORRUPTION 并直接
    //    终止进程（0x0000087D），没有任何可读的错误信息。
    //
    //    【为什么这段现在是一个函数调用】
    //    它原来在这里展开写，而 `DestroySwapChain` 需要做**完全一样的事**
    //    却没有 —— 因为这段是为了修 resize 的崩溃才写的，而销毁路径上的
    //    同一个缺陷没有任何东西去暴露它（`rhi_clear` 从不 resize）。
    //    提取成 `ReleaseBackBufferReferences` 之后，两处共用一份清单，
    //    漏项在结构上不再可能。
    ReleaseBackBufferReferences(chain);

    // ⑤ 重建。RTV 堆不用重建，但里面的描述符在取回新缓冲后要重新创建。
    //
    //    【在调用前先把调试层的消息队列清空并在失败后读出来】
    //    调试层抛异常终止进程时，消息是写进 InfoQueue 的 ——
    //    读它比从崩溃栈反推可靠得多。踩这个坑时靠栈查了很久，
    //    而调试层其实早就写清楚了原因。
    if (m_info_queue)
    {
        m_info_queue->ClearStoredMessages();
    }

    // ⑤-0 【诊断：直接量出每个后备缓冲的引用计数】
    //
    // ResizeBuffers 在"仍有未释放的后备缓冲引用"时会**直接终止进程**
    // （CORRUPTION，没有 HRESULT、没有调试层消息）。所以"到底是谁还握着
    // 引用"这个问题没法靠读代码回答 —— 靠读代码我们已经猜错了五次
    // （见上面那段"已经排除的"清单）。
    //
    // GetBuffer 会 AddRef，所以测出来的计数里包含我们自己这一次：
    //     干净的计数 = 2（GetBuffer 的 1 + 下面 AddRef 的 1）
    //     大于 2 就说明**还有别人握着**，差值就是多出来的引用数。
    //
    // 【为什么这个方法比继续猜强】它把"猜"换成了"数"：
    // 猜错五次之后该换手段了，而不是猜第六次。
    for (uint32_t i = 0; i < chain.buffer_count; ++i)
    {
        ComPtr<ID3D12Resource> probe;
        if (SUCCEEDED(chain.swap_chain->GetBuffer(i, IID_PPV_ARGS(&probe))) && probe)
        {
            const ULONG refs = probe->AddRef();
            probe->Release();
            std::fprintf(stderr,
                         "[RHI][D3D12] ResizeSwapChain: back_buffer[%u] refcount=%lu "
                         "(2 means clean; anything higher is an outstanding reference)\n",
                         i,
                         static_cast<unsigned long>(refs));
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] ResizeSwapChain: GetBuffer(%u) failed -- cannot measure\n",
                         i);
        }
    }
    if (chain.depth_buffer)
    {
        const ULONG refs = chain.depth_buffer->AddRef();
        chain.depth_buffer->Release();
        std::fprintf(stderr,
                     "[RHI][D3D12] ResizeSwapChain: depth_buffer refcount=%lu\n",
                     static_cast<unsigned long>(refs));
    }
    std::fflush(stderr);

    const HRESULT hr = chain.swap_chain->ResizeBuffers(
        chain.buffer_count,
        width,
        height,
        ToDXGIFormat(chain.format),
        // 【必须传创建时的 flags，而不是现算一个】
        //
        // 这里的 Flags 语义是"新交换链的 flags"，**不是增量**。
        // 原来是现算的 `allow_tearing && !vsync ? ALLOW_TEARING : 0`，
        // 于是任何**创建时**加的 flag 都会在第一次 resize 之后静默消失 ——
        // 包括我们用来避免退出崩溃的 FRAME_LATENCY_WAITABLE_OBJECT，
        // 以及 vsync 开启时本来该保留的 ALLOW_TEARING。
        //
        // 不报错、只是行为变了，所以这种分叉极难归因：resize 之后
        // "退出又崩了"，而代码里看不出 resize 与退出有任何关系。
        chain.create_flags);

    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] ResizeBuffers failed (hr=0x%08lX)\n",
                     static_cast<unsigned long>(hr));
    }

    // 无论成败都把调试层消息打出来 —— D3D12 调试层的诊断信息
    // 一向比 HRESULT 具体得多。
    if (m_info_queue)
    {
        const UINT64 count = m_info_queue->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i)
        {
            SIZE_T length = 0;
            if (FAILED(m_info_queue->GetMessage(i, nullptr, &length)) || length == 0)
            {
                continue;
            }
            std::vector<char> buffer(length);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (SUCCEEDED(m_info_queue->GetMessage(i, message, &length)))
            {
                std::fprintf(stderr,
                             "[D3D12][%s] %.*s\n",
                             message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION"
                             : message->Severity == D3D12_MESSAGE_SEVERITY_ERROR    ? "ERROR"
                                                                                    : "other",
                             static_cast<int>(message->DescriptionByteLength > 0
                                                  ? message->DescriptionByteLength - 1
                                                  : 0),
                             message->pDescription);
            }
        }
    }

    if (FAILED(hr))
    {
        return;
    }

    chain.width = width;
    chain.height = height;

    // ⑥ 重建 RTV 堆与描述符，并重新取回后备缓冲。
    //
    //    上一步把堆放掉了（它引用着旧的后备缓冲），这里必须重建 ——
    //    否则 GetRTV 会拿到空堆并把 viewport 尺寸算成 1x1，
    //    表现是"什么都没画出来"且调试层不报错。
    //
    //    分配器与命令列表保持存活（只 Reset 不释放），所以不需要重建它们。
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_desc.NumDescriptors = chain.buffer_count;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        heap_desc.NodeMask = 0;

        if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&chain.rtv_heap))))
        {
            std::fprintf(stderr, "[RHI][D3D12] ResizeSwapChain: RTV heap recreation failed\n");
            return;
        }
    }

    const UINT rtv_size =
        m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = chain.rtv_heap->GetCPUDescriptorHandleForHeapStart();

    chain.back_buffer_handles.resize(chain.buffer_count);

    for (uint32_t i = 0; i < chain.buffer_count; ++i)
    {
        D3D12TextureEntry entry;
        if (FAILED(chain.swap_chain->GetBuffer(i, IID_PPV_ARGS(&entry.resource))))
        {
            std::fprintf(stderr, "[RHI][D3D12] ResizeSwapChain: GetBuffer(%u) failed\n", i);
            return;
        }

        // 与 CreateSwapChain 同样的形态：一个条目承载
        // 资源 / RTV / 状态 / 尺寸，句柄由池分配。
        entry.rtvs.push_back(rtv);
        m_device->CreateRenderTargetView(entry.resource.Get(), nullptr, rtv);
        rtv.ptr += rtv_size;

        // 重建后所有缓冲的内容都无效了，状态回到 Present
        entry.state = ResourceState::Present;
        entry.info.current_state = ResourceState::Present;

        // 尺寸也要更新 —— SetRenderTargets 从这里取 viewport
        entry.info.width = width;
        entry.info.height = height;

        // ── 【这一段是补的：ResizeSwapChain 建出的条目以前永远是 format 0】──
        //
        // `CreateSwapChain`（本文件 :305-312）设了六项：
        //     width / height / depth / mip_levels / array_size / format / is_valid
        // 而这里原来只设了 width / height / is_valid / current_state ——
        // **`format` 从来没被设过**，它保持默认值 0。
        //
        // 后果是一个很难归因的报错链（2026-10 实现 D15 的判据时实测撞到）：
        //
        //     [RHI][D3D12] cannot compute a row pitch for texture format 0
        //                  -- it has no defined byte size.
        //     [RHI][D3D12] CreateBuffer: size is 0
        //
        // 也就是"回读缓冲建不出来"，而报错指向**纹理格式**与**缓冲大小**，
        // 与真正的原因（resize 少填了几个字段）完全脱节。
        //
        // 【为什么它一直没被发现】因为 `ResizeSwapChain` 只有
        // `--swapchain-probe` 直接调过（硬编码尺寸），而**没有任何一条
        // 真实路径调用过 `Resize`** —— 那条验的是"resize 之后能 Present"，
        // 不碰 `info` 的字段。这正是 D15 的形状："代码存在但从未被走过"。
        //
        // 【为什么现在把四项都补上，而不是只补 format】
        // `depth` / `mip_levels` / `array_size` 同样是创建路径设了、
        // 这里没设的字段。今天没人读它们（后备缓冲是 2D、单 mip、单层），
        // 但"创建路径与重建路径必须设置同一组字段"是一条**结构性**要求 ——
        // 只补被撞到的那一个，就是把下一次同样的坑留着。
        // 两处现在逐字段对应，`CreateSwapChain` 那边加字段时这里会显眼地缺一块。
        entry.info.depth = 1;
        entry.info.mip_levels = 1;
        entry.info.array_size = 1;
        entry.info.format = chain.format;
        entry.info.is_valid = true;

        entry.is_back_buffer = true;
        entry.swap_chain_index = chain.swap_chain_index;
        entry.name = "SwapChain::BackBuffer[" + std::to_string(i) + "]";
        chain.back_buffer_handles[i] = AddTexture(std::move(entry));
    }

    std::printf("[RHI][D3D12] swap chain resized to %ux%u\n", width, height);
}

// ─────────────────────────────────────────────────────────────────────
// Present
//
// 【为什么 Present 属于 EndFrame，而不是暴露给上层】
// "什么时候呈现"是帧生命周期的一部分，和"什么时候等待 fence"是同一类决定。
// 把它暴露给上层，就会出现"忘了 Present"和"Present 了两次"这类错误 ——
// 而它们没有任何编译期或运行期检查能拦住。
// ─────────────────────────────────────────────────────────────────────
bool D3D12Device::PresentSwapChain()
{
    if (m_active_swap_chain == nullptr || !m_active_swap_chain->swap_chain)
    {
        return true;  // 没有交换链（例如只跑探针）不算失败
    }

    D3D12SwapChain& chain = *m_active_swap_chain;

    UINT sync_interval = chain.vsync ? 1 : 0;
    UINT flags = 0;
    // tearing 只在不同步时才有意义。两者搭配错了 Present 会失败。
    if (!chain.vsync && chain.allow_tearing)
    {
        flags |= DXGI_PRESENT_ALLOW_TEARING;
    }

    const HRESULT hr = chain.swap_chain->Present(sync_interval, flags);

    // ── 返回值必须分类处理，不能一概忽略 ─────────────────────────
    //
    // 【DXGI_STATUS_OCCLUDED 不是错误】
    // 它是 S 开头的成功码：窗口被遮挡（最小化、被完全覆盖），
    // DXGI 建议停止渲染直到恢复。当成失败会让程序在最小化时直接退出。
    //
    // 【DEVICE_REMOVED / DEVICE_RESET 必须区别对待】
    // 这是 TDR（显卡驱动超时重置）或驱动崩溃之后的状态。设备已经死了，
    // 继续提交命令没有任何意义，唯一正确的做法是重建设备。
    // 静默忽略它，表现是"画面卡住但程序还在跑"，非常难查。
    if (hr == DXGI_STATUS_OCCLUDED)
    {
        return true;
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
    {
        const HRESULT reason = m_device->GetDeviceRemovedReason();
        std::fprintf(stderr,
                     "[RHI][D3D12] DEVICE REMOVED during Present (hr=0x%08lX, reason=0x%08lX).\n"
                     "             The device is dead; recreating it is the only correct\n"
                     "             recovery. This engine does not do that yet -- exiting.\n",
                     static_cast<unsigned long>(hr),
                     static_cast<unsigned long>(reason));
        m_device_lost = true;
        return false;
    }

    if (FAILED(hr))
    {
        std::fprintf(
            stderr, "[RHI][D3D12] Present failed (hr=0x%08lX)\n", static_cast<unsigned long>(hr));
        return false;
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 句柄解析
//
// 这一层存在的唯一理由是：让 CommandList 的接口收 TextureHandle 而不是
// ID3D12Resource*。没有它，"整资源粒度的 Transition"就只能收裸指针，
// 抽象层立刻破功。
//
// ─────────────────────────────────────────────────────────────────────
// 句柄解析
//
// 【这一段在本轮被大幅简化：六个函数里的 if/else 分支全部消失了】
//
// 在此之前后备缓冲住在交换链自己的几个并行数组里，与纹理池是两个
// **不同的命名空间**。于是每个操作都要先问"这是后备缓冲还是纹理"：
//
//     ResolveResource      分支
//     GetTextureInfoOf     分支
//     GetTrackedState      分支
//     SetTrackedState      分支
//     GetRTV               分支
//     GetDSV               分支（只有纹理那一半）
//
// 而判断"是不是后备缓冲"要靠 `FindBackBufferIndex` —— 它在每次句柄解析时
// **线性搜索所有交换链的所有后备缓冲**。那个函数在每次 draw 的路径上
// （SetRenderTargets 解析颜色目标、SetBindGroup 解析纹理都要用）。
//
// 现在后备缓冲就是纹理池里的条目（带 is_back_buffer 标记），所以：
//   * 六个分支塌缩成一次 m_textures.Get(handle)
//   * 解析从 O(交换链 × 后备缓冲数) 变成 O(1)
//   * FindBackBufferIndex 整个删掉
//
// 【这不是"优化"，是把一个错误的模型改对】
// 后备缓冲与纹理本来就是同一个概念（一张可以被绑定为渲染目标的 2D 图像），
// 只是**所有权**不同（DXGI 拥有 vs 池拥有）。用两套数据结构表达
// 同一个概念，代价就必然是对每个操作都要问"我在处理哪一套"。
// ─────────────────────────────────────────────────────────────────────
TextureHandle D3D12Device::GetCurrentBackBuffer(SwapChainHandle handle)
{
    // 线程归属：这一条在 Vulkan 侧就是 `vkAcquireNextImageKHR`，
    // 而它与"等上一帧完成"有实测出来的顺序耦合（见 EngineRenderContext
    // 里那条 VUID-VkPresentInfoKHR-pImageIndices-01430 的记录）。
    // 两件事都必须发生在拥有帧的那条线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "GetCurrentBackBuffer"))
    {
        return {};
    }

    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return {};
    }

    D3D12SwapChain& chain = *m_swap_chains[handle.index];
    const uint32_t index = chain.swap_chain->GetCurrentBackBufferIndex();
    if (index >= chain.back_buffer_handles.size())
    {
        return {};
    }
    return chain.back_buffer_handles[index];
}

SwapChainInfo D3D12Device::GetSwapChainInfo(SwapChainHandle handle) const
{
    // 【P1c-1b：纯查询，任意线程】返回的是**实际**状态：
    // ResizeSwapChain 成功之后这里就是新尺寸（D3D12 听请求）。
    SwapChainInfo info;
    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return info;
    }
    const D3D12SwapChain& chain = *m_swap_chains[handle.index];
    info.width = chain.width;
    info.height = chain.height;
    info.buffer_count = chain.buffer_count;
    info.format = chain.format;
    info.is_valid = chain.swap_chain != nullptr && chain.width > 0 && chain.height > 0;
    return info;
}

bool D3D12Device::GetRTV(TextureHandle handle, D3D12_CPU_DESCRIPTOR_HANDLE& out) const
{
    // 后备缓冲与离屏渲染目标走同一条路径 —— 它们的 RTV 都住在条目里。
    const D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr || entry->rtvs.empty())
    {
        return false;
    }
    out = entry->rtvs[0];
    return true;
}

bool D3D12Device::GetDSV(TextureHandle handle, D3D12_CPU_DESCRIPTOR_HANDLE& out) const
{
    const D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr || !entry->has_dsv)
    {
        return false;
    }
    out = entry->dsv;
    return true;
}

bool D3D12Device::GetTextureInfoOf(TextureHandle handle, TextureInfo& out) const
{
    const D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return false;
    }

    // 【状态从 entry->state 实时取，不从 info 里的快照取】
    // 这里有一个曾经踩过的坑值得留着：
    //   info.current_state 是**创建时**填进 info 的快照，而真正会变的是
    //   entry->state。曾经有一版直接 `out = entry->info` 就返回，
    //   于是查询后备缓冲永远得到创建时的状态 ——
    //   **"字段有值但值是旧的"比没有字段更难查**，因为它看起来是对的。
    //
    // 并进池之后 entry->state 与 entry->info 同源，但那条纪律仍然成立：
    // 凡是"会变的状态"，取值时都要走权威来源，不要用快照。
    out = entry->info;
    out.current_state = entry->state;
    return true;
}

ID3D12Resource* D3D12Device::ResolveResource(TextureHandle handle) const
{
    const D3D12TextureEntry* entry = m_textures.Get(handle);
    return (entry != nullptr) ? entry->resource.Get() : nullptr;
}

// ResolveResource(BufferHandle) 的实现在 d3d12_buffer.cpp（缓冲池在那里）

bool D3D12Device::GetTrackedState(TextureHandle handle, ResourceState& out) const
{
    // 后备缓冲与纹理的状态都住在池条目里 —— 这条曾经也是分支的。
    const D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return false;
    }
    out = entry->state;
    return true;
}

void D3D12Device::SetTrackedState(TextureHandle handle, ResourceState state)
{
    D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return;
    }
    entry->state = state;
}

void D3D12Device::SetResourceState(TextureHandle handle, ResourceState state)
{
    // 与 SetTrackedState 的区别：这个是公共接口。
    // 它只更新记录，不插屏障 —— 用于"资源刚创建、还没被 GPU 碰过"时
    // 设定初始状态。真正需要 GPU 屏障的场合必须走 CommandList::Transition。
    SetTrackedState(handle, state);
}

}  // namespace Daedalus::RHI
