//
// rhi_clear —— M2 里程碑测试程序
//
// 目标：屏幕上出现一个随时间变化的清屏颜色，并且拖窗口不崩。
//
// 【这个文件已经写好了什么】
//   窗口创建、设备创建、主循环骨架、计时与帧统计、退出清理。
//   这些都是与渲染无关的脚手架 —— 你需要关心的只有中间那一段。
//
// 【你要写什么】
//   搜索 "TODO(M2)" —— 三处：
//     1. 创建交换链
//     2. 每帧：取后备缓冲 -> 转到渲染目标 -> 清屏 -> 转回呈现
//     3. 每帧提交后 Present
//
// 【为什么把脚手架先写好】
//   "第一步写什么"往往比"这一步难不难"更卡人。这里把边界划清楚：
//   你不需要考虑窗口怎么建、计时怎么做、异常怎么处理，
//   只需要专注在 D3D12 的交换链与同步上 —— 那才是 M2 要学的东西。
//
// 【验收标准（见 docs/M2-getting-started.md）】
//   1. 屏幕上的颜色随时间变化
//   2. 拖窗口不崩（第 3 步的 ResizeSwapChain 也要做）
//   3. 连续跑 1000 帧不出任何错误（程序会在 1000 帧后自动退出）
//
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

namespace
{

constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
// 自动退出的帧数。够长到能暴露 N-buffering 的时序问题 ——
// 这类 bug 常常在几十帧之后才出现（资源被复用、句柄被覆盖）。
// 也够短到不会让你等得不耐烦。
constexpr uint32_t kAutoExitAfterFrames = 1000;

// 名字刻意不叫 CreateWindow —— 那会撞上 windows.h 的同名宏。
//
// 【为什么现在会撞】glfw_window.hpp 为了拿到 HWND，include 了
// glfw3native.h，而它会把 <windows.h> 拉进来。于是 windows.h 的宏
// （CreateWindowA/W、以及 min/max 之类）会污染**每一个**包含该头文件的
// 翻译单元 —— 包括本来完全不碰 Win32 的测试程序。
//
// 表现是 "error C2872: 'CreateWindowExA': ambiguous symbol" 这类
// 看起来毫无道理的报错。改名是最省事的规避；更彻底的做法是在
// glfw3native.h 之前定义 WIN32_LEAN_AND_MEAN + NOMINMAX（那个头自己
// 也会试着定义，但不是所有版本都可靠）。
std::unique_ptr<Daedalus::WindowSystem> MakeDaedalusWindow(uint32_t width, uint32_t height)
{
    auto window = std::make_unique<Daedalus::GlfwWindow>();

    Daedalus::WindowCreateInfo info;
    info.width = static_cast<uint16_t>(width);
    info.height = static_cast<uint16_t>(height);
    info.title = "Daedalus - M2 Clear Screen";
    window->Initialize(info);

    return window;
}

// 随时间变化的清屏色。
//
// 用时间而不是帧号做参数，是为了让"画面在动"这件事本身成为一个验证：
// 如果颜色不动，说明 Present 没生效或主循环没跑；如果变化不平滑，
// 说明帧循环有问题。静态颜色无法区分"渲染成功"和"只清了第一帧"。
void ComputeClearColor(float seconds, float rgba[4])
{
    rgba[0] = 0.5f + 0.5f * std::sin(seconds * 1.1f);
    rgba[1] = 0.5f + 0.5f * std::sin(seconds * 1.7f + 2.0f);
    rgba[2] = 0.5f + 0.5f * std::sin(seconds * 2.3f + 4.0f);
    rgba[3] = 1.0f;
}

}  // namespace

int main(int argc, char* argv[])
{
    const bool unbounded = (argc > 1 && std::strcmp(argv[1], "--unbounded") == 0);

    Daedalus::RHI::InitializeRHI();

    Daedalus::RHI::DeviceDesc device_desc;
    device_desc.api = Daedalus::RHI::BackendApi::D3D12;
    device_desc.enable_validation = true;
    device_desc.frames_in_flight = 2;
    device_desc.adapter_index = 0;
    device_desc.debug_name = "DaedalusClear";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[clear] FAILED: could not create device\n");
        return 1;
    }

    Daedalus::RHI::LogDeviceCaps(device->GetCaps());

    std::unique_ptr<Daedalus::WindowSystem> window = MakeDaedalusWindow(kWidth, kHeight);

    // ═════════════════════════════════════════════════════════════════
    // 创建交换链
    //
    // 这一段已经写好了 —— 你要实现的是它下面的后端部分
    // （d3d12_resources.cpp 里的 D3D12Device::CreateSwapChain）。
    //
    // 后端还没实现时，CreateSwapChain 返回无效句柄（不是崩溃）。
    // 这是刻意的：让"未实现"变成一个可检测、可报错的状态，
    // 而不是一个崩溃或者静默的空操作。
    // ═════════════════════════════════════════════════════════════════
    Daedalus::RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();  // Windows 上是 HWND
    swap_desc.width = kWidth;
    swap_desc.height = kHeight;
    // format 默认已是 B8G8R8A8_UNORM —— flip model 只接受它。
    // 改成 R8G8B8A8_UNORM 会得到 DXGI_ERROR_INVALID_CALL，且错误信息
    // 不会提示是格式问题。
    // buffer_count 默认 3，vsync 默认 true。

    Daedalus::RHI::SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);

    const bool swap_chain_ready = swap_chain.IsValid();
    if (!swap_chain_ready)
    {
        std::printf("\n[clear] ================================================\n");
        std::printf("[clear]  M2 NOT IMPLEMENTED YET\n");
        std::printf("[clear]  CreateSwapChain returned an invalid handle.\n");
        std::printf("[clear]  Implement D3D12Device::CreateSwapChain in\n");
        std::printf("[clear]  engine/source/runtime/function/render/rhi/d3d12/\n");
        std::printf("[clear]  d3d12_resources.cpp, then re-run.\n");
        std::printf("[clear]  See docs/M2-getting-started.md\n");
        std::printf("[clear] ================================================\n\n");
        std::printf("[clear] Running in HARNESS-ONLY mode: window + frame loop +\n");
        std::printf("[clear] timing, with no rendering. This proves the plumbing\n");
        std::printf("[clear] works; it does NOT prove M2 works.\n\n");
    }

    std::printf("\n=== M2 frame loop ===\n");
    std::printf("[clear] up to %u frames, then auto exit (use --unbounded to keep going)\n",
                kAutoExitAfterFrames);

    const auto start_time = std::chrono::steady_clock::now();
    auto last_frame = start_time;

    uint32_t frame_index = 0;
    uint32_t fps_reported = 0;

    while (true)
    {
        window->ProcessMessage();
        if (window->ShouldClose())
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const double delta = std::chrono::duration<double>(now - last_frame).count();
        last_frame = now;

        const double elapsed = std::chrono::duration<double>(now - start_time).count();

        // 本帧要用的清屏色。
        //
        // 【为什么这里就先算出来，尽管生产代码里它应该出现在下面的 TODO 块里】
        // 因为 TODO 注释里的代码片段是**没有被编译器验证过**的 ——
        // 你照着写时可能发现函数名、参数、返回类型对不上，而这个脚手架
        // 自己却编译通过了（MSVC 对未引用的内部函数不报警）。
        // 在这里真调用一次，就把它变成了签名受编译器保护的代码。
        float clear_color[4];
        ComputeClearColor(static_cast<float>(elapsed), clear_color);

        // ── 帧开始 ───────────────────────────────────────────────────
        device->BeginFrame();

        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        if (cmd == nullptr)
        {
            std::fprintf(stderr, "[clear] FAILED: GetCommandList returned null\n");
            break;
        }

        cmd->Begin();

        // ═════════════════════════════════════════════════════════════
        // 录制一帧 —— 交换链可用时才走这条路
        //
        // 这一整块也需要你在后端实现：
        //   d3d12_command_list.cpp 里的 Transition / SetRenderTargets /
        //   ClearRenderTarget，以及 d3d12_resources.cpp 里的
        //   GetCurrentBackBuffer。
        // 每处都留了带 D3D12 文档指引的 TODO 注释。
        //
        // 【最容易漏的一步是 ④ 转回 PRESENT】
        // 漏掉它的症状非常有特征：**第一帧正常、第二帧开始黑屏**。
        // 因为下一次 Present 时资源还停在 RENDER_TARGET 状态。
        // 记住这个症状，它能帮你省掉大量排查时间。
        // ═════════════════════════════════════════════════════════════
        if (swap_chain_ready)
        {
            using namespace Daedalus::RHI;

            const TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);

            // ① 转到渲染目标。before 必须与它当前的状态一致 ——
            //    第一次是 Present，之后每次 Present 完也都是 Present。
            cmd->Transition(back_buffer, ResourceState::Present, ResourceState::RenderTarget);

            // ② 开始 pass：附着点 + 清屏值一次给出。
            //    后端里必须同时设置 viewport 与 scissor —— 它们属于
            //    命令列表状态，不属于 PSO。忘记设置的表现是
            //    "什么都没画出来"且调试层不报错。
            //
            //    【清屏为什么写在这里】
            //    LoadOp::Clear 是"pass 开始时清掉这个附着点"，
            //    不是一条可以随便插入的命令。这么写是因为 Vulkan
            //    的 loadOp 只在 pass 开始时能定 —— 见 command_list.hpp。
            CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(
                0, clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
            cmd->SetRenderTargets(targets);

            // ③ 结束 pass。转换状态必须在 pass 之外 —— 状态转换会改变
            //    图像布局，而 pass 内的布局是固定的。
            cmd->EndRenderPass();

            // ④ 【关键】转回 PRESENT，供下一次 Present 使用
            cmd->Transition(back_buffer, ResourceState::RenderTarget, ResourceState::Present);
        }

        cmd->End();

        // ── 帧结束 ───────────────────────────────────────────────────
        // Present 由 Device::EndFrame 内部完成（提交 + Signal 之后）。
        // Device 接口刻意不暴露 Present：它和 fence 等待一样属于
        // 帧生命周期的内部实现，上层不该关心。
        device->EndFrame();

        // ── 统计 ─────────────────────────────────────────────────────
        ++frame_index;
        if (++fps_reported >= 60)
        {
            fps_reported = 0;
            const double fps = 1.0 / (delta > 0.0 ? delta : 1.0);
            // 把清屏色一起打出来：等交换链接好之后，
            // 屏幕上的颜色应该与这里的数值对得上 —— 这是一个免费的交叉验证。
            std::printf("[clear] frame %5u   %5.1f FPS   %5.2f ms   clear = (%.2f, %.2f, %.2f)\n",
                        frame_index,
                        fps,
                        delta * 1000.0,
                        clear_color[0],
                        clear_color[1],
                        clear_color[2]);
            std::fflush(stdout);
        }

        if (!unbounded && frame_index >= kAutoExitAfterFrames)
        {
            std::printf("[clear] reached %u frames without errors\n", kAutoExitAfterFrames);
            break;
        }
    }

    // ── 清理 ─────────────────────────────────────────────────────────
    //
    // 顺序：先销毁交换链，再销毁设备（内部 WaitIdle + 清空退役队列），
    // 最后销毁窗口。
    // 反过来的话，设备析构时可能还在引用一个已经被销毁的窗口 ——
    // 这是退出时崩溃最常见的原因。
    //
    // 【下面每一行都必须 fflush】
    //
    // 这两条打印恰好落在"已知会崩的拆除路径"上，而 stdout 是**块缓冲**的：
    // 进程被 D3D12 运行时直接终止时，缓冲区里没刷出去的内容会整个丢掉。
    //
    // 实测后果：`shutting down` 与 `live_buffers=` 两行**都不出现**，
    // 于是排查时看到的最后一条输出是第 900 帧的 FPS ——
    // 一个完全无害的位置。而"这两行到底打没打出来"恰恰是判断
    // "崩溃发生在 DestroySwapChain 之前还是之后"的唯一依据。
    //
    // 上面 FPS 那行的 fflush 是早就有的，所以它能活下来；
    // 这里漏了，于是把最需要的信息丢了。
    // 这与 known-issue-dxgi-teardown.md 里那条教训是同一件事：
    // **崩溃路径上的输出必须显式刷新。**
    std::printf("\n[clear] shutting down after %u frames\n", frame_index);
    std::fflush(stdout);

    if (swap_chain_ready)
    {
        device->DestroySwapChain(swap_chain);
    }

    const Daedalus::RHI::Device::MemoryStats stats = device->GetMemoryStats();
    std::printf("[clear] live_buffers=%llu live_textures=%llu pending_retire=%llu\n",
                static_cast<unsigned long long>(stats.live_buffer_count),
                static_cast<unsigned long long>(stats.live_texture_count),
                static_cast<unsigned long long>(stats.pending_retire_count));
    // 这一行是判断"后备缓冲引用有没有被释放干净"的**唯一探针**：
    // 交换链已销毁之后 live_textures 应当是 0。不是 0 就说明纹理池里
    // 还留着条目，而它们会在设备析构时才释放 —— 那正是退出崩溃的位置。
    std::fflush(stdout);

    Daedalus::RHI::Device::Destroy(device);
    window->ShutdownSystem();
    window.reset();

    std::printf("[clear] done\n");
    return 0;
}
