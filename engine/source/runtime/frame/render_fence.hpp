#pragma once
//
// frame/render_fence.hpp —— 跨线程帧同步的**值类型**（B5 / P1d）
//
// 【它解决什么】
// 在 P1d 之前，`EngineRenderContext` 的等待是一个 void 方法：
//
//     void WaitForRenderedFrames(uint64_t frame_index, uint32_t timeout_ms);
//
// 超时只打印一行，调用方继续往下走 —— 然后在"这一帧还没画完"的状态下
// 做回读/截图/销毁。症状是读到另一张正确的图（实测差 280 像素），
// 看起来像渲染 bug。蓝图 B5 的要求是：**所有等待都返回结果，调用方
// 必须处理**。本文件提供那个结果类型，以及与之配套的可查询 fence。
//
// 【与 UE 的关系（仓库文档事实）】
// `FRenderCommandFence` 把 `BeginFence()`（只插标记）与 `Wait()` /
// `IsFenceComplete()` 分开，于是"落后多少"是一个**可在任何地方查询**的
// 量。本文件用同样的分离：
//   * `RenderFence` 是一个可拷贝的值（目标帧号 + 提交时刻的提交计数）；
//   * `IsComplete(progress)` / `FramesBehind(progress)` 是纯函数，
//     不需要条件变量，也不需要队列类型；
//   * 真正的阻塞等待在 `EngineRenderContext` 里（它持有 CV），
//     返回 `WaitResult`。
//
// 【两档深度没有实现，且这是有意的】
// UE 的目标形状写了 RenderDone 强制 / GpuDone 可选两档。当前引擎只有
// "渲染线程画完"（RenderDone）；GPU 完成由 RHI 的 `EndFrame` fence 表达，
// 上层暂时没有跨帧 GPU fence 查询。等 P1d 之后的 GPU 侧 fence 查询接口
// 落地时再引入第二档 —— **不预留一个现在没人能用的参数**（B4）。
// ─────────────────────────────────────────────────────────────────────

#include <cstdint>

namespace Daedalus::Frame
{

// 帧进度的只读快照。三个数分别回答三个不同的问题：
//   submitted —— 生产者交出了多少帧（队列发布计数）
//   completed —— 渲染线程画完了多少帧（"画完"不等于"取走"）
//   consumed  —— 消费者取走了多少帧（队列消费计数）
//
// 【为什么要三个数而不是一个】`submitted - consumed` 是队列深度；
// `submitted - completed` 才是调用方关心的"我离渲染线程有多远"。
// 把它们混成一个数正是 P1d 之前 `WaitForRenderedFrames` 两个判据
// 互相打架的原因（见 frame_queue.hpp 里 WaitForAllConsumed 的说明）。
struct FrameProgress
{
    uint64_t submitted{0};
    uint64_t completed{0};
    uint64_t consumed{0};
};

enum class WaitStatus : uint8_t
{
    Ok = 0,
    Timeout,  // 等到超时；调用方必须处理，不能继续读未完成的帧
    Stopped,  // 队列/线程被要求停止
    Fatal,    // 队列不变式违约等致命状态
};

const char* ToString(WaitStatus status);

// 头文件内联定义：它被渲染层与内容层的诊断共同使用，做成 inline 可以
// 避免 frame/ 再引入一个 .cpp（那会让"frame 只依赖 core"的边界变厚）。
inline const char* ToString(WaitStatus status)
{
    switch (status)
    {
        case WaitStatus::Ok: return "Ok";
        case WaitStatus::Timeout: return "Timeout";
        case WaitStatus::Stopped: return "Stopped";
        case WaitStatus::Fatal: return "Fatal";
    }
    return "Unknown";
}

// 一次等待的结果。
//
// 【为什么把 frame_number 也放进来】失败时调用方要用它写诊断（"我在等
// 第 N 帧"），而把 N 从参数里再抄一遍容易抄错；等待函数原样填回来。
struct WaitResult
{
    WaitStatus status{WaitStatus::Ok};
    uint64_t frame_number{0};
    uint32_t waited_ms{0};

    bool ok() const
    {
        return status == WaitStatus::Ok;
    }
};

// 一次"等第 N 帧画完"的标记。由 `BeginFence()` 生成，之后可以：
//   * 重复 `IsComplete(progress)` 查询（不阻塞、可在任意线程读）；
//   * 交给 `WaitForFence(fence, timeout)` 阻塞等待（返回 WaitResult）。
//
// 【frame_number 是 1 基的"已完成帧数"】`BeginFence()` 在提交 N 帧之后
// 返回 frame_number = N；`IsComplete(progress)` 等价于
// `progress.completed >= N`。这与旧的 `WaitForRenderedFrames(N)` 语义
// 一致（那是唯一无歧义的判据：队列排空在生产者还在跑时永远不成立）。
class RenderFence
{
public:
    RenderFence() = default;
    RenderFence(uint64_t frame_number, uint64_t submitted_count)
        : m_frame_number(frame_number), m_submitted(submitted_count)
    {
    }

    bool IsValid() const
    {
        return m_frame_number > 0;
    }
    uint64_t FrameNumber() const
    {
        return m_frame_number;
    }

    // 提交时刻的提交计数 —— 用于 FramesBehind（"我交出它之后又交了多少"）。
    uint64_t SubmittedCount() const
    {
        return m_submitted;
    }

    bool IsComplete(const FrameProgress& now) const
    {
        return now.completed >= m_frame_number;
    }

    // 相对这个 fence 的落后量：completed 追上来了多少。已经追平返回 0。
    uint32_t FramesBehind(const FrameProgress& now) const
    {
        if (m_submitted <= now.completed)
        {
            return 0;
        }
        const uint64_t behind = m_submitted - now.completed;
        return behind > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(behind);
    }

private:
    uint64_t m_frame_number{0};
    uint64_t m_submitted{0};
};

}  // namespace Daedalus::Frame
