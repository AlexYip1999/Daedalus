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
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/window/glfw_window.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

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

    // 在渲染**任何一帧之前**做一次 resize。
    //
    // 【以前它是诊断开关（要设环境变量才跑），现在默认开启】
    // 原因是本轮做的一次二分实验，结果很干净：
    //     渲染之前 resize  -> **成功**（两个后端都是）
    //     渲染之后 resize  -> 崩在 ResizeBuffers 内部（D3D12）
    // 也就是说"resize 本身"是好的，坏的是"提交过命令之后再 resize"。
    // 既然好的那一半一直能用、却从来没被测过，那就该把它纳入默认路径：
    // **resize 此前在本项目里的测试覆盖是零。**
    //
    // 【为什么这是覆盖率的实质提升，而不是把诊断转正】
    // 原来这一段的唯一"断言"是 Step(true, ...) —— 一句永远为真的话。
    // 也就是说即使 ResizeSwapChain 什么都没做（甚至整个函数体是空的），
    // 探针也照样报 ok。现在换成两条真的会失败的断言（见下面 resize 之后）。
    //
    // 设 Daedalus_NO_RESIZE=1 可以关掉它。
    const bool resize_before_render = (std::getenv("Daedalus_NO_RESIZE") == nullptr);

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
    // 【这一行曾经是 `is_visible = true`，带着一条 `TEMP: 诊断用` 的注释】
    //
    // 那条诊断问的是"`CreateSwapChainForHwnd` 的 `E_ACCESSDENIED` 是不是
    // 与窗口可见性有关"。**答案是否定的** —— 那次调查的结论是 D22：
    // `ResizeSwapChain` 没有给 back-buffer 条目设 `info.format`，于是
    // 行距算不出来、缓冲大小是 0。与可见性无关。
    //
    // 诊断撤掉之后这一行却留了下来，而它的代价是实打实的：
    //   * 标题写着 `(hidden)`，实际却弹出一个**可见窗口**
    //   * 验收脚本跑到这里会弹窗并抢焦点，一次运行 1–3 分钟
    //   * 它与另外 6 个探针**不一致** —— 那些都是
    //     `is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr)`
    //   * 结果是"跑验收会把用户的桌面卡住"，而那不是任何人的本意
    //
    // 现在与其它探针一致：默认隐藏，要看就设 `Daedalus_VISIBLE=1`。
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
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
    // 【这里是**故意**不开 tearing 的那个探针】（原来这一行带着一条
    // `TEMP: 诊断用` 的注释，问"E_ACCESSDENIED 是不是与 tearing 有关"）
    //
    // `SwapChainDesc::vsync` 的默认值本来就是 `true`（见 `descriptors.hpp`），
    // 所以这行赋值**不改变任何行为** —— 它是一句"这里的 vsync 是开着的"。
    // 而这句话值得留着：**另外 6 个探针全都显式设 `vsync = false`**
    // （为了跑得快），只有这一个走 vsync 开的路径。删掉它，下一个读的人
    // 会以为这里漏了设置、或者以为探针都一样。
    //
    // 那次诊断的答案本身也是否定的：`E_ACCESSDENIED` 的成因是 D22
    // （`ResizeSwapChain` 没给 back-buffer 条目设 `info.format`），
    // 与 tearing、与窗口可见性都无关。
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

    bool resized = false;

    // ── 【P1c-1b：交换链的"实际"状态必须可查询】──────────────────
    //
    // 【为什么需要它】`resize` 的实际尺寸在 D3D12 上=请求值、在 Vulkan 上
    // 由 surface 决定（可能保持 640x360）。没有这个查询之前，上层只能把
    // 请求值当实际值 —— Vulkan 上那是一个假事实。
    {
        const Daedalus::RHI::SwapChainInfo created = device->GetSwapChainInfo(swap_chain);
        const bool created_ok = created.is_valid && created.width == swap_desc.width &&
                                created.height == swap_desc.height &&
                                created.format == swap_desc.format;
        if (!Step(created_ok, "GetSwapChainInfo reports the created size/format"))
        {
            device->DestroySwapChain(swap_chain);
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }

        const bool invalid_ok =
            !device->GetSwapChainInfo(Daedalus::RHI::SwapChainHandle{}).is_valid;
        if (!Step(invalid_ok, "GetSwapChainInfo(invalid handle) reports is_valid=false"))
        {
            device->DestroySwapChain(swap_chain);
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }
    }

    // ── 零尺寸的交换链必须被拒绝（两个后端）──────────────────────
    //
    // 【为什么要主动打这一次】D3D12 的创建路径本轮才补上这条检查
    // （Vulkan 侧一直有，D3D12 自己的 resize 路径也一直有），
    // 而正常的调用方不会传 0 —— 不主动触发的话它没有调用点。
    //
    // 【这条断言在本机**不可证伪**，必须说清楚】
    // 把 D3D12 那条新检查注入掉之后实测：`CreateSwapChainForHwnd`
    // **自己就失败了**（0x80070005 / E_ACCESSDENIED），句柄照样无效，
    // 于是这条断言照样报 ok —— 探针的 Step 失败数保持在 0。
    //
    // 所以这条断言守的是"两个后端语义一致"（都返回无效句柄），
    // 而**真正的判据是日志里的那句 "zero extent"** —— 验收脚本查的是它，
    // 因为它才是"我们的检查真的跑了"的证据。
    // 我一开始以为这条检查拦下了一个"本来会静默成功"的调用，那是错的。
    {
        std::fprintf(stderr,
                     "[swapchain-probe] the next backend message MUST be a refusal "
                     "(expected, NOT a failure): zero-extent swap chain\n");
        Daedalus::RHI::SwapChainDesc zero_desc = swap_desc;
        zero_desc.width = 0;
        zero_desc.height = 0;
        const Daedalus::RHI::SwapChainHandle zero_chain = device->CreateSwapChain(zero_desc);
        if (!Step(!zero_chain.IsValid(), "a zero-extent swap chain yields an invalid handle"))
        {
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }
    }

    // ── 渲染若干帧 ────────────────────────────────────────────────
    if (resize_before_render)
    {
        std::fprintf(stderr, "[swapchain-probe] resize before any rendering: 640x360 -> 800x450\n");
        std::fflush(stderr);
        device->ResizeSwapChain(swap_chain, 800, 450);
        resized = true;
        // 【这里没有断言 —— 而且这是有意的】
        // "resize 成功了没有"在下一步才有可判定的证据（后备缓冲能不能用、
        // 有没有泄漏）。在调用点立刻写一句"返回了"是没有信息量的：
        // 崩溃会让进程直接消失，不需要断言来告诉我们。
        std::fprintf(stderr, "[swapchain-probe] resize returned\n");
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
    // ── resize（渲染之后）─────────────────────────────────────────
    //
    // 【2026-09：默认执行。它曾经默认跳过，理由是规避一个崩溃 —— 而那个崩溃修好了】
    //
    // 历史：渲染**之后**的 resize 会让 D3D12 在 ResizeBuffers 内部直接终止
    // 进程（退出码 0x0000087D，无任何可读错误）。当时把它挡在
    // `Daedalus_RESIZE=1` 后面，理由是"让一个已知会崩的步骤挡住整个探针，
    // 会让『其它部分是否正常』这个更有用的问题失去答案"。
    //
    // 那个崩溃的根因是 **Present 没有被任何 fence 覆盖**：
    // `EndFrame` 的顺序是「提交 → Signal → Present」，Signal 在 Present
    // **之前**（那个顺序对帧循环是对的），于是 `WaitIdle()` 返回时 Present
    // 可能仍在收尾，而它同样引用后备缓冲。
    // 修法是 `D3D12Device::DrainQueue()` —— 在 Present 之后再 Signal 一次并等待
    // （Signal 队列有序，等它等于等 Present 收尾）。详见
    // docs/known-issue-dxgi-teardown.md 与 docs/known-issue-d3d12-resize.md。
    //
    // 【所以开关被撤掉了，而不是保留一个"默认不跑"的路径】
    // 保留默认跳过 = **这条路径永远不被验收脚本覆盖**。而它恰恰是缺陷
    // 出现过的地方 —— 让最需要被盯着的那条路径躲在开关后面，是方向反的。
    //
    // 现在：渲染前、渲染后两次 resize 都是默认路径，各带真会失败的断言
    // （还能用、旧后备缓冲不泄漏）。
    //
    // 【仍保留 `Daedalus_RESIZE=1` 作为"显式要求"】它的值不再影响分支 ——
    // 留着是因为文档与外部脚本可能还在设置它，而"设了却什么都不发生"
    // 比"设了会报错"更难查。真正想跳过的人应该改代码，而不是设环境变量。
    //
    // 【时序那条线：已证伪，别再试】
    // `Daedalus_RESIZE_SLEEP` 试过 1 秒等待，无效 —— 所以"再等一会儿"
    // 从来不是答案，缺的是**一次覆盖 Present 的等待**，不是更长的时间。
    //
    // 【完整记录】
    //     docs/known-issue-dxgi-teardown.md   （根因与修法，标题已是"已解决"）
    //     docs/known-issue-d3d12-resize.md    （二分实验、引用计数实测、已证伪的假设）
    {
        // 【保留 `Daedalus_RESIZE` 这个名字，但不再让它决定分支】
        // 它现在只是一个"文档化的历史名"：外部脚本与旧笔记可能还在设置它。
        // 显式读一次并丢弃，是为了让"这个开关已经不起作用"写在代码里 ——
        // 否则下一个人会以为设了它就能跳过 resize。
        (void)std::getenv("Daedalus_RESIZE");

        // 【这一段里的"帧栅栏覆盖不了 Present"就是根因，虽然当时被判为错的】
        //
        // 原注释写着"实测结论：这个假设是错的"—— 因为它试的是加 1 秒等待，
        // 而**等待时间从来不是变量**。真正的修法是"在 Present 之后再 Signal
        // 一次"，不是"等更久"。所以那条假设的后半段（"再等一等就好了"）确实
        // 被证伪了，但前半段（"Present 不受帧栅栏覆盖"）**正是答案**。
        //
        // ── 【第 22 轮：`Daedalus_RESIZE_SLEEP` 那段睡眠删掉了】────────
        //
        // 它是一次门控的 `sleep_for(1000ms)`，而**它自己的注释就写着
        // "这个实验已经跑过，它不修复那个崩溃"** —— 一个被证伪的实验，
        // 留着它只会让人以为它还有用。
        //
        // 更要紧的是它属于**同一类东西**：靠"停下来等一会儿"去观察
        // 时序问题的遗留。第 18 轮之后这类问题有更好的手段
        // （`WaitCount` / `WaitMicros` / `FramesBehind` 是可查询的量），
        // 不需要停下进程。

        // 【用 1024x576 而不是 800x450】
        // 默认路径上渲染之前已经 resize 到 800x450 了；这里再用同一个尺寸
        // 的话，"resize 到底有没有发生"就看不出来。换一个尺寸之后，
        // 后备缓冲的尺寸变化本身就证明这一次真的执行了。
        std::fprintf(stderr, "[swapchain-probe] calling ResizeSwapChain(1024, 576)\n");
        std::fflush(stderr);
        device->ResizeSwapChain(swap_chain, 1024, 576);
        resized = true;
        // 【这里原来写的是 Step(true, "ResizeSwapChain returned without crashing")】
        //
        // 那**不是断言** —— Step 的第一个参数恒为 true，所以它永远不会失败。
        // 一句永远为真的断言，与一句不存在的断言，后果完全一样：
        // 即使 ResizeSwapChain 的函数体是空的，这行也照样报 ok。
        //
        // 删掉它，而不是把它改成一句废话。真正的判据在下面：
        // resize 之后交换链还能不能用、旧的后备缓冲有没有泄漏。
        std::fprintf(stderr, "[swapchain-probe] resize after rendering returned\n");
        std::fflush(stderr);
    }

    // resize 之后再渲染一帧，确认交换链确实还能用 ——
    // 只调 ResizeBuffers 而不验证后续渲染，等于没验证。
    //
    // 【这里原来是一句 Step(true, "rendered a frame after resize")】
    // 与上面那处同样的毛病：恒为真。所以"resize 之后交换链还能不能用"
    // 这件事，本项目从来没有被任何东西检验过。
    //
    // 现在换成两条真会失败的断言：
    //   ① 后备缓冲仍然解析得出、尺寸非零 —— resize 之后拿不到可用缓冲，
    //      正是"resize 做坏了"最直接的表现
    //   ② 存活纹理数仍然是 3 —— 旧的后备缓冲必须真的被释放掉。
    //      泄漏的后果是每 resize 一次多 3 张，而**画面看起来完全正常**。
    uint32_t live_textures_after_resize = 0;
    bool back_buffer_ok = false;
    uint32_t bb_width = 0;
    uint32_t bb_height = 0;

    device->BeginFrame();
    if (Daedalus::RHI::CommandList* cmd = device->GetCommandList())
    {
        cmd->Begin();
        const Daedalus::RHI::TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        if (back_buffer.IsValid())
        {
            const Daedalus::RHI::Device::TextureInfo info = device->GetTextureInfo(back_buffer);
            back_buffer_ok = info.is_valid;
            bb_width = info.width;
            bb_height = info.height;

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

    live_textures_after_resize = static_cast<uint32_t>(device->GetMemoryStats().live_texture_count);

    std::fprintf(stderr,
                 "[swapchain-probe] after resize: back buffer %ux%u, live_textures=%u, "
                 "resized=%s\n",
                 bb_width,
                 bb_height,
                 live_textures_after_resize,
                 resized ? "yes" : "no");
    std::fflush(stderr);

    const bool frame_after_resize_ok = back_buffer_ok && bb_width > 0 && bb_height > 0;

    // ── 【P1c-1b：resize 之后"实际尺寸"与后备缓冲一致】────────────
    //
    // 两条数字来自两个独立查询：`GetSwapChainInfo`（链记账）与
    // `GetTextureInfo(back_buffer)`（池条目）。它们必须相等 ——
    // 否则就是"链认为的尺寸"与"真实后备缓冲"分叉，而这正是 D22 那种
    // 只会表现为"回读缓冲 size=0"的远离根因的症状。
    {
        const Daedalus::RHI::SwapChainInfo after = device->GetSwapChainInfo(swap_chain);
        if (!Step(after.is_valid && after.width == bb_width && after.height == bb_height,
                  "GetSwapChainInfo matches the back buffer AFTER resize (actual, not requested)"))
        {
            device->DestroySwapChain(swap_chain);
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }
    }
    if (!Step(frame_after_resize_ok,
              "a frame renders after resize (the swap chain is still usable)"))
    {
        device->DestroySwapChain(swap_chain);
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // 【② 泄漏判据：口径与 render_pass_probe 一致】
    // 后备缓冲住在纹理池里，所以一个活着的交换链恰好占 3 个纹理槽位。
    // resize 若没有真的释放旧的后备缓冲，这里就是 6。
    //
    // 【只在真的 resize 过时断言】没 resize 的话这一条等于在断言
    // "交换链刚建好时有 3 张"——那件事本来就不会错，算不上判据。
    if (resized)
    {
        // 【可证伪性：已经证明，而且用的注入和第一次不一样】
        //
        // 第一次试的注入是"resize 时不释放旧的后备缓冲条目"。它**证伪不了**这一条：
        // 不释放意味着 DXGI 仍看得到引用，于是 `ResizeBuffers` **自己就失败了** ——
        // 探针在渲染循环里报 `GetCurrentBackBuffer invalid at frame 0`，
        // 根本走不到下面。那次实验证明的是"不释放会连 resize 一起弄坏"，
        // 而不是"这一条断言会失败"。
        //
        // 要单独证伪它，需要**只违反这一条**的注入：
        //     D3D12TextureEntry* e = m_textures.Get(back_buffer);
        //     if (e != nullptr) { e->resource.Reset(); }   // 丢引用，但保留槽位
        // 也就是"引用放了（于是 ResizeBuffers 成功）、槽位没放（于是泄漏）"。
        // 实测结果正是想要的：
        //     rendered all frames without a hard failure   ok      <- 上游没坏
        //     after resize: back buffer 800x450, live_textures=6   <- 泄漏了
        //     a frame renders after resize                 ok      <- resize 成功
        //     resize released the old back buffers        FAILED  <- 这一条被证伪
        //
        // 留这段话是因为它给出了一类断言的**正确验证方式**：
        // 当一条断言位于另一条的下游时，破坏性的注入只会证明上游会失败。
        // 要证明下游那条，注入必须只碰它。
        if (!Step(live_textures_after_resize == 3,
                  "resize released the old back buffers (live_textures stays 3, not 6)"))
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
                     "[swapchain-probe] leak check SKIPPED (no resize happened in this run)\n");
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
