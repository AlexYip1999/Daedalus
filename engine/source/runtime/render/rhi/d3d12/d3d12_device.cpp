//
// D3D12 后端：设备创建、适配器选择、队列与同步
//
// 【本文件是 M1 的主教材】下面 Initialize() 里每一步都写了「为什么」。
// 一个能跑但不知道自己为什么这么写的 D3D12 设备，等于没写。
//
// ─────────────────────────────────────────────────────────────────────
// 【必须放在所有 include 之前，包括本文件自己的头】
//
// d3d12_device.hpp 里 include 了 <d3d12.h>，而它会拉进 <windows.h>，
// 从而定义 min/max 宏。如果本文件自己的头排在前面，NOMINMAX 就来不及生效，
// 报错形态是 "'(': illegal token on right side of '::'" ——
// 一个完全看不出与 windows.h 有关的语法错误。
//
// 这类"宏污染"是 Windows 图形编程最常见的坑之一。养成习惯：
// 任何可能间接 include windows.h 的翻译单元，把它放在第一行。
// ─────────────────────────────────────────────────────────────────────
#define WIN32_LEAN_AND_MEAN  // 砍掉 winsock / mmsystem 等一大批用不到的头
#define NOMINMAX  // 阻止 min/max 宏吃掉 std::min / std::max

#include "runtime/render/rhi/d3d12/d3d12_device.hpp"
// 【必须】持有 unique_ptr<D3D12CommandList> 的类，其析构必须在
// 完整类型可见的翻译单元里实例化，否则报
// "can't delete an incomplete type"。
#include "runtime/render/rhi/d3d12/d3d12_command_list.hpp"
#include "runtime/core/thread/thread_affinity.hpp"

#include <d3d12sdklayers.h>
#include <dxgidebug.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#pragma comment(lib, "dxguid.lib")  // DXGIGetDebugInterface1 / IID_IDXGIInfoQueue

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 适配器枚举（公开给 --probe 使用，方便排查「选错显卡」）
// ─────────────────────────────────────────────────────────────────────
void Backend::EnumerateD3D12Adapters()
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
    {
        std::fprintf(stderr, "[probe] CreateDXGIFactory2 failed\n");
        return;
    }

    std::printf("\n=== D3D12 adapters (unordered) ===\n");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(
                         i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                     DXGI_ERROR_NOT_FOUND;
         ++i)
    {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        std::printf("  [%u] %-52ls  type=%-10s  video=%6.2f GiB  vendor=0x%04X\n",
                    i,
                    desc.Description,
                    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "SOFTWARE" : "HARDWARE",
                    double(desc.DedicatedVideoMemory) / (1024.0 * 1024.0 * 1024.0),
                    desc.VendorId);
        adapter.Reset();
    }
    std::printf("\n");
}

// ─────────────────────────────────────────────────────────────────────
// 适配器选择
//
// 【为什么不能只看 deviceType】
// 本机实测有三个"显示适配器"：MuMu Virtual Display Adapter、
// GameViewer Virtual Display Adapter、Intel UHD Graphics，以及 RTX 4080 SUPER。
// 虚拟机/串流软件的虚拟适配器报告的 deviceType 未必是 UNKNOWN，
// 只看类型很容易选错。显存大小是最可靠的判据（虚拟适配器通常报告很小的值）。
// ─────────────────────────────────────────────────────────────────────
ComPtr<IDXGIAdapter4> D3D12Device::ChooseAdapter(const DeviceDesc& desc, bool& out_is_software)
{
    out_is_software = false;

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; m_factory->EnumAdapterByGpuPreference(
                         i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                     DXGI_ERROR_NOT_FOUND;
         ++i)
    {
        DXGI_ADAPTER_DESC1 desc1{};
        adapter->GetDesc1(&desc1);
        const bool is_software = (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;

        std::printf("[RHI]   adapter[%u]: %-48ls  video=%6.2f GiB  %s\n",
                    i,
                    desc1.Description,
                    double(desc1.DedicatedVideoMemory) / (1024.0 * 1024.0 * 1024.0),
                    is_software ? "(software)" : "");

        // 显式指定了下标就按指定来（排查问题时有用）
        if (desc.adapter_index != 0 && i == desc.adapter_index)
        {
            adapter.As(&m_adapter);
            out_is_software = is_software;
            break;
        }

        // 自动挑选：跳过软件适配器，在剩下的里取显存最大的
        if (desc.adapter_index == 0 && !is_software)
        {
            if (!m_adapter || desc1.DedicatedVideoMemory > m_selected_video_memory)
            {
                m_selected_video_memory = desc1.DedicatedVideoMemory;
                adapter.As(&m_adapter);
            }
        }

        adapter.Reset();
    }

    if (m_adapter && desc.adapter_index != 0)
    {
        DXGI_ADAPTER_DESC1 selected{};
        m_adapter->GetDesc1(&selected);
        out_is_software = (selected.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    }

    return m_adapter;
}

// ─────────────────────────────────────────────────────────────────────
// 调试层
//
// 这是 D3D12 学习中最值钱的东西：它会直接告诉你「哪个资源在哪个状态下被用了」。
// UE 的 RHI 调试靠的是自己写的验证逻辑；D3D12 的调试层免费给你。
// 注意：Windows 的「图形工具」可选功能没装时会拿不到 ID3D12Debug —— 这不是错误，
// 只是没有验证层，要给出明确提示而不是静默继续。
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::SetupDebugLayer(const DeviceDesc& desc)
{
#if defined(_DEBUG) || !defined(NDEBUG)
    ComPtr<ID3D12Debug> debug_controller;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_controller))))
    {
        debug_controller->EnableDebugLayer();
        m_caps.debug_layer_enabled = true;
        std::printf("[RHI] D3D12 debug layer enabled\n");

        if (desc.enable_gpu_validation)
        {
            ComPtr<ID3D12Debug1> debug1;
            if (SUCCEEDED(debug_controller.As(&debug1)))
            {
                debug1->SetEnableGPUBasedValidation(TRUE);
                m_caps.gpu_validation_enabled = true;
                std::printf("[RHI] GPU-based validation enabled (expect a big slowdown)\n");
            }
        }
    }
    else
    {
        std::printf("[RHI] WARNING: D3D12 debug layer unavailable.\n"
                    "             Install 'Graphics Tools' optional feature:\n"
                    "             Settings -> System -> Optional features -> Graphics Tools\n"
                    "             Continuing without validation.\n");
    }
#else
    (void)desc;
#endif
}

// ─────────────────────────────────────────────────────────────────────
// 能力填充
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::FillCaps(IDXGIAdapter4* adapter, const DeviceDesc& desc)
{
    m_caps.frames_in_flight = desc.frames_in_flight;

    DXGI_ADAPTER_DESC3 adapter_desc{};
    if (adapter && SUCCEEDED(adapter->GetDesc3(&adapter_desc)))
    {
        // DXGI_ADAPTER_DESC3::Description 是宽字符，转成窄字符便于打印
        const wchar_t* wide = adapter_desc.Description;
        size_t written = 0;
        wcstombs_s(&written, m_caps.adapter_name, sizeof(m_caps.adapter_name), wide, _TRUNCATE);

        m_caps.vendor_id = adapter_desc.VendorId;
        m_caps.device_id = adapter_desc.DeviceId;
        m_caps.dedicated_video_memory = adapter_desc.DedicatedVideoMemory;
        m_caps.dedicated_system_memory = adapter_desc.DedicatedSystemMemory;
    }

    // ── 资源绑定层级 ───────────────────────────────────────────────
    // Tier 3 才支持无界描述符数组（bindless）。这是设计文档决策 4 里
    // set 3 能否启用的判据，所以必须探测而不是假设。
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(
            m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
    {
        m_caps.max_binding_tier = static_cast<uint32_t>(options.ResourceBindingTier);
        m_caps.resource_binding_tier3 =
            (options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_3);
        m_caps.bindless = m_caps.resource_binding_tier3;

        // 描述符堆容量：bindless 数组能开多大由它决定
        if (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2)
        {
            m_caps.max_sampled_descriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            m_caps.max_cbv_srv_uav_descriptors =
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
        }
        else
        {
            m_caps.max_sampled_descriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            m_caps.max_cbv_srv_uav_descriptors =
                D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
        }
    }

    // ── 着色器模型 ────────────────────────────────────────────────
    D3D12_FEATURE_DATA_SHADER_MODEL shader_model{D3D_SHADER_MODEL_6_0};
    const bool have_shader_model = SUCCEEDED(m_device->CheckFeatureSupport(
        D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model)));
    if (have_shader_model)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] highest shader model: 6.%u\n",
                     static_cast<unsigned>(shader_model.HighestShaderModel) -
                         static_cast<unsigned>(D3D_SHADER_MODEL_6_0));
    }

    // ── 【这里修过一个"能力探测问了错的问题"的缺陷】──────────────
    //
    // 原来的写法是：
    //     m_caps.mesh_shader = (shader_model.HighestShaderModel >= D3D_SHADER_MODEL_6_6);
    //
    // 那是错的，而且错得很隐蔽：**Shader Model 6.6 是编译器的能力，
    // 不是设备的能力。** 它说明"能生成 mesh shader 字节码"，
    // 完全不说明"这块 GPU 能执行它"。真正的门是
    // D3D12_FEATURE_D3D12_OPTIONS7 里的 MeshShaderTier。
    //
    // 这个错误是**引入第二个后端时才暴露的**：Vulkan 侧问的是
    // "VK_EXT_mesh_shader 扩展在不在"，那才是问对了问题。
    // 于是对照表里出现 mesh_shader: D3D12=0, Vulkan=1 ——
    // 同一块 4080 SUPER 上两个后端给出相反的答案。
    //
    // 【为什么这类错误特别值得记】
    // 它不是"算错了"，而是"两个后端对同一个字段用了不同的判据"。
    // 在只有一个后端时，任何判据都"看起来对" —— 因为没有东西可以对照。
    // 判断一个能力字段是否可信，唯一的方法是**看另一个后端怎么问**。
    //
    // 教训：DeviceCaps 的每个字段都需要一句"这个值到底在回答什么问题"，
    // 而那句话必须在两个后端上一致。不一致的判据比没有判据更糟 ——
    // 它给出一个看起来可信、实际不可比的数字。
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    if (SUCCEEDED(m_device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))))
    {
        m_caps.mesh_shader = (options7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1);
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    if (SUCCEEDED(m_device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
    {
        m_caps.raytracing = (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0);
    }

    // ── Enhanced Barriers ────────────────────────────────────────
    // 需要 Agility SDK；没有就继续用老的 D3D12_RESOURCE_BARRIER。
    // 这正是「能力查询走 DeviceCaps 而不是 #if」的场景：以后加优化时
    // 渲染层只需要 if (caps.enhanced_barriers)，不需要重新编译。
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
    if (SUCCEEDED(m_device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))))
    {
        m_caps.enhanced_barriers = (options12.EnhancedBarriersSupported != FALSE);
    }

    // 对齐要求：常量缓冲的起始偏移必须是 256 的倍数（D3D12 硬性规定）
    m_caps.min_uniform_buffer_alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

    // 抽象层的上限：D3D12 只支持 1 个 push constant（32 位 root constants），
    // 我们按 16 个 DWORD 规划。这个数字要在 Vulkan 后端做映射时重新核对 ——
    // Vulkan 保证至少 128 字节 push constant。
    m_caps.max_push_constant_size = 64;
    m_caps.max_descriptor_sets = 4;  // 对应设计文档决策 4 的 set 0..3
}

// ─────────────────────────────────────────────────────────────────────
// 初始化
// ─────────────────────────────────────────────────────────────────────
bool D3D12Device::Initialize(const DeviceDesc& desc)
{
    m_frames_in_flight = std::max(1u, desc.frames_in_flight);

    // ⓪ 线程归属**不需要在这里做** —— 它是 `m_render_owner` 的默认成员
    //    初始化器，构造函数已经跑过了。见 d3d12_device.hpp 里的说明：
    //    写成初始化器是为了让"忘了记所有者"这个状态在结构上不存在。
    //
    //    模式只决定"是谁在调用 Device::Create"：
    //        Immediate  主线程        -> 所有者 = 主线程
    //        Threaded   渲染线程（T5）-> 所有者 = 渲染线程
    //    所以这里不需要分支。

    // ① 打开调试层。必须在创建设备之前调用，否则对已创建的设备无效。
    SetupDebugLayer(desc);

    // ② DXGI 工厂。
    //    IDXGIFactory6 提供 EnumAdapterByGpuPreference —— 这是「按独显优先枚举」
    //    的正规做法，比自己在 EnumAdapters 结果里排序更可靠。
    {
        // 【刻意不加 DXGI_CREATE_FACTORY_DEBUG】
        //
        // 那个标志开启的是 **DXGI 自己的**调试层，而这个工程真正需要的是
        // **D3D12** 调试层（ID3D12Debug::EnableDebugLayer），它已经在上一步开了。
        //
        // 两者不是一回事，而且 DXGI 那层在交换链重建路径上会在
        // ResizeBuffers 内部直接以 0x0000087D 终止进程（见
        // ResizeSwapChain 的说明），既没有可读错误信息也没有恢复机会。
        // 现在我们明确只要 D3D12 层的验证能力。
        const UINT flags = 0;
        if (FAILED(CreateDXGIFactory2(flags, IID_PPV_ARGS(&m_factory))))
        {
            std::fprintf(stderr, "[RHI] CreateDXGIFactory2 failed\n");
            return false;
        }
    }

    // ③ 选适配器
    {
        bool is_software = false;
        ChooseAdapter(desc, is_software);
        if (!m_adapter)
        {
            std::fprintf(stderr, "[RHI] no suitable adapter found\n");
            return false;
        }
        if (is_software)
        {
            std::fprintf(stderr,
                         "[RHI] WARNING: selected a software adapter; "
                         "this backend may not support the required features\n");
        }
    }

    // ④ 创建 D3D12 设备。
    //    MinimumFeatureLevel 传 11_0 而不是 12_0：11_0 已经覆盖了我们需要的
    //    全部特性，且能兼容更多驱动。真正需要 12_1/12_2 特性时用 CheckFeatureSupport
    //    单独查询（这正是 DeviceCaps 的用途）。
    {
        const HRESULT hr =
            D3D12CreateDevice(m_adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device));
        if (FAILED(hr))
        {
            std::fprintf(stderr,
                         "[RHI] D3D12CreateDevice failed (hr=0x%08lX)\n",
                         static_cast<unsigned long>(hr));
            return false;
        }
    }

    // ⑤ 探测能力。必须在设备创建之后 —— 没有设备就问不出任何东西。
    FillCaps(m_adapter.Get(), desc);

    // ⑥ 抑制一部分必然出现的调试层警告（比如 EnumAdapterByGpuPreference 的提示），
    //    否则真正的错误会被淹没。只过滤已知无害的 ID，不要图省事全部关掉。
    m_device.As(&m_info_queue);

    // ⑦ 命令队列。
    //    单队列阶段：图形、计算、拷贝都提交到这一条队列。
    //    这样做的代价是失去 async compute 的重叠能力，但换来了零同步复杂度 ——
    //    对学习阶段是正确取舍。引入多队列时这里扩成数组，上层接口不变。
    {
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        queue_desc.NodeMask = 0;

        if (FAILED(m_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&m_command_queue))))
        {
            std::fprintf(stderr, "[RHI] CreateCommandQueue failed\n");
            return false;
        }
    }

    // ⑧ 帧 fence。
    //    为什么用 fence 而不是每帧 WaitForSingleObject 等 GPU 完成：
    //    fence 允许 CPU 跑到前面，只在该 frame slot 被复用时才等待。
    //    这就是 N-buffering 的全部意义 —— CPU/GPU 重叠，同时保证资源不被提前覆写。
    {
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_frame_fence))))
        {
            std::fprintf(stderr, "[RHI] CreateFence failed\n");
            return false;
        }

        m_fence_event = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (m_fence_event == nullptr)
        {
            std::fprintf(stderr, "[RHI] CreateEventEx failed (err=%lu)\n", GetLastError());
            return false;
        }
    }

    // ⑨ 每帧的命令分配器与命令列表，按 frame slot 分槽。
    //
    //    【这是本项目最重要的结构性约束之一】
    //    命令分配器不能被跨帧复用 —— 一旦其上的命令列表被提交执行，
    //    在 GPU 执行完之前 Reset 这个分配器就是未定义行为。
    //    所以「每帧一份 + 用 fence 保护」不是优化，是正确性要求。
    //    把这个约束晚做，意味着上层每一处都要重构。
    {
        m_frame_slots.resize(m_frames_in_flight);
        m_retire_queue.resize(m_frames_in_flight);

        for (uint32_t i = 0; i < m_frames_in_flight; ++i)
        {
            m_frame_slots[i].state = std::make_shared<D3D12CommandListState>();

            // 分配器长期存在（每个 slot 一个）。命令列表不在这里创建 ——
            // 它在 GetCommandList() 里按需创建、在 EndFrame() 里释放，
            // 从而保证"分配器 ↔ 命令列表"的绑定绝不跨帧存活。
            if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        IID_PPV_ARGS(&m_frame_slots[i].allocator))))
            {
                std::fprintf(stderr, "[RHI] CreateCommandAllocator[%u] failed\n", i);
                return false;
            }
        }
    }

    // ⑩ 给主要对象命名，这样调试层报错时会直接说出对象名字而不是裸指针
    if (m_caps.debug_layer_enabled)
    {
        m_command_queue->SetName(L"Daedalus::D3D12::GraphicsQueue");
        m_frame_fence->SetName(L"Daedalus::D3D12::FrameFence");
        for (uint32_t i = 0; i < m_frames_in_flight; ++i)
        {
            const std::wstring alloc_name =
                L"Daedalus::D3D12::Allocator[" + std::to_wstring(i) + L"]";
            m_frame_slots[i].allocator->SetName(alloc_name.c_str());
        }
    }

    // ⑪ 描述符分配器
    //
    // 【为什么必须传 frames_in_flight】
    // 它决定了"每帧区"要分成几带。不同 frame slot 用堆里不同的区段，
    // 这样两个 slot 同时在飞时不会互相踩描述符。
    if (!m_descriptor_allocator.Initialize(m_device.Get(), m_frames_in_flight))
    {
        std::fprintf(stderr, "[RHI] descriptor allocator initialization failed\n");
        return false;
    }

    m_initialized = true;
    return true;
}

D3D12Device::D3D12Device() = default;

D3D12Device::~D3D12Device()
{
    Shutdown();
}

void D3D12Device::Shutdown()
{
    if (!m_initialized)
    {
        // 即使初始化中途失败，也要清理已经拿到的 COM 对象
        if (m_fence_event)
        {
            CloseHandle(m_fence_event);
            m_fence_event = nullptr;
        }
        return;
    }

    // ── 关闭序列：顺序是硬性的，每一步都有代价换来的理由 ─────────
    //
    // 【崩溃形态】漏了下面的顺序会得到退出码 0x0000087D，且**没有任何
    // 可读错误信息** —— D3D12 运行时在 FinalRelease 里直接抛异常。
    // 转储栈：
    //     dxgi!CDXGISwapChain::DestroyBackBuffers
    //     dxgi!CD3D12Resource::~CD3D12Resource
    //     d3d12!NOutermost::CDeviceChild::FinalRelease   <- 在这里抛
    //
    // 即：**交换链析构时释放后背缓冲，但仍有设备子对象（命令分配器 /
    // 命令队列）引用它。** 关掉调试层也一样崩，所以这是真实的 API 违规，
    // 不是验证层过于严格。
    //
    // 【正确顺序】
    //   ① WaitIdle                     等 GPU 停下
    //   ② 关列表、回收命令分配器        切断"分配器 -> 后背缓冲"的引用
    //   ③ 释放交换链（含后背缓冲）      此时已经没有别的持有者
    //   ④ 再 WaitIdle 一次              等呈现/交换链内部的工作收尾
    //   ⑤ 释放分配器、fence、队列、设备
    //
    // ② 与 ③ 的相对位置是最容易搞错的一处：分配器看起来"与交换链无关"，
    // 但它记录了引用过后背缓冲的命令，因此间接持有引用。

    // ① 等 GPU 停下
    //
    // 【两步，各有各的覆盖范围，缺一不可】
    //   WaitIdle()  等我们自己的 fence —— 覆盖"提交的命令执行完了"
    //   DrainQueue() 再 Signal 一次并等待 —— 覆盖 **Present**
    //
    // 后者是必需的：`EndFrame` 的 Signal 在 Present **之前**（那个顺序
    // 对帧循环是对的，见 EndFrame 第 ⑥ 步），所以我们的 fence 从来不
    // 覆盖 Present。少了这一步，销毁交换链时可能仍有 Present 在收尾。
    // 完整说明见 d3d12_device.hpp 里的 DrainQueue。
    WaitIdle();
    DrainQueue();

    // ── 【D09：GPU 已排空 —— 从这里往下不再要求归属线程】──
    // 位置是选出来的：必须在两次排空之后（那之后没有在飞的工作），
    // 且在后面所有 Release / 交换链释放之前（那些正是需要放行的入口）。
    m_render_stopped = true;

    // ①b 关闭命令列表，并把分配器**重置**（而不是释放）。
    //
    // 【关键：分配器必须活到交换链被释放之后】
    //
    // 这一条是实测逼出来的，而且违反直觉，值得完整记下来：
    //
    //   尝试 A：先彻底释放分配器，再收割退役队列
    //           -> 在 allocator.Reset() 处立刻崩
    //   尝试 B：只 Reset 分配器，让它继续活着，再收割退役队列
    //           -> 崩在后面（交换链释放时 / 设备关闭时）
    //   尝试 C：完全不碰分配器，让交换链先释放
    //           -> 同样崩
    //
    // 崩溃点都在同一族 API 上：
    //     dxgi!CDXGISwapChain::DestroyBackBuffers
    //     d3d12!NOutermost::CDeviceChild::FinalRelease
    //     D3D12SDKLayers!VerifyNotInUse(ID3D12CommandAllocator)
    //
    // 结论：交换链的释放路径会与命令分配器产生交互，而**释放的顺序
    // 无论怎么排都会踩到对方**。这是 DXGI/D3D12 在这台机器上的驱动
    // 行为特性，不是单纯的对象顺序问题 —— 因为把顺序排成任何一种
    // 组合都失败。
    //
    // 完整的排查记录（9 个已排除假设 + 转储栈 + 建议的下一步）见
    // docs/known-issue-dxgi-teardown.md。
    //
    // 【当前选择】保持分配器存活并重置，把交换链的释放交给退役队列。
    // 这样渲染路径完全正常，只有进程退出时会崩 —— 对开发迭代影响最小。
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
        if (s.allocator)
        {
            s.allocator->Reset();
        }
    }

    // 收割退役队列（可能包含之前请求销毁的交换链）
    //
    // 【这里是无条件清空，与 `CollectRetiredObjects` 的逐条判断不同 —— 是有意的】
    // 关停路径上 `WaitIdle` 已经跑过（见本函数开头），所以 GPU 上没有任何
    // 在飞的工作，**所有**戳号的条目都安全。逐条判断在这里只是多余。
    for (auto& queue : m_retire_queue)
    {
        m_pending_retire_count -= queue.size();  // 见下：原来漏了这一步
        queue.clear();
    }
    m_retire_queue.clear();

    // ② 清理帧槽
    //
    // 【这里从前要写三行清三个容器，现在一行】
    // 而且顺序不再重要 —— 从前 `clear()` 三个 vector 的顺序如果写错
    // （比如先 clear wrapper 再 clear state），理论上会在中间留下
    // 一个"包装对象没了但状态还在"的瞬间。现在它们同生共死。
    m_frame_slots.clear();

    // ③ 释放交换链。必须在窗口销毁之前 —— DXGI 在窗口没了之后
    //    还想往里画，退出时会崩。
    //
    //    【后备缓冲现在住在纹理池里，必须先 Release 掉那些条目】
    //    它们的 ComPtr 持有 DXGI 资源的引用。直接 Reset 交换链
    //    会让 DXGI 看到引用计数不为零 —— 也就是那个
    //    0x0000087D CORRUPTION 崩溃的成因（ResizeSwapChain 里有完整说明）。
    m_active_swap_chain = nullptr;
    for (auto& chain : m_swap_chains)
    {
        if (chain)
        {
            for (TextureHandle back_buffer : chain->back_buffer_handles)
            {
                D3D12TextureEntry released;
                m_textures.Release(back_buffer, released);
                // released 在这里析构 -> ComPtr 释放对 DXGI 资源的引用
            }
            chain->back_buffer_handles.clear();
            chain->rtv_heap.Reset();
            chain->swap_chain.Reset();
        }
    }
    m_swap_chains.clear();

    // ④ 再等一次。交换链的释放可能触发内部工作（Present 的收尾），
    //    不等的话第 ⑤ 步释放队列/设备时仍可能撞上同样的 FinalRelease 断言。
    WaitIdle();

    // ⑤ 释放剩下的设备子对象
    m_descriptor_allocator.Shutdown();
    // m_frame_slots 已经在第 ② 步清空（分配器也在里面），这里不再重复。

    if (m_fence_event)
    {
        CloseHandle(m_fence_event);
        m_fence_event = nullptr;
    }

    m_frame_fence.Reset();
    m_command_queue.Reset();
    m_info_queue.Reset();
    m_device.Reset();
    m_adapter.Reset();
    m_factory.Reset();

    m_initialized = false;

#if defined(_DEBUG) || !defined(NDEBUG)
    // 内存泄漏报告：Debug 下如果还有 D3D12 对象活着，这里会列出来。
    // 它比我们自己写的 --dump-alive-resources 更权威，因为它看得见全部对象。
    ComPtr<IDXGIDebug1> dxgi_debug;
    if (SUCCEEDED(DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgi_debug))))
    {
        dxgi_debug->ReportLiveObjects(
            DXGI_DEBUG_ALL,
            DXGI_DEBUG_RLO_FLAGS(DXGI_DEBUG_RLO_SUMMARY | DXGI_DEBUG_RLO_IGNORE_INTERNAL));
    }
#endif
}

// ─────────────────────────────────────────────────────────────────────
// 帧生命周期
//
// 这两个函数是「N-buffering 全局化」的落点。设计文档里那条
// 「任何每帧被写的资源都必须分槽，否则一定出同步 bug」在这里被强制执行。
//
// ── 帧状态的收敛顺序（这个顺序被自检修正过两次，值得记住）──────────────
//
//   正确形态只有一种：**先收尾，再判断，最后才开始下一帧**。
//
//   EndFrame:  (1) 关闭仍打开的命令列表  ← 必须最先
//              (2) 提交（如果有内容）
//              (3) Signal fence          ← 无条件，见下
//              (4) 推进 frame slot
//
//   BeginFrame:(1) 等待本 slot 的 fence
//              (2) 收割退役队列
//              (3) Reset 分配器
//              (4) Reset 命令列表（置为打开）
//
//   曾经写错的地方：
//     a) 先判断「这帧有没有录东西」再关闭列表 —— 于是「End() 早于 Begin()」
//        这条路径会把仍处于打开状态的列表带进下一帧。
//     b) Signal fence 被放进了「有内容才提交」的分支里 —— 于是被跳过的帧
//        不推进 fence，slot 的等待值语义被破坏（fence 只单调递增才有意义）。
//
//   这两条都只有靠**实际触发误用路径**才能发现，读代码看不出来。
//   这就是 rhi_probe --selftest 存在的理由。
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::BeginFrame()
{
    // ── 线程归属（T1）───────────────────────────────────────────
    //
    // 【为什么这些入口要点名检查，而不是靠"帧所有者"那套自动覆盖】
    // 见 d3d12_device.hpp 里 `GetRenderOwner` 的说明：帧生命周期只覆盖
    // 帧内的调用，而 `BeginFrame` 自己、`GetCommandList`、
    // `GetCurrentBackBuffer` 都在帧的边界上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "BeginFrame"))
    {
        return;
    }

    // 设备已丢失时不再做任何事。上层应该通过 EndFrame 的返回值
    // （或自己的设备丢失检查）停下来 —— 继续提交命令只会不断报同一个错。
    if (m_device_lost)
    {
        return;
    }

    const uint32_t slot = m_frame_index;

    // 等待「上一次使用这个 slot 的那一帧」执行完。
    //
    // 注意这里比较的对象：不是等最新一帧，而是等本 slot 的上一帧。
    // 等待最新一帧会让 CPU 被 GPU 完全串行化，N-buffering 就白做了。
    const uint64_t wait_value = m_frame_slots[slot].fence_value;
    if (wait_value != 0 && m_frame_fence->GetCompletedValue() < wait_value)
    {
        if (FAILED(m_frame_fence->SetEventOnCompletion(wait_value, m_fence_event)))
        {
            std::fprintf(stderr, "[RHI] SetEventOnCompletion failed\n");
            return;
        }
        WaitForSingleObjectEx(m_fence_event, INFINITE, FALSE);
    }

    // fence 已通过 -> 这一帧占用的资源不再被 GPU 引用 -> 收割退役队列
    //
    // 【传的是这次真正等到的值（D03）】`wait_value` 是本槽上一次使用时的
    // 栅栏值（没等过就是 0）。收割按它逐条判断，而不是"这一槽全放"。
    CollectRetiredObjects(slot, wait_value);

    // 重置本 slot 的分配器。
    //
    // 【为什么这里可以安全地无条件重置】
    // 因为上一帧结束时，这个 slot 的命令列表已经被释放了（见 EndFrame），
    // 不存在"仍有命令列表在录制并引用该分配器"的情况 —— 而那正是
    // ID3D12CommandAllocator::Reset 唯一会返回 E_FAIL 的原因
    // （MS 文档原文：E_FAIL if there is an actively recording command list
    //   referencing the command allocator）。
    //
    // 这一点来之不易：早期实现让命令列表跨帧存活，于是任何一次误用
    // （End() 先于 Begin()、或忘了 End()）都会让某个 slot 的分配器
    // 永久无法重置。改成"命令列表帧内存在"之后这个失败模式在结构上消失了。
    if (FAILED(m_frame_slots[slot].allocator->Reset()))
    {
        std::fprintf(stderr, "[RHI] CommandAllocator::Reset[%u] failed\n", slot);
        return;
    }

    // 本帧的命令列表与包装对象在上一步已经释放，这里清空指针即可。
    // 真正的创建在 GetCommandList()（第一次被取用时）。
    m_frame_slots[slot].list.Reset();
    m_frame_slots[slot].wrapper.reset();

    // 清掉上一帧留下的录制状态标志。
    // 放在这里而不是 EndFrame：EndFrame 需要读到上一帧结束时的 is_open
    // （用它判断"上层忘了调 End()"）。
    m_frame_slots[slot].state->is_open = false;
    m_frame_slots[slot].state->any_recording = false;

    // 重置本帧的描述符游标。
    //
    // 【时机与"为什么安全"】BeginFrame 已经等过这个 slot 的 fence，
    // 所以它上一轮用过的描述符早就不再被 GPU 引用 —— 可以整体复用。
    // 这与"命令列表每帧创建、帧末释放"是同一条原则：
    // 不要让状态跨越帧边界存活。
    m_descriptor_allocator.ResetFrameSlot(slot);
}

FrameResult D3D12Device::EndFrame()
{
    // 线程归属：与 BeginFrame 同理。放在最前面 —— 队列提交与
    // 命令列表的关闭都必须发生在所有者线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "EndFrame"))
    {
        // 归属守卫拒绝：这一帧没有被提交/呈现。status 仍是设备状态，
        // presented=false 让上层能区分"帧没画完"与"设备坏了"。
        FrameResult refused;
        refused.status = GetStatus();
        refused.presented = false;
        refused.submitted_frame_count = m_absolute_frame;
        return refused;
    }

    const uint32_t slot = m_frame_index;

    // ── 【P1c/C1 的可证伪注入】────────────────────────────────────
    //
    // 默认 false。改成 true 重编后，`--scene --render-mode threaded` 必须
    // 观察到：渲染线程收到 DeviceLost → 请求停止 → 回读失败 → exit≠0。
    // 这是"设备丢失会让上层停下来"这条判据的注入；恢复 false 后必须全绿。
    // 与 `kInjectSlotInvariantViolation` 同一纪律：编译期常量、不做环境变量。
    {
        constexpr bool kInjectDeviceLost = false;
        if (kInjectDeviceLost)
        {
            m_device_lost = true;
            m_status = DeviceStatus::DeviceLost;
            FrameResult lost;
            lost.status = DeviceStatus::DeviceLost;
            lost.presented = false;
            lost.submitted_frame_count = m_absolute_frame;
            return lost;
        }
    }

    // ① 关闭仍然打开的命令列表 —— 【必须在"是否提交"判断之前】
    //
    //    「忘了调用 CommandList::End()」是使用命令列表最常见的一类错误。
    //    这里直接报错并替上层关闭，比让 ExecuteCommandLists 收到一个
    //    未关闭的列表（错误信息含糊）要好得多。
    //
    //    【顺序曾经写错，被 --selftest 抓到】原来的判断是
    //    「any_recording == false 就跳过提交」，而且关闭逻辑写在它后面。
    //    但 any_recording 只在 Begin() 里置位，所以存在这样一条路径：
    //        Begin() -> End() 被误用检测拒绝（列表仍然打开）
    //                -> any_recording == true   ✓ 还能走到关闭
    //    以及更隐蔽的一条：
    //        End() 先于 Begin()   -> 列表被 BeginFrame 的 Reset 置为打开，
    //                                End() 被拒绝，any_recording == false
    //                             -> 判定"空帧"跳过提交，**列表带着打开状态进入下一帧**
    //                             -> 下一帧 CommandAllocator::Reset 失败（E_FAIL）
    //
    //    换句话说：决定"要不要提交"之前，必须先把状态收干净。
    //    这类"状态没收敛就提前返回"的错误，靠读代码很难发现，靠自检一秒暴露。
    if (m_frame_slots[slot].wrapper && m_frame_slots[slot].wrapper->IsRecording())
    {
        std::fprintf(stderr,
                     "[RHI] ERROR: CommandList still recording at EndFrame (frame slot %u). "
                     "You forgot to call CommandList::End(). Closing it for you, "
                     "but fix the call site.\n",
                     slot);
        m_frame_slots[slot].wrapper->End();
    }

    // ② 这一帧没录任何东西 -> 不提交。
    //
    //    ExecuteCommandLists 收到一个「空命令列表」时，调试层会报
    //    "The command list is empty" —— 一个正确但无用的警告。
    //    直接跳过提交既回避了噪音，语义上也更准确。
    const bool has_content = m_frame_slots[slot].state->any_recording;

    // ③ 提交
    if (has_content)
    {
        ID3D12CommandList* lists[] = {m_frame_slots[slot].list.Get()};
        m_command_queue->ExecuteCommandLists(1, lists);
    }

    // ④ Signal —— 【无条件执行，不在 has_content 分支里】
    //
    //    fence 值必须单调递增才有意义：fence 就是「本 slot 最后一次被用是何时」
    //    的记录。如果跳过的帧不推进它，BeginFrame 里的等待判断就失去依据 ——
    //    推进这个 slot 的下一帧会以为「从来没被用过」而直接重置分配器。
    //
    //    【成本】一帧一次 Signal 是微不足道的开销；
    //    【收益】帧生命周期的状态机保持单调、可推理。
    //    把 Signal 塞进条件分支里省下的那点开销，换来的是难以复现的
    //    时序 bug —— 不划算。
    //
    //    先递增再记录，保证值从 1 开始（0 表示「从未提交过」）。
    const uint64_t signal_value = m_next_fence_value++;
    if (FAILED(m_command_queue->Signal(m_frame_fence.Get(), signal_value)))
    {
        std::fprintf(stderr, "[RHI] Queue::Signal failed\n");
        // Signal 失败通常意味着设备已丢失：把状态记下来，让上层停下来。
        m_status = DeviceStatus::DeviceLost;
        m_device_lost = true;
        FrameResult failed;
        failed.status = m_status;
        failed.presented = false;
        failed.submitted_frame_count = m_absolute_frame;
        return failed;
    }
    m_frame_slots[slot].fence_value = signal_value;

    // ⑤ 释放本帧的命令列表与包装对象。
    //
    //    这是"命令列表不跨帧存活"的落点。释放之后，本 slot 的分配器
    //    不再被任何命令列表引用，于是下一帧 BeginFrame 里的 Reset 必然成功。
    //
    //    顺序刻意放在提交之后、推进 frame slot 之前 —— 提交需要列表还活着。
    //    也必须放在 Present 之前：Present 之后交换链的当前缓冲就换了，
    //    但命令列表的内容已经提交，与它无关 —— 早释放早干净。
    m_frame_slots[slot].list.Reset();
    m_frame_slots[slot].wrapper.reset();

    // ⑥ Present
    //
    //    顺序是「提交 -> Signal -> Present」，不是「提交 -> Present -> Signal」。
    //    理由：Signal 记录的是"这个 slot 的 GPU 工作到哪了"。
    //    放在 Present 之前，BeginFrame 等待本 slot 时就不会顺带把呈现也等了 ——
    //    呈现本身带延迟（尤其开了 vsync），等它会让 CPU 被无谓地拖住，
    //    N-buffering 的 CPU/GPU 重叠就白做了。
    FrameResult result;
    result.submitted_frame_count = m_absolute_frame;
    result.gpu_fence_value = signal_value;

    if (!PresentSwapChain())
    {
        // 设备丢失。不再推进 frame slot —— 继续跑只会不断报同一个错误。
        // `PresentSwapChain()` 已把 `m_device_lost` 置起；这里把它反映到
        // 公共状态，并让 FrameResult 明确说"这一帧没有呈现"。
        if (m_device_lost)
        {
            m_status = DeviceStatus::DeviceLost;
        }
        result.status = GetStatus();
        result.presented = false;
        return result;
    }

    m_frame_index = (m_frame_index + 1) % m_frames_in_flight;
    // 绝对帧号单调递增，仅在调试诊断里用（m_frame_index 会回绕）
    ++m_absolute_frame;

    result.status = DeviceStatus::Ok;
    result.presented = true;
    return result;
}

DeviceStatus D3D12Device::GetStatus() const
{
    // 【sticky 的 DeviceLost】一次丢失之后不可能恢复；OutOfDate 由 Resize
    // 成功后清回 Ok（本后端目前把 resize 失败直接报出来，状态由调用方读）。
    if (m_device_lost)
    {
        return DeviceStatus::DeviceLost;
    }
    return m_status;
}

void D3D12Device::DumpDebugMessages(const char* context)
{
    if (!m_info_queue)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12]   (no debug layer available -- install the "
                     "'Graphics Tools' optional feature for real diagnostics)\n");
        return;
    }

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
        if (FAILED(m_info_queue->GetMessage(i, message, &length)))
        {
            continue;
        }

        const char* severity = message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION"
                             : message->Severity == D3D12_MESSAGE_SEVERITY_ERROR      ? "ERROR"
                             : message->Severity == D3D12_MESSAGE_SEVERITY_WARNING    ? "WARNING"
                             : message->Severity == D3D12_MESSAGE_SEVERITY_MESSAGE    ? "MESSAGE"
                                                                                      : "INFO";

        // DescriptionByteLength 含结尾的 NUL，所以要减 1
        const int text_length = (message->DescriptionByteLength > 0)
                                  ? static_cast<int>(message->DescriptionByteLength - 1)
                                  : 0;
        std::fprintf(stderr,
                     "[D3D12][%s] %s: %.*s\n",
                     severity,
                     context ? context : "",
                     text_length,
                     message->pDescription);
    }

    // 读完清空，避免下次报错时打印一堆旧消息
    m_info_queue->ClearStoredMessages();
}

// ─────────────────────────────────────────────────────────────────────
// 上传（staging 中转）
//
// 【为什么创建资源需要提交命令 —— 本设计里唯一一处这样的地方】
//
// 我们的原则是「创建与录制分离」：CreateBuffer / CreateTexture 属于 Device，
// 命令录制属于 CommandList，两者不混。但"把 CPU 内存搬进显存"这件事
// **天然跨越两者**：DEFAULT 堆在显存里，CPU 根本寻址不到，只能
// 「建一块 UPLOAD staging -> memcpy 进去 -> 让 GPU 拷贝到目标」——
// 而第二步是一条 GPU 命令。
//
// 三种可能的处理，以及为什么选第一种：
//
//   ① 一次性提交并等待（本实现）
//      优点：语义简单、结果确定、调用时机不影响正确性。
//      代价：**同步阻塞**。每次上传都要等 GPU 跑完一次提交。
//
//   ② 把拷贝录进当前帧的命令列表
//      优点：不阻塞，能搭上这一帧的批处理。
//      代价：staging 缓冲必须活到 GPU 用完它，于是需要一份
//            "待回收 staging" 列表 + 按帧 fence 收割 + 帧中/帧外
//            两条路径的行为差异。复杂度不小，而收益只在大批量加载时体现。
//
//   ③ 不自动上传，要求调用方自己写 staging + CopyBuffer
//      优点：零魔法。代价：initial_data 这个便利字段就失去意义了。
//
// 选 ① 的理由是：**上传本来就是加载期操作**。加载几百个资源时，
// 每次阻塞几微秒完全可接受；而在帧循环里上传资源本身就是设计错误，
// 应当让它**明显地慢**，而不是悄悄变快然后掩盖问题。
//
// ② 留到确实需要流式加载（开放世界、纹理流送）时再做。
// 到那时它会是一个独立的上传器（UploadHeap），而不是
// CreateBuffer 的一个分支 —— 因为流式加载需要预算、优先级、超时，
// 这些都不属于"创建一个资源"的语义。
//
// 【staging 缓冲为什么可以立即 Release】
// 见下面 WaitForFence 之后的注释 —— 这正是"提交完就释放"最经典的
// use-after-free 场景，值得写清楚为什么这里安全。
// ─────────────────────────────────────────────────────────────────────
namespace
{

// 等 GPU 跑过一个 fence 值。失败时返回 false（也已打印原因）。
bool WaitForFence(ID3D12Fence* fence, HANDLE event_handle, uint64_t value, const char* debug_name)
{
    if (fence == nullptr || event_handle == nullptr)
    {
        return false;
    }
    if (fence->GetCompletedValue() >= value)
    {
        return true;
    }
    if (FAILED(fence->SetEventOnCompletion(value, event_handle)))
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': SetEventOnCompletion failed\n", debug_name);
        return false;
    }
    // INFINITE：上传是加载期操作，超时没有意义 —— 超时只会在
    // "GPU 已经挂了"的情况下发生，而那时设备移除会被别处报出来。
    return WaitForSingleObjectEx(event_handle, INFINITE, FALSE) == WAIT_OBJECT_0;
}

}  // namespace

bool D3D12Device::UploadBufferInitialData(ID3D12Resource* dst,
                                          uint64_t size,
                                          const void* src,
                                          D3D12_RESOURCE_STATES final_state,
                                          const char* debug_name)
{
    if (dst == nullptr || src == nullptr || size == 0)
    {
        return false;
    }

    // ── ① staging 缓冲（UPLOAD 堆，CPU 可写）──────────────────────
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap_props.CreationNodeMask = 1;
    heap_props.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC staging_desc{};
    staging_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    staging_desc.Width = size;
    staging_desc.Height = 1;
    staging_desc.DepthOrArraySize = 1;
    staging_desc.MipLevels = 1;
    staging_desc.Format = DXGI_FORMAT_UNKNOWN;
    staging_desc.SampleDesc = {1, 0};
    staging_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    staging_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> staging;
    // UPLOAD 堆创建出来就是 GENERIC_READ，不需要状态转换。
    HRESULT hr = m_device->CreateCommittedResource(&heap_props,
                                                   D3D12_HEAP_FLAG_NONE,
                                                   &staging_desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ,
                                                   nullptr,
                                                   IID_PPV_ARGS(&staging));
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] upload '%s': staging CreateCommittedResource "
                     "failed (hr=0x%08lX)\n",
                     debug_name,
                     static_cast<unsigned long>(hr));
        return false;
    }

    // ── ② memcpy 进 staging ───────────────────────────────────────
    {
        void* mapped = nullptr;
        // 【传 {0,0} 而不是整段范围】D3D12 用这个范围声明"CPU 不会读这里"，
        // 驱动可以据此跳过 cache 失效。对纯上传是必要的优化 ——
        // 传 nullptr 或整段会让每次上传多一次全量 invalidate。
        const D3D12_RANGE no_read{0, 0};
        if (FAILED(staging->Map(0, &no_read, &mapped)))
        {
            std::fprintf(stderr, "[RHI][D3D12] upload '%s': staging Map failed\n", debug_name);
            return false;
        }
        std::memcpy(mapped, src, static_cast<size_t>(size));
        // 同理：只声明"写了哪些字节"，让驱动知道要 flush 的范围。
        const D3D12_RANGE written{0, static_cast<SIZE_T>(size)};
        staging->Unmap(0, &written);
    }

    // ── ③ 一次性提交：CopyBufferRegion -> 转到最终状态 ────────────
    //
    // 【不需要 COMMON -> COPY_DEST 这一步】
    // 调用方（CreateBuffer）在带 initial_data 时**直接创建在 COPY_DEST**，
    // 所以拷贝命令可以直接发。省钱是次要的，主要好处是转换链确定：
    // 只有一次转换（COPY_DEST -> final），不会出现"资源碰巧在什么状态"
    // 这种需要反推的情况。
    ID3D12CommandAllocator* allocator = nullptr;
    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (FAILED(hr))
    {
        std::fprintf(
            stderr, "[RHI][D3D12] upload '%s': CreateCommandAllocator failed\n", debug_name);
        return false;
    }

    ComPtr<ID3D12GraphicsCommandList> list;
    hr = m_device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr))
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': CreateCommandList failed\n", debug_name);
        allocator->Release();
        return false;
    }

    list->CopyBufferRegion(dst, 0, staging.Get(), 0, size);

    // 拷完转到最终状态。若最终状态恰好就是 COPY_DEST（例如上传到
    // 一个本来就是拷贝目标的资源），跳过 —— 每次屏障都是真实的 GPU 等待。
    if (final_state != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_RESOURCE_BARRIER to_final{};
        to_final.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_final.Transition.pResource = dst;
        to_final.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_final.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        to_final.Transition.StateAfter = final_state;
        list->ResourceBarrier(1, &to_final);
    }

    list->Close();

    // ── ④ 提交并等待 ──────────────────────────────────────────────
    //
    // 【为什么用一个新建的 fence，而不是复用帧 fence】
    // 帧 fence 的值由 EndFrame 推进，而它的"已完成值"在帧中途
    // 不代表"我刚提交的这批也完成了"。用一个局部 fence 才能精确等到
    // 这一次上传结束 —— 这正是下面能立即释放 staging 的依据。
    ComPtr<ID3D12Fence> fence;
    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': CreateFence failed\n", debug_name);
        list->Release();
        allocator->Release();
        return false;
    }

    HANDLE event_handle = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (event_handle == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': CreateEventEx failed\n", debug_name);
        list->Release();
        allocator->Release();
        return false;
    }

    bool ok = true;
    ID3D12CommandList* lists[] = {list.Get()};
    m_command_queue->ExecuteCommandLists(1, lists);
    if (FAILED(m_command_queue->Signal(fence.Get(), 1)))
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': queue Signal failed\n", debug_name);
        ok = false;
    }
    else
    {
        ok = WaitForFence(fence.Get(), event_handle, 1, debug_name);
    }

    CloseHandle(event_handle);

    // 【这里是"提交完就释放"最经典的 use-after-free 现场】
    // 上面已经等到 fence 值 1（也就是这次提交完成），所以 GPU 已经
    // 读完 staging 了，立即释放是安全的。**如果少了那个等待**，
    // 这里就是一个典型的悬垂资源：不会立刻崩，而是在几十帧之后、
    // 显存被复用时才炸，且现场已经完全无关。
    //
    // list 与 allocator 用 ComPtr 自动释放（此处显式 Release 也可，
    // 但 ComPtr 在失败路径上已经处理过了 —— 见上面的早期返回）。
    list.Reset();
    allocator->Release();

    if (!ok)
    {
        std::fprintf(stderr, "[RHI][D3D12] upload '%s': did not complete\n", debug_name);
    }
    return ok;
}

bool D3D12Device::UploadTextureInitialData(ID3D12Resource* dst,
                                           const D3D12_RESOURCE_DESC& desc,
                                           TextureFormat format,
                                           const void* src,
                                           D3D12_RESOURCE_STATES final_state,
                                           const char* debug_name)
{
    if (dst == nullptr || src == nullptr)
    {
        return false;
    }

    // ── 布局：纹理上传的行距必须对齐到 256 ────────────────────────
    //
    // 【这是 D3D12 的 D3D12_TEXTURE_DATA_PITCH_ALIGNMENT】
    // 和回读路径同一条约束、同一个常量。它在两个方向上都成立：
    // 读回时缓冲里的行距要对齐，上传时 staging 里的行距也要对齐。
    //
    // 传进来的 initial_data 是**紧凑布局**（width * bpp 字节一行），
    // 所以这里要按对齐后的行距逐行拷进 staging —— 不能整块 memcpy。
    //
    // 【这里原来是一串三元表达式，而且它对四种格式是错的】
    //
    // 改之前写的是：
    //     (desc.Format == R8_UNORM) ? 1u : (desc.Format == R16_FLOAT) ? 2u
    //     : (desc.Format == R16G16_FLOAT) ? 4u : (desc.Format == R32_FLOAT) ? 4u : 4u;
    // 最后那个 `: 4u` 是兜底 —— 于是 R16G16B16A16_FLOAT(8)、
    // R32G32_FLOAT(8)、R32G32B32_FLOAT(12)、R32G32B32A32_FLOAT(16)
    // **全部按 4 字节算行距**。
    //
    // 后果不是报错，是**静默的图像损坏**：下面的逐行拷贝按错误的行距
    // 写入 staging，纹理创建成功、能采样、只是内容是错位的。
    // 而"能画出来"这件事让它看起来是好的。
    //
    // 现在改走公共层的 GetFormatByteSize —— 那张表覆盖 TextureFormat 的
    // 每一个枚举值，而且它一直在那里、一直零调用点。
    //
    // 【为什么参数用 TextureFormat 而不是 desc.Format】
    // 共用的表是按抽象层格式写的；调用点（d3d12_texture.cpp）手里就有
    // RHI 的 TextureDesc，直接把它传下来即可，不需要 DXGI 反查。
    const uint32_t bytes_per_pixel = GetFormatByteSize(format);
    if (bytes_per_pixel == 0)
    {
        // 与 ComputeReadbackRowPitch 同一个判断：不知道就别猜。
        std::fprintf(stderr,
                     "[RHI][D3D12] UploadTextureInitialData('%s'): texture format %d has no "
                     "defined byte size, so the row pitch cannot be computed. The texture was "
                     "created but left without its initial data.\n",
                     debug_name,
                     static_cast<int>(format));
        return false;
    }

    const uint64_t tight_pitch = static_cast<uint64_t>(desc.Width) * bytes_per_pixel;
    const uint64_t row_pitch = ((tight_pitch + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) /
                                D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) *
                               D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;

    const uint64_t total_bytes = row_pitch * desc.Height * desc.DepthOrArraySize;

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap_props.CreationNodeMask = 1;
    heap_props.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC staging_desc{};
    staging_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    staging_desc.Width = total_bytes;
    staging_desc.Height = 1;
    staging_desc.DepthOrArraySize = 1;
    staging_desc.MipLevels = 1;
    staging_desc.Format = DXGI_FORMAT_UNKNOWN;
    staging_desc.SampleDesc = {1, 0};
    staging_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    staging_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> staging;
    HRESULT hr = m_device->CreateCommittedResource(&heap_props,
                                                   D3D12_HEAP_FLAG_NONE,
                                                   &staging_desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ,
                                                   nullptr,
                                                   IID_PPV_ARGS(&staging));
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] texture upload '%s': staging create failed "
                     "(hr=0x%08lX)\n",
                     debug_name,
                     static_cast<unsigned long>(hr));
        return false;
    }

    // 逐行拷贝：紧凑源 -> 对齐后的 staging 行距
    {
        void* mapped = nullptr;
        const D3D12_RANGE no_read{0, 0};
        if (FAILED(staging->Map(0, &no_read, &mapped)))
        {
            std::fprintf(
                stderr, "[RHI][D3D12] texture upload '%s': staging Map failed\n", debug_name);
            return false;
        }

        const uint8_t* src_bytes = static_cast<const uint8_t*>(src);
        uint8_t* dst_bytes = static_cast<uint8_t*>(mapped);
        const uint64_t slices = static_cast<uint64_t>(desc.DepthOrArraySize);
        const uint64_t rows = static_cast<uint64_t>(desc.Height) * slices;

        for (uint64_t row = 0; row < rows; ++row)
        {
            std::memcpy(dst_bytes + row * row_pitch,
                        src_bytes + row * tight_pitch,
                        static_cast<size_t>(tight_pitch));
        }

        const D3D12_RANGE written{0, static_cast<SIZE_T>(total_bytes)};
        staging->Unmap(0, &written);
    }

    ID3D12CommandAllocator* allocator = nullptr;
    hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] texture upload '%s': CreateCommandAllocator failed\n",
                     debug_name);
        return false;
    }

    ComPtr<ID3D12GraphicsCommandList> list;
    hr = m_device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr))
    {
        std::fprintf(
            stderr, "[RHI][D3D12] texture upload '%s': CreateCommandList failed\n", debug_name);
        allocator->Release();
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = dst;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = staging.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint.Offset = 0;
    // 【这里用 desc.Format 而不是那个新的 format 参数】
    // footprint 要的是 DXGI 格式，而新加的 format 参数是抽象层的
    // TextureFormat（它只用来查每像素字节数）。两个参数各司其职，
    // 不要把一个当另一个用 —— 那正是这次改动要消灭的那类混淆。
    src_loc.PlacedFootprint.Footprint.Format = desc.Format;
    src_loc.PlacedFootprint.Footprint.Width = static_cast<UINT>(desc.Width);
    src_loc.PlacedFootprint.Footprint.Height = desc.Height;
    src_loc.PlacedFootprint.Footprint.Depth = 1;
    // 【必须是 UINT 且等于对齐后的行距】
    // 写成 tight_pitch 会直接触发调试层报错 "the row pitch is not
    // 256-byte aligned"，而那个报错信息不会提示"该对齐多少"。
    src_loc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);

    list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    // ── 转换到最终状态 —— 【必须在拷贝之后】────────────────────────
    //
    // 【这里我第一版写反了顺序，调试层给出了非常明确的报错】
    //
    // 错版：barrier 写在 CopyTextureRegion 之前。于是命令流是
    //     COPY_DEST --barrier--> final_state
    //     CopyTextureRegion(...)      ← 此时资源已经不在 COPY_DEST 了
    // 调试层的原话是：
    //     "Resource state (0xC0: NON_PIXEL_SHADER_RESOURCE|PIXEL_SHADER_RESOURCE)
    //      ... is invalid for use as a destination resource.
    //      Missing State: 0x400: COPY_DEST"
    //
    // 值得一提的是**这条错误在缓冲路径上不会出现**（那边顺序是对的），
    // 所以它只在纹理上传时暴露 —— 也就是说：两条本该对称的路径，
    // 我写的时候顺序不一致，而只有一条有测试覆盖。
    //
    // 正确顺序与缓冲路径一致：拷贝 -> barrier -> 结束。
    if (final_state != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_RESOURCE_BARRIER to_final{};
        to_final.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_final.Transition.pResource = dst;
        to_final.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_final.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        to_final.Transition.StateAfter = final_state;
        list->ResourceBarrier(1, &to_final);
    }

    list->Close();

    ComPtr<ID3D12Fence> fence;
    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        std::fprintf(stderr, "[RHI][D3D12] texture upload '%s': CreateFence failed\n", debug_name);
        list.Reset();
        allocator->Release();
        return false;
    }

    HANDLE event_handle = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (event_handle == nullptr)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] texture upload '%s': CreateEventEx failed\n", debug_name);
        list.Reset();
        allocator->Release();
        return false;
    }

    bool ok = true;
    ID3D12CommandList* lists[] = {list.Get()};
    m_command_queue->ExecuteCommandLists(1, lists);
    if (FAILED(m_command_queue->Signal(fence.Get(), 1)))
    {
        std::fprintf(stderr, "[RHI][D3D12] texture upload '%s': queue Signal failed\n", debug_name);
        ok = false;
    }
    else
    {
        ok = WaitForFence(fence.Get(), event_handle, 1, debug_name);
    }

    CloseHandle(event_handle);
    list.Reset();
    allocator->Release();

    if (!ok)
    {
        std::fprintf(stderr, "[RHI][D3D12] texture upload '%s': did not complete\n", debug_name);
    }
    return ok;
}

void D3D12Device::DrainQueue()
{
    if (!m_command_queue || !m_frame_fence || !m_fence_event)
    {
        return;
    }

    // Signal 是队列有序的 —— 这一步排在已经入队的 Present 之后，
    // 所以等它完成就等于等到"连 Present 都处理完了"。
    // 见 d3d12_device.hpp 里 DrainQueue 的完整说明。
    const uint64_t signal_value = m_next_fence_value++;
    if (FAILED(m_command_queue->Signal(m_frame_fence.Get(), signal_value)))
    {
        std::fprintf(stderr, "[RHI][D3D12] DrainQueue: queue Signal failed\n");
        return;
    }

    if (SUCCEEDED(m_frame_fence->SetEventOnCompletion(signal_value, m_fence_event)))
    {
        if (WaitForSingleObjectEx(m_fence_event, INFINITE, FALSE) != WAIT_OBJECT_0)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] DrainQueue: waiting for fence %llu failed\n",
                         static_cast<unsigned long long>(signal_value));
        }
    }
}

void D3D12Device::WaitIdle()
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "WaitIdle"))
    {
        return;
    }
    if (!m_command_queue || !m_frame_fence)
    {
        return;
    }

    // 找出所有 slot 里最大的 fence 值 —— 它代表最后一次提交
    uint64_t max_value = 0;
    for (const D3D12FrameSlot& s : m_frame_slots)
    {
        max_value = (s.fence_value > max_value) ? s.fence_value : max_value;
    }
    if (max_value == 0)
    {
        return;
    }

    if (m_frame_fence->GetCompletedValue() < max_value)
    {
        if (SUCCEEDED(m_frame_fence->SetEventOnCompletion(max_value, m_fence_event)))
        {
            WaitForSingleObjectEx(m_fence_event, INFINITE, FALSE);
        }
    }
}

// ─────────────────────────────────────────────────────────────────────
// 退役队列
//
// UE 的做法：Release() 归零 -> 塞进全局 MPMC 队列 -> render thread 每帧批量收割。
// 代价见报告：Epic 论坛有完整案例显示 GatherResourcesToDelete 每帧 >5ms。
//
// 我们的做法：按 frame slot 分槽。第 N 帧请求销毁的，第 N + frames_in_flight 帧
// 判定安全。判据来自 N-buffering 本身，不需要额外的全局结构，
// 也不会有单点热点。
// ─────────────────────────────────────────────────────────────────────
void D3D12Device::RetireObject(std::function<void()>&& deleter)
{
    if (m_retire_queue.empty())
    {
        // 设备还没初始化完，直接执行（此时 GPU 上没有任何东西）
        deleter();
        return;
    }

    // 【戳上本帧的栅栏值】
    //
    // `m_frame_slots[m_frame_index].fence_value` 在本帧的 `EndFrame` 里
    // 被设成"本帧要 signal 的值"，而那一步发生在**帧内**（在推进
    // `m_frame_index` 之前）—— 所以帧内任何时刻入队都能读到本帧的值。
    //
    // 【它把一条不变量变成代码里可见的东西】
    // 契约是"第 N 帧销毁的资源，等第 N+F 帧的栅栏过了才释放"。
    // 这条性质**原本也能成立**，但成立的理由绕：
    //   帧 N 内入队 → 落在 `queue[N % F]` → 它要等 `BeginFrame(N+F)`
    //   才被收割，而那时 `BeginFrame` 等的正是 `fence[N]` —— 于是安全。
    // 也就是说它依赖"条目会在队列里留 F 帧"这个**循环计数**的论证。
    //
    // 戳上值之后，安全条件变成 `stamp <= 本次等到的值`，**在收割处直接可见**
    // 并可直接断言，不必再推一遍循环计数。
    //
    // 【2026-10 的更正：审计报的"少等一帧"是误报】见 `CollectRetiredObjects`
    // 顶部那段——实测 `stamp` 与旧代码的 `wait_value` 相等，两种实现等价。
    const uint64_t stamp = m_frame_slots[m_frame_index].fence_value;
    m_retire_queue[m_frame_index].push_back(RetireEntry{stamp, std::move(deleter)});
    ++m_pending_retire_count;
}

void D3D12Device::CollectRetiredObjects(uint32_t frame_slot, uint64_t completed_fence)
{
    auto& queue = m_retire_queue[frame_slot];
    if (queue.empty())
    {
        return;
    }

    // ── 【2026-10 更正：审计报的"少等一帧"是**误报**，这一节记下为什么】──
    //
    // 审计（D03）的推理是：帧 N 中间 `Destroy` → 入队 `queue[N % F]` →
    // `BeginFrame(N+1)` 只等到帧 `N+1-F` 的栅栏就把整个队列清掉 →
    // **帧 N 的 GPU 工作没被等过** → 少等了整整一个流水线深度。
    //
    // 那个推理漏了一步：**`BeginFrame(N+1)` 清的不是 `queue[N % F]`。**
    // 它清的是 `queue[(N+1) % F]` —— 另一个槽。帧 N 入队的条目要一直留到
    // `BeginFrame(N+F)` 才轮到自己的槽，而**那一次等的正是 `fence[N]`**：
    //
    //     queue[N%F] 的归位点是 BeginFrame(N+F)   （循环计数，环长 F）
    //     BeginFrame(N+F) 的 wait_value == fence[N]（该槽上一次使用就是帧 N）
    //     ⇒ 释放时帧 N 的 GPU 工作**恰好已经等过**
    //
    // 而且条目在中间那些 `BeginFrame` 里**碰不到自己那个槽**，所以
    // "提前清掉"这件事在结构上不可能发生。
    //
    // 【实测证据】给入队处与收割处各加一条诊断并排打印，这个探针里：
    //     Retire stamp=4 (slot=1)  ←  新代码的戳号
    //     BeginFrame(slot=1) waited_for=4  ←  旧代码会用的值
    // **两者相等**，所以两种实现等价（`stamp <= completed` 与
    // `waited_for >= stamp` 给出同一个结论）。
    //
    // 【那这次改动留下了什么】留下的是**理由的形状**：
    // 原来"什么时候可以放"要靠上面那段循环计数的论证才成立；
    // 现在它是收割处一行可直接读的 `stamp <= completed`。
    // 一个依赖计数论证的不变量，与一个写在代码里的不变量，**值一样但可靠度不同**。
    //
    // 【为什么仍然逐条判断而不是回到 `clear()`】
    // 因为逐条判断让"这个条目还不能放"这件事在代码里**表达得出来**，
    // 而 `clear()` 只能靠读者相信循环计数是对的。多出的代价是一次
    // O(n)（队列通常只有几条）与一次比较。

    // 【留下的是"还没到"的条目，而它必须被说出来】
    // 沉默地留下会让"pending_retire 为什么还在涨"变成一个需要读代码的问题。
    // 只在真的留下时打印，所以稳态下没有输出。
    const size_t before_count = queue.size();
    queue.erase(std::remove_if(queue.begin(),
                               queue.end(),
                               [completed_fence](const RetireEntry& entry)
                               {
                                   return entry.fence_stamp <= completed_fence;
                               }),
                queue.end());

    const size_t released = before_count - queue.size();
    m_pending_retire_count -= released;

    // 【留下的是"还没到"的条目，而它必须被说出来】
    // 沉默地留下会让"pending_retire 为什么还在涨"变成一个需要读代码的问题。
    // 只在真的留下时打印，所以稳态下没有输出。
    if (!queue.empty())
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CollectRetiredObjects(slot=%u): released %zu, %zu still waiting "
                     "(their fence stamps are ahead of completed=%llu)\n",
                     frame_slot,
                     released,
                     queue.size(),
                     static_cast<unsigned long long>(completed_fence));
    }
}

// ─────────────────────────────────────────────────────────────────────
// MemoryStats / PipelineStats
//
// 【live_buffer_count / live_texture_count 现在是真的了】
// 在本轮之前它们是恒为 0 的占位，理由写在 device.hpp 里：
// "真正权威的存活对象统计来自句柄池，在它存在之前这两个字段只能是假的。
//   填一个看起来合理的数字比返回 0 更糟 —— 它会让泄漏检测在不知不觉中失效。"
//
// 那个判断是对的，现在池子有了，所以数字可以是真的。
// 这也顺带说明那条注释的价值：它明确了"什么时候才能填"，
// 而不是留一个 TODO 让人忘记。
// ─────────────────────────────────────────────────────────────────────
Device::MemoryStats D3D12Device::GetMemoryStats() const
{
    MemoryStats stats;
    stats.live_buffer_count = m_buffers.live_count();
    stats.live_texture_count = m_textures.live_count();
    stats.live_sampler_count = m_samplers.live_count();
    stats.pending_retire_count = m_pending_retire_count;
    return stats;
}

PipelineStats D3D12Device::GetPipelineStats() const
{
    // 这些数字是 the PSO KPI result line 的全部意义所在：
    //   created_count    真正编译了几个 PSO（每个可能有 100ms 级开销）
    //   cache_hit_count  省下了几次编译
    //   total_create_ms  总耗时
    // 设计文档把 PSO 数量定为两位数目标 —— 这个函数就是它的度量入口。
    return m_pipeline_stats;
}

TransitionStats D3D12Device::GetTransitionStats() const
{
    // 与 GetPipelineStats 同一个理由：把"后端发现了调用者的错误"
    // 变成返回值。见 descriptors.hpp 的 TransitionStats。
    //
    // 【这里能返回非零值，而不是一个恒为 0 的占位】
    // 因为 D3D12CommandList::Transition 在拒绝一条转换之前会先计数。
    // 一个永远返回 0 的统计是没法用来验证任何东西的 ——
    // 探针断言"故意写错后 mismatched_before == 1"会立刻失败，
    // 而不是静默通过。
    return m_transition_stats;
}

// ─────────────────────────────────────────────────────────────────────
// 后端注册
// ─────────────────────────────────────────────────────────────────────
namespace
{
Device* CreateD3D12Device(const DeviceDesc& desc)
{
    auto* device = new D3D12Device();
    if (!device->Initialize(desc))
    {
        delete device;
        return nullptr;
    }
    return device;
}
}

namespace
{
// 【P1c / C3】返回适配器总数；capacity=0/out=nullptr 时只统计。
// 与 `D3D12Device::ChooseAdapter` 使用同一个 GPU 偏好顺序，
// 于是"枚举第 i 块"与"adapter_index=i"指向同一块卡。
uint32_t EnumerateD3D12AdapterInfos(AdapterInfo* out, uint32_t capacity)
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
    {
        std::fprintf(stderr, "[RHI][D3D12] EnumerateAdapters: CreateDXGIFactory2 failed\n");
        return 0;
    }

    uint32_t total = 0;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(
                         i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                     DXGI_ERROR_NOT_FOUND;
         ++i)
    {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);

        if (out != nullptr && total < capacity)
        {
            AdapterInfo& info = out[total];
            info = AdapterInfo{};
            info.index = static_cast<uint32_t>(i);
            // 描述是 WCHAR；公共结构用 UTF-8。
            WideCharToMultiByte(CP_UTF8,
                                0,
                                desc.Description,
                                -1,
                                info.name,
                                static_cast<int>(sizeof(info.name)) - 1,
                                nullptr,
                                nullptr);
            info.vendor_id = desc.VendorId;
            info.device_id = desc.DeviceId;
            info.dedicated_video_memory = desc.DedicatedVideoMemory;
            info.is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            info.is_valid = info.name[0] != '\0';
        }
        ++total;
        adapter.Reset();
    }
    return total;
}
}  // namespace

void Backend::RegisterD3D12()
{
    Device::RegisterBackend(BackendApi::D3D12, "D3D12", &CreateD3D12Device);
    Device::RegisterAdapterEnumerator(BackendApi::D3D12, &EnumerateD3D12AdapterInfos);
}

// ── 【P1c / C3：无设备适配器枚举】────────────────────────────────
// 与旧的 `Backend::EnumerateD3D12Adapters()`（只打印）不同：这里返回
// 公共结构，供上层"选卡前"查询。枚举顺序用 HIGH_PERFORMANCE 偏好，
// 与 `ChooseAdapter` 的遍历顺序一致 —— 于是"枚举到的第几块"与
// "adapter_index 选中的是同一块"可以互相对账。
ShaderBytecodeFormat D3D12Device::GetShaderBytecodeFormat() const
{
    // 【P1c / C6】D3D12 构建的字节码是 DXIL（DXC）。
    // DXBC 降级路径存在但当前构建不产出；若将来切换，这个函数与
    // shader_loader 一起改，而不是让上层手填扩展名。
    return ShaderBytecodeFormat::DXIL;
}

}  // namespace Daedalus::RHI
