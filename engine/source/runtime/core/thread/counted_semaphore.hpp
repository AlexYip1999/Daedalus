#pragma once
//
// core/thread/counted_semaphore.hpp —— 一个能等的计数器
//
// 【它为什么必须存在：两块缓冲的背压】
//
// 双缓冲的意义是"生产者写 A 时消费者读 B"，**但前提是 A 与 B 不是同一块**。
// 只有两块时，生产者写满两帧之后就必须停下来等消费者 —— 否则它会
// 覆盖消费者正在读的那一块。
//
// 那个"停下来等"就是本类型。`FramePacketQueue` 用它给每个槽位记一份信用：
//   * 生产者写之前 `Acquire()` —— 拿不到信用就说明两个槽位都在用
//   * 消费者读完 `Release()` —— 把槽位还给生产者
//
// 【为什么不用 busy-wait】
// 渲染线程会真的阻塞在这里（`--scene` 是 600 帧，白等 600 次会烧掉一个核）。
// 条件变量让它在拿到信用之前完全不被调度。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么它住在 core/thread/ 而不是 renderer/】
//
// 和 `Thread` / `ThreadId` 同一条理由：它**与图形 API 无关**，
// 是纯粹的线程原语。放在渲染层会让"线程原语"这个概念被拆到两个目录里，
// 而下一个需要它的地方（worker 池、资产流送）都在别的层。
// ─────────────────────────────────────────────────────────────────────
//
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <mutex>

namespace Daedalus
{

// ── 【信用事件的追踪开关：编译期常量，**不是**环境变量】──────────────
//
// 【为什么必须是编译期的 —— 实测，不是讲究】
// 第一版用 `std::getenv("Daedalus_TRACE_CREDITS")` 门控，而**开了它
// 行为就变了**：D24 ② 的探针从"0/4 稳定挂"变成"4/4 通过"。
// 原因是 `getenv` 会碰环境块（有锁），而那几次 `fprintf` 又拖慢了线程 ——
// **门控本身成了被测时序的一部分。**
//
// 编译期常量没有这个问题：两种构建各自行为确定。
// 要拿追踪证据就临时改成 `true`、重编、跑一次、再改回 `false`。
//
// 【为什么这个开关值得留在生产头文件里】它是 D24 ② 唯一一个抓住
// "谁还给谁多少信用"的观测手段 —— 而那个缺陷的表现是"生产者等信用、
// 消费者等包"，光读代码看不出来。
//
// 【代价】`false` 时它被完全优化掉（`if (false)`），零运行时成本。
constexpr bool kTraceCredits = false;

class CountedSemaphore
{
public:
    // 【为什么必须显式初始化】信用数是它唯一的配置，而 0 信用是一个
    // **合法且有用**的状态（"一个槽位都不许用"）。默认构造出一个
    // 0 信用的信号量，然后第一个 `Acquire()` 永久阻塞 —— 那种缺陷
    // 表现为死锁，而根因在构造处，隔得很远。
    explicit CountedSemaphore(uint32_t initial_credits)
        : m_credits(initial_credits)
    {}

    CountedSemaphore(const CountedSemaphore&) = delete;
    CountedSemaphore& operator=(const CountedSemaphore&) = delete;

    // 取一份信用。没有就阻塞，直到有别的线程 `Release()`。
    void Acquire()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (kTraceCredits)
        {
            std::fprintf(stderr,
                         "[credits] ACQUIRE enter: this=%p credits=%u (will block if 0)\n",
                         static_cast<const void*>(this),
                         m_credits);
            std::fflush(stderr);
        }
        m_condition.wait(lock,
                         [this]
                         {
                             return m_credits > 0;
                         });
        --m_credits;
        if (kTraceCredits)
        {
            std::fprintf(stderr,
                         "[credits] ACQUIRE ok:    this=%p credits_now=%u\n",
                         static_cast<const void*>(this),
                         m_credits);
            std::fflush(stderr);
        }
    }

    // 还一份信用，并唤醒一个等待者。
    void Release()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_credits;
            if (kTraceCredits)
            {
                std::fprintf(stderr,
                             "[credits] RELEASE:       this=%p credits_now=%u\n",
                             static_cast<const void*>(this),
                             m_credits);
                std::fflush(stderr);
            }
        }
        // 【在解锁之后通知】被唤醒的线程醒来第一件事就是抢这把锁；
        // 持着锁通知会让它立刻再阻塞一次（"hurry up and wait"）。
        m_condition.notify_one();
    }

    // 当前可用信用数。**只用于诊断** —— 拿它做控制流是竞态的
    // （读到的值与紧接着的 `Acquire()` 之间，别的线程可能已经改过它）。
    uint32_t Available() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_credits;
    }

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_condition;
    uint32_t m_credits{0};
};

}  // namespace Daedalus
