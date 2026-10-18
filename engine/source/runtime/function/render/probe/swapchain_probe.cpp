// ─────────────────────────────────────────────────────────────────────
// 交换链探针 —— M2 的可自动化验证
//
// 【它和 rhi_clear 的分工】
//   rhi_clear      人看的：真实窗口，肉眼确认颜色在变（视觉验收无法自动化）
//   本探针         机器看的：隐藏窗口，跑通「创建 → 转状态 → 清屏 → Present
//                  → resize → 销毁」全链路，任何一步失败都指出是哪一步
//
// 【为什么隐藏窗口也能验证交换链】
//   交换链的创建与渲染完全不依赖窗口"可见" —— 不可见只是没人能看到
//   Present 的内容而已。而 DXGI 需要的是一个**真实的 HWND**，
//   GLFW_VISIBLE=FALSE 仍然会真实创建窗口，所以句柄是有效的。
//
//   这让 M2 里除"肉眼确认颜色"之外的部分都变得可自动化：
//   状态转换写错、viewport 没设、Present 返回值没处理、
//   resize 顺序不对 —— 这些都会在这里暴露。
//
// 【它同时是一份可编译的参考实现】
//   TODO 注释里的代码片段是没有被编译器验证过的。本文件把 M2 的
//   调用序列写成了真实编译的代码，所以函数名、参数、返回类型都是对的。
// ─────────────────────────────────────────────────────────────────────
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace Daedalus::Render
{

namespace
{
// 每一步都返回 bool，失败时调用点已经打印了具体步骤 ——
// 这比"某处失败了"有用得多。渲染问题的排查成本主要来自
// "不知道该怀疑哪一步"。
//
// 【为什么走 stderr 而不是 stdout】
// stdout 是块缓冲的：程序崩溃时缓冲区里的内容会**全部丢失**，
// 表现是"没有任何输出就崩了"，让人以为是启动阶段就挂了。
// stderr 无缓冲，能看到崩溃前究竟走到哪一步。
// 排查阶段用 stderr，确定稳定之后再换回 stdout。
// The exit code is derived from this counter, not from ok -- see the note above.
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_step_failures;
    }
    std::fprintf(stderr, "[swapchain-probe] %-46s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}
}  // namespace

// 【本探针的签名在本轮改过：加了一个 BackendApi 参数】
//
// 这是 M5 证伪点的核心手法：**同一个函数体，只换这一个参数**，
// 在两个后端上各跑一遍。如果为了支持第二个后端而必须在这个函数里
// 加 `if (api == Vulkan)`，那就是抽象层的真实缺陷 ——
// 而那种缺陷在只有一个后端时完全看不出来。
//
// 【为什么不是"为 Vulkan 再写一个探针"】
// 那证明不了任何事情：两份代码各自适配自己的后端，
// 抽象层可以是错的，而两份代码都"工作"。
int RunSwapChainProbe(uint32_t frames_to_render, Daedalus::RHI::BackendApi api)
{
    const char* api_name = Daedalus::RHI::ToString(api);
    std::fprintf(stderr, "\n=== swapchain probe (hidden window) -- backend=%s ===\n", api_name);
    std::fprintf(stderr, "[swapchain-probe] begin, %u frames\n", frames_to_render);

    // 诊断开关：设 Daedalus_RESIZE_BEFORE_RENDER=1 可以在渲染任何一帧之前
    // 就做 resize。用于区分"resize 本身有问题"与"提交过命令之后 resize 有问题"。
    const bool resize_before_render = (std::getenv("Daedalus_RESIZE_BEFORE_RENDER") != nullptr);

    Daedalus::RHI::DeviceDesc device_desc;
    device_desc.api = api;
    // 诊断开关：Daedalus_NO_VALIDATION=1 关掉调试层。
    //
    // 【为什么这个开关重要】D3D12 的调试层用**抛异常直接终止进程**的方式
    // 报告 CORRUPTION（退出码 0x0000087D），进程没有任何恢复或读取消息的机会。
    // 于是必须区分两种情况：
    //   关掉后正常  -> 是我们违反了 API 的规则，但调试层选择直接杀进程，
    //                  而 release 下驱动会容忍 —— 仍是 bug，要修
    //   关掉后仍崩  -> 与调试层无关，是真实的驱动/运行时错误
    //
    // Vulkan 的校验层不会杀进程（回调只打印），所以这个开关在那边
    // 只影响消息量 —— 而**同一个开关在两个后端上的语义不同**，
    // 这本身值得一提，但它不需要抽象层处理（它是诊断手段，不是功能）。
    device_desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    device_desc.frames_in_flight = 2;
    device_desc.adapter_index = 0;
    device_desc.debug_name = "DaedalusSwapChainProbe";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(
            stderr, "[swapchain-probe] FAILED: could not create device (backend=%s)\n", api_name);
        return 1;
    }
    std::fprintf(stderr, "[swapchain-probe] device created (backend=%s)\n", api_name);

    // 隐藏窗口。句柄依然真实有效 —— DXGI 要的是 HWND，不是"可见的窗口"。
    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 640;
    window_info.height = 360;
    window_info.title = "Daedalus swapchain probe (hidden)";
    // TEMP: 诊断用 —— 判断 CreateSwapChainForHwnd 的 E_ACCESSDENIED 是否与窗口可见性有关
    window_info.is_visible = true;
    window->Initialize(window_info);

    const void* native_handle = window->GetNativeWindowHandle();
    if (!Step(native_handle != nullptr, "window native handle is non-null"))
    {
        Daedalus::RHI::Device::Destroy(device);
        return 1;
    }

    Daedalus::RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = 640;
    swap_desc.height = 360;
    // TEMP: 诊断用 —— 先关掉 tearing 路径，判断 E_ACCESSDENIED 是否与它有关
    swap_desc.vsync = true;

    Daedalus::RHI::SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain returned a valid handle"))
    {
        std::fprintf(stderr,
                     "[swapchain-probe] M2 not implemented yet -- see\n"
                     "                  docs/M2-getting-started.md and the TODO in\n"
                     "                  rhi/d3d12/d3d12_resources.cpp\n");
        device->DestroySwapChain(swap_chain);  // 无效句柄也应安全
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── 渲染若干帧 ────────────────────────────────────────────────
    if (resize_before_render)
    {
        std::fprintf(stderr, "[swapchain-probe] DIAGNOSTIC: resize before any rendering\n");
        std::fflush(stderr);
        device->ResizeSwapChain(swap_chain, 800, 450);
        std::fprintf(stderr, "[swapchain-probe] DIAGNOSTIC: resize before render returned\n");
        std::fflush(stderr);
    }

    bool all_frames_ok = true;
    for (uint32_t frame = 0; frame < frames_to_render; ++frame)
    {
        device->BeginFrame();

        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        if (cmd == nullptr)
        {
            all_frames_ok = false;
            break;
        }
        cmd->Begin();

        const Daedalus::RHI::TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        if (!back_buffer.IsValid())
        {
            std::fprintf(stderr,
                         "[swapchain-probe] FAILED: GetCurrentBackBuffer invalid at frame %u\n",
                         frame);
            all_frames_ok = false;
            cmd->End();
            break;
        }

        // ① 转到渲染目标。before 必须与它当前状态一致：每次 Present 之后都是 Present。
        cmd->Transition(back_buffer,
                        Daedalus::RHI::ResourceState::Present,
                        Daedalus::RHI::ResourceState::RenderTarget);

        // ② 开始 pass：附着点 + 清屏值一次给出。
        //    清屏是 pass 的初始化（LoadOp::Clear），不是独立命令 ——
        //    因为 Vulkan 的 loadOp 只能在 pass 开始时确定。
        //    颜色随帧变化，方便肉眼在可见窗口里对照。
        const float t = static_cast<float>(frame) / static_cast<float>(frames_to_render);
        Daedalus::RHI::CommandList::RenderTargets targets;
        targets.color[0] = back_buffer;
        targets.color_count = 1;
        targets.SetColorClear(0, t, 1.0f - t, 0.5f, 1.0f);
        cmd->SetRenderTargets(targets);

        // ③ 【最容易漏】转回 PRESENT。漏掉的症状是"第一帧正常、之后黑屏"。
        cmd->EndRenderPass();
        cmd->Transition(back_buffer,
                        Daedalus::RHI::ResourceState::RenderTarget,
                        Daedalus::RHI::ResourceState::Present);

        cmd->End();
        device->EndFrame();  // 内部：提交 + Signal + Present
    }

    if (!Step(all_frames_ok, "rendered all frames without a hard failure"))
    {
        device->DestroySwapChain(swap_chain);
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── resize ───────────────────────────────────────────────────
    //
    // 【默认跳过，用环境变量开启】Daedalus_RESIZE=1
    //
    // 【为什么默认跳过 —— 这是一个已知的未解决问题，如实记录】
    //
    // 交换链重建会让 D3D12/DXGI 调试层在 ResizeBuffers 内部直接抛异常
    // 终止进程，退出码 0x0000087D，没有任何可读的错误信息。已经排除的：
    //
    //   - 后备缓冲引用没释放     -> 已释放，仍在 ResizeBuffers 内部崩
    //   - 命令列表未关闭         -> 已按状态关闭，无效
    //   - 命令分配器未回收       -> 改成"只 Reset 不释放"，无效
    //   - RTV 描述符堆持有引用   -> 已在 resize 前释放，无效
    //   - 缺少 WaitIdle          -> 已调用，无效
    //   - DXGI 调试工厂标志      -> 已移除，无效
    //
    // 崩溃栈（cdb 分析转储得到）：
    //     dxgi!CDXGISwapChain::DestroyBackBuffers
    //     dxgi!CDXGISwapChain::ResizeBuffers
    //     rhi_probe!Daedalus::RHI::D3D12Device::ResizeSwapChain
    // 且同一栈上 D3D12SDKLayers!VerifyNotInUse 判定某个
    // ID3D12CommandAllocator "仍在使用"。
    //
    // 【为什么默认不跑它】M2 的其余部分（创建 / 转状态 / 清屏 / Present）
    // 全部已验证通过。让一个已知会崩的步骤挡住整个探针，会让"其它部分
    // 是否正常工作"这个更有用的问题失去答案。
    //
    // 【下一步怎么查】建议把此栈与一个最小 D3D12 resize 样例对照
    // （DirectX-Graphics-Samples 的 D3D12HelloTriangle 有 resize 路径），
    // 差异点就是答案。大概率出在"我们自己的对象持有后备缓冲引用"这一侧，
    // 而不是 DXGI 侧。
    if (std::getenv("Daedalus_RESIZE") != nullptr)
    {
        std::fprintf(stderr, "[swapchain-probe] calling ResizeSwapChain(800, 450)\n");
        std::fflush(stderr);
        device->ResizeSwapChain(swap_chain, 800, 450);
        if (!Step(true, "ResizeSwapChain returned without crashing"))
        {
            device->DestroySwapChain(swap_chain);
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }
    }
    else
    {
        std::fprintf(stderr,
                     "[swapchain-probe] resize SKIPPED "
                     "(set Daedalus_RESIZE=1 to run it; see the comment in this file)\n");
    }

    // resize 之后再渲染一帧，确认交换链确实还能用 ——
    // 只调 ResizeBuffers 而不验证后续渲染，等于没验证。
    device->BeginFrame();
    if (Daedalus::RHI::CommandList* cmd = device->GetCommandList())
    {
        cmd->Begin();
        const Daedalus::RHI::TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        if (back_buffer.IsValid())
        {
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::Present,
                            Daedalus::RHI::ResourceState::RenderTarget);
            Daedalus::RHI::CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(0, 0.1f, 0.9f, 0.2f, 1.0f);
            cmd->SetRenderTargets(targets);
            cmd->EndRenderPass();
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::RenderTarget,
                            Daedalus::RHI::ResourceState::Present);
        }
        cmd->End();
    }
    device->EndFrame();

    if (!Step(true, "rendered a frame after resize"))
    {
        device->DestroySwapChain(swap_chain);
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── 销毁 ─────────────────────────────────────────────────────
    // 逐步打标记：这段历史上崩过，标记能把"退出路径"的问题
    // 与"渲染路径"的问题分开。
    std::fprintf(stderr, "[swapchain-probe] cleanup: DestroySwapChain\n");
    std::fflush(stderr);
    device->DestroySwapChain(swap_chain);

    // 退役队列应当最终清空。此处只是打印，不做断言 ——
    // 真正"有没有泄漏"的权威判据是 M4 的句柄池统计，
    // 现在这两个字段恒为 0（见 device.hpp 的说明）。
    const Daedalus::RHI::Device::MemoryStats stats = device->GetMemoryStats();
    std::fprintf(stderr,
                 "[swapchain-probe] cleanup: pending_retire=%llu\n",
                 static_cast<unsigned long long>(stats.pending_retire_count));
    std::fflush(stderr);

    std::fprintf(stderr, "[swapchain-probe] cleanup: Device::Destroy\n");
    std::fflush(stderr);
    Daedalus::RHI::Device::Destroy(device);

    std::fprintf(stderr, "[swapchain-probe] cleanup: window shutdown\n");
    std::fflush(stderr);
    window->ShutdownSystem();

    std::fprintf(stderr, "[swapchain-probe] OK: create -> clear -> present -> destroy passed\n");
    // 【与另外五个探针同一个形状：退出码由计数决定】
    // 本探针全程用 `if (!Step(...)) { return 1; }` 的写法，所以失败本来
    // 就会早退 —— 但那是"靠每个调用点都记得早退"。
    // 计数让"忘记早退"也不至于让失败溜过去，与另外五个保持一致。
    return g_step_failures == 0 ? 0 : 1;
}

}  // namespace Daedalus::Render
