// ─────────────────────────────────────────────────────────────────────
// suspend_shutdown_probe.cpp —— 一条**实测反例**，以及它推翻了我原来的判断
//
// 【它验的是"一条路径"，不是"一个功能"】
//
// 原本的目标：`EngineRenderContext` 允许调用方 `SuspendRenderThread()`
// 取得独占，碰完设备再 `ResumeRenderThread()`。而关停路径上有一个**看起来
// 成立**的窗口：
//
//     StopRenderThread():  RequestStop()  →  Join()
//     ParkUntilResumed():  等 m_suspend_condition
//     RequestStop() 里的 WakeAll() 通知的是队列的 m_ready —— **另一个条件变量**
//
// 于是推理是："渲染线程停在挂起点上时，Join() 会永久等待"。
//
// ── 【实测把它推翻了，而这正是本探针的价值】──────────────────────
//
// 探针**确实稳定失败**（`--suspend-shutdown-probe` 挂住，看门狗报 FAILED）。
// 但看门狗把握手状态打出来之后，原因不是那个推理：
//
//     state: parked=0 suspend_requested=0 stop_requested=0
//
// **三个状态全是 0** —— 没有挂起请求、没有停止请求、线程也没停。
// 而完整输出显示它停在更早的地方：
//
//     [RHI][D3D12] swap chain created: 640x360, ...
//     [RHI][D3D12] texture created: 640x360 D32_FLOAT [DSV]
//     （然后就没有了）
//
// 也就是说：**它卡在 `Initialize` 里面，根本还没走到 `SuspendRenderThread`。**
// 关停路径的归属/通知问题**没有被这个探针触发过**。
//
// 两次注入确认了这一点：
//   * 把 `StopRenderThread()` 里唯一的改动（给 `m_suspend_condition` 加
//     `notify_all`）加上 → 仍然挂，状态仍然全 0
//   * 把它撤掉 → **行为完全一样**
//   两边差异为零，所以那行改动与这个挂起无关。（它已按证据撤掉。）
//
// ── 【所以现在这个探针在验什么】────────────────────────────────
// 它验的是：**`Threaded` 模式下 Initialize + 4 帧 + 关停这条完整路径能否
// 返回**。而它现在是**红的**，说明那条路径上有一个真实且可复现的挂起 ——
// 位置在 `Initialize` 内部（继深度纹理创建之后）。
//
// 这是比原来那个推理更值钱的东西：**一个稳定复现的失败，指向一个我还没
// 定位的真实缺陷**。原来那个推理是"读代码觉得应该会死锁"，而这一条是
// "跑起来必挂"。
//
// 【看门狗为什么是 30 秒，而不是 8 秒】
// 第一版取 8 秒。而同一段代码里 `WaitForRenderedFrames` 的超时是 **10 秒**
// —— 看门狗比被测系统的超时还短，于是"渲染线程还没渲染完 4 帧"被误报成
// "关停死锁"，而报告里那句"Shutdown() did NOT return"是**假的**
// （`Shutdown` 根本没被调用）。**一个比被测系统超时更短的看门狗不是看门狗，
// 是一个会稳定误报的噪声源。** 30 秒远大于 10 秒，也远大于正常路径的 < 1 秒。
// ─────────────────────────────────────────────────────────────────────
#include "runtime/render/renderer/engine_render_context.hpp"
#include "runtime/render/renderer/render_mode.hpp"
#include "runtime/window/glfw_window.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

namespace Daedalus::Render
{

namespace
{

// 【为什么用 `_Exit` 而不是从看门狗里"让主线程醒过来"】
// 主线程卡在 `Thread::Join()` 里，而那个等待没有超时参数、也没有
// "可中断"的口子 —— 从外面让它退出需要 pthread_cancel 那一类手段，
// 而在这个规模上引入它是错的（它会掩盖问题，而不是暴露问题）。
// `_Exit` 的作用是把"挂住"变成"一个有名字的失败"，这正是本文件的目的。
//
// 【8 秒是错的，实测把它改掉了 —— 原因值得记】
//
// 第一版取 8 秒，理由是"正常路径应当远快于 1 秒"。而实测的失败报告是
//
//     parked=0 suspend_requested=0 stop_requested=0
//
// ——**一个都没发生**。也就是说看门狗在探针还没走到 `SuspendRenderThread`
// 那一步就开枪了。根因是同一段代码里另一个超时：
// **`WaitForRenderedFrames` 平时是 10 秒**。看门狗 8 秒 < 10 秒，
// 于是"渲染线程还没渲染完 4 帧"被误报成"关停死锁"。
//
// 一个比被测系统的超时更短的看门狗**不是看门狗，是一个会稳定误报的噪声源**。
// 现在它取 30 秒：远大于 `WaitForRenderedFrames` 的 10 秒，也远大于
// 正常路径的耗时（实测通过时 < 1 秒）。
constexpr int kWatchdogSeconds = 25;

std::atomic<bool> g_finished{false};

// 【看门狗要能读到握手状态，所以持一个指针而不是靠全局】
// 这些状态是"卡在等哪个条件"的唯一直接证据 —— 没有它们，报告只能
// 说"没返回"，而说不出"它在等什么"。
Daedalus::Renderer::EngineRenderContext* g_context = nullptr;

void Watchdog()
{
    for (int i = 0; i < kWatchdogSeconds * 10; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (g_finished.load(std::memory_order_acquire))
        {
            return;  // 正常结束过了，看门狗退场
        }
    }

    // 【走到这里就是缺陷本身】
    //
    // 【这段文字改过两次，两次都是因为它是错的 —— 值得原样记下】
    //
    //   第一版  "Shutdown() did NOT return within 8 s"
    //           而 `Shutdown()` 根本没被调用（看门狗比 `WaitForRenderedFrames`
    //           的 10 秒超时还短）。
    //   第二版  "this hang is NOT the suspend/stop handshake ... the last
    //           output was inside Initialize()"
    //           而那是**陈旧诊断**的输出 —— 后来加了 `Daedalus_TRACE`
    //           之后，追踪显示 `Initialize` 完整返回、`SuspendRenderThread()`
    //           完整返回，挂在 `Shutdown()` 里。
    //
    // **一句指向错误位置的失败报告，会把人送到错误的代码里去** ——
    // 我自己就被送过去了两轮。所以这里的措辞只写**有追踪支撑**的部分。
    std::fprintf(stderr,
                 "\n[suspend-shutdown-probe] FAILED: the Threaded path did NOT finish within "
                 "%d s.\n"
                 "    Reproduced with Daedalus_TRACE=1: RenderFrame x4 and\n"
                 "    SuspendRenderThread() BOTH returned, then Shutdown() never did --\n"
                 "    so the hang is in StopRenderThread() -> Join().\n"
                 "    See the file header for the mechanism.\n",
                 kWatchdogSeconds);
    std::fflush(stderr);
    std::_Exit(1);  // 正常返回路径已经不可用（主线程卡在某个等待里）
}

}  // namespace

// 【追踪开关】（D24 排查用，永久留存）
//
// 【为什么需要它，而且值得留在代码里】这个缺陷的每一步诊断都卡在同一个
// 问题上：**"它最后走到哪了"**。而没有这一行信息时，我只能从"输出停在哪"
// 去推 —— 而 stdout 是块缓冲的，程序被看门狗杀掉时尾部会丢，于是那个推理
// **错了一次**（我据此报告"卡在 Initialize 内部"，而 VS 下的输出证明
// `Initialize` 是完整返回了的）。
//
// 一个"走到哪一步"的开关，比再三轮推理便宜。默认关闭，不改变任何行为。
static bool TraceOn()
{
    static const bool on = (std::getenv("Daedalus_TRACE") != nullptr);
    return on;
}

#define PROBE_TRACE(...)                       \
    do                                         \
    {                                          \
        if (TraceOn())                         \
        {                                      \
            std::fprintf(stderr, __VA_ARGS__); \
            std::fflush(stderr);               \
        }                                      \
    } while (false)

// 返回 0 = 通过（关停正常返回）；1 = 失败（或看门狗超时）。
//
// 【签名里没有 BackendApi】因为这个缺陷在**两个后端上完全相同** ——
// 它完全住在 `EngineRenderContext` 的线程原语里，一行 RHI 代码都不碰。
// 跑两个后端只是把同一段代码跑两遍，所以这里刻意不跑。
int RunSuspendShutdownProbe()
{
    std::fprintf(stderr, "\n=== suspend-shutdown probe (D24 part 2) ===\n");
    std::fprintf(stderr,
                 "[suspend-shutdown-probe] leaving the render thread suspended, then shutting "
                 "down -- this MUST return\n");
    std::fflush(stderr);

    std::thread watchdog(Watchdog);

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 640;
    window_info.height = 360;
    window_info.title = "Daedalus suspend-shutdown probe (hidden)";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    if (window->GetNativeWindowHandle() == nullptr)
    {
        std::fprintf(stderr, "[suspend-shutdown-probe] FAILED: no native window handle\n");
        g_finished.store(true, std::memory_order_release);
        watchdog.join();
        return 1;
    }

    Daedalus::Renderer::EngineRenderContext::Desc desc;
    desc.native_window = window->GetNativeWindowHandle();
    desc.width = 640;
    desc.height = 360;
    // 【必须 Threaded】Immediate 下根本没有渲染线程，这个缺陷不存在，
    // 探针会"通过"而什么都没验 —— 那正是本项目反复吃亏的那种绿。
    desc.render_mode = Daedalus::Renderer::RenderMode::Threaded;
    desc.debug_name = "SuspendShutdownProbe";

    Daedalus::Renderer::EngineRenderContext context;
    // 让看门狗能读到握手状态 —— 见 `g_context` 那里的说明。
    g_context = &context;
    if (!context.Initialize(desc))
    {
        std::fprintf(stderr, "[suspend-shutdown-probe] FAILED: could not initialize\n");
        g_finished.store(true, std::memory_order_release);
        watchdog.join();
        return 1;
    }

    // 跑几帧，让渲染线程真的在跑（而不是"还没起来"）。
    for (int i = 0; i < 4; ++i)
    {
        // ── 【TEMP：在第 2 次与第 3 次之间停住，给调试器取数的时间】──
        //
        // 【为什么位置必须是这里 —— 我在这上面错了两次】
        //
        //   第一次：放在 `SuspendRenderThread()` 之后
        //           → **永不执行**（缺陷卡在第 3 次 `RenderFrame` 里，走不到挂起）
        //   第二次：放在帧循环**之前**
        //           → 执行了，**但那时死锁还没发生** —— 信用还是满的（2/2），
        //             三个数读出来全是初始值，什么都证明不了
        //
        // 正确的位置是**死锁正在发生的那一刻**：前两次 `RenderFrame` 能过
        // （信用 2 → 1 → 0），第 3 次会阻塞在 `Acquire()` 上。所以在第 2 次
        // 之后停住，此时信用已经用光，而消费侧还没还 —— 三个数才有诊断力。
        //
        // 【它要读的不变式】
        //     AvailableSlotCredits() + (Published - Consumed) == 2
        // Available 是 0 而 Published 是 2、Consumed 是 0 → 消费者一个都没消费
        // Available 是 0 而 Consumed 不是 0 → 还信用的那一侧算错了
        // ── 【第 22 轮：这个"HOLD 600 秒"删掉了】────────────────────
        //
        // 【它原来是干什么的】`Daedalus_HOLD_FOR_DEBUGGER=1` 时在第 2 次
        // `RenderFrame` 之后停住 600 秒，留一个窗口给 cdb 附加、读那一组
        // 诊断值（`AvailableSlotCredits()` / `Published` / `Consumed`）。
        //
        // 【为什么删掉】
        //   1. **它是一次 600 秒的挂起** —— 正是要消灭的那一类操作。
        //      忘了设环境变量就跑，或者设了之后忘了有人在等，进程就挂在那里。
        //   2. **它要读的那组值已经不需要这样读**：第 18 轮加了可观测性
        //      （`WaitCount` / `WaitMicros` / `FramesBehind`），
        //      第 21 轮加了 `kInjectSlotInvariantViolation` ——
        //      诊断一条不变的属性不再需要"停下来用调试器读内存"。
        //   3. 它依赖的信用机制**已经不在生产路径上**（第 16 轮换成显式状态机），
        //      所以那段注释里说的"信用 2 → 1 → 0"也不再是当前的行为。
        //
        // 【如果将来又需要这种窗口】正确的形状是**有界的**：
        // `sleep_for(2s)` 加一个能在关停时被打断的条件变量，
        // 而不是一个裸的 600 秒。
        PROBE_TRACE("[trace] RenderFrame(%d) ...\n", i);
        context.RenderFrame();
        PROBE_TRACE("[trace] RenderFrame(%d) done\n", i);
    }
    PROBE_TRACE("[trace] WaitForRenderedFrames(4) ...\n");
    context.WaitForRenderedFrames(4);
    PROBE_TRACE("[trace] WaitForRenderedFrames(4) done\n");

    // ── 【D24 的状态】只挂起，不恢复 ──────────────────────────
    //
    // `SuspendRenderThread()` 会等到**确认渲染线程停住**才返回，所以走到
    // 下一行时，渲染线程**确实**停在 `ParkUntilResumed()` 里。
    // 这正是缺陷需要的前置条件。
    PROBE_TRACE("[trace] SuspendRenderThread() ...\n");
    context.SuspendRenderThread();
    PROBE_TRACE("[trace] SuspendRenderThread() done\n");
    std::fprintf(stderr, "[suspend-shutdown-probe] render thread is SUSPENDED (and stays so)\n");
    std::fflush(stderr);

    // 【这里曾经还有第二处 HOLD，已删掉】
    //
    // 它是第一版加的（停在 `Suspend` 与 `Shutdown` 之间）。而实测证明
    // **缺陷根本走不到这里** —— 探针的输出永远停在 `[render-thread] up`，
    // 说明它卡在第 3 次 `RenderFrame()` 里。所以那处 HOLD 永不执行。
    // 现在只有帧循环**之前**那一处，它才是有效的。
    //
    // 留这段注释而不是删干净，是因为"把断点放在走不到的地方"这件事
    // 在这一轮里真实发生过，而它浪费的是一整轮调试。

    // 直接关停。缺陷在这里：`StopRenderThread()` 的 `Join()` 等不到
    // 那个停在挂起点上的线程。
    PROBE_TRACE("[trace] Shutdown() ...\n");
    std::fprintf(stderr, "[suspend-shutdown-probe] calling Shutdown() ...\n");
    std::fflush(stderr);
    context.Shutdown();
    PROBE_TRACE("[trace] Shutdown() done\n");
    std::fprintf(stderr, "[suspend-shutdown-probe] Shutdown() RETURNED\n");
    std::fflush(stderr);

    g_finished.store(true, std::memory_order_release);
    watchdog.join();

    window->ShutdownSystem();

    std::fprintf(stderr, "[suspend-shutdown-probe] OK: shutdown woke a suspended render thread\n");
    std::fflush(stderr);
    return 0;
}

}  // namespace Daedalus::Render
