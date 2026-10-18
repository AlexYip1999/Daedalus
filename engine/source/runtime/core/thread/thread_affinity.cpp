#include "runtime/core/thread/thread_affinity.hpp"

#include <atomic>
#include <cstdio>

namespace Daedalus
{

#if defined(_DEBUG)
namespace
{
// 【为什么是 atomic 而不是普通整数】
// 被拒绝的那次调用**正是发生在别的线程上的**，所以这个计数必然被
// 跨线程写。用普通整数会让"探针在主线程读、入侵者在子线程写"
// 变成一次数据竞争 —— 那就成了一个为了检测线程错误而引入的线程错误。
std::atomic<uint32_t> s_refusals{0};
}  // namespace

uint32_t GetThreadAffinityRefusalCount()
{
    return s_refusals.load(std::memory_order_relaxed);
}

void ResetThreadAffinityRefusalCount()
{
    s_refusals.store(0, std::memory_order_relaxed);
}
#endif

bool CheckThreadAffinity(ThreadAffinity affinity,
                         ThreadId owner,
                         bool render_stopped,
                         const char* what,
                         const char* file,
                         int line)
{
    // ── Any：放行，但仍然走到这里 ────────────────────────────────
    //
    // 【为什么不做成"调用方直接别调"】
    // 因为那样 "Any" 就只是一句注释。让每个入口都真的调一次，
    // 分类才是**可数的**：`grep` 数出的检查点数 == 入口数，
    // 少一个就是对不上 —— 这正是两个后端 RequireRecording 覆盖度
    // 那条检查用的手法（见 engine/cmake/README.md）。
    if (affinity == ThreadAffinity::Any)
    {
        return true;
    }

    // ── RenderOwnerOrStopped：所有者线程，**或者渲染已经停下之后** ──
    //
    // 【为什么这一项不能省成"要么 RenderOwner 要么 Any"】
    // 见 `thread_affinity.hpp` 里那一项的说明：关停路径上归属线程
    // **已经退出**，而销毁设备资源必须在它退出之后（否则 Vulkan 侧是 UAF）。
    // 所以这些入口的正确判据是两选一，而不是"任意线程"。
    //
    // 【`render_stopped` 由后端传进来，不在这里查】因为"渲染停了没"
    // 是设备的状态，而本函数只有 `affinity` 与 `owner` 两个输入。
    // 让后端多传一个 bool，比在这里猜一个更诚实。
    if (affinity == ThreadAffinity::RenderOwnerOrStopped && render_stopped)
    {
        return true;
    }

    const ThreadId actual = ThisThreadId();

    // 【owner == kInvalidThreadId 时的行为：放行】
    //
    // 它表示"这个上下文还没有所有者"，而唯一会走到这里的时机是
    // `Device::Create` **执行到一半** —— 此时构造函数还没把 owner 记下来。
    //
    // 这里刻意**不**把它当成错误：把"尚未初始化"报成"你不该在这里"
    // 会让第一次真实调用淹没在噪音里。这与 thread_id.hpp 里
    // "0 保留给从未设置"是同一条设计，只是选择了相反的处理方式 ——
    // 那边靠它区分"未配置"与"已配置"，这边靠它跳过检查期的调用。
    if (owner == kInvalidThreadId || actual == owner)
    {
        return true;
    }

    // 报告要同时给出**现象**（谁在调、允许谁）与**位置**（调用点在哪）。
    // 只有现象没有位置，读的人得自己去二分；只有位置没有现象，
    // 读的人不知道是"哪条线程错了"。
#if defined(_DEBUG)
    s_refusals.fetch_add(1, std::memory_order_relaxed);
#endif
    std::fprintf(stderr,
                 "[thread] MISUSE: %s ran on thread %u, but this device is owned by thread %u\n"
                 "         at %s(%d)\n",
                 what,
                 actual,
                 owner,
                 file,
                 line);
    return false;
}

}  // namespace Daedalus
