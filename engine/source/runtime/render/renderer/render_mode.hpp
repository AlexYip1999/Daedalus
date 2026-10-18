#pragma once
//
// renderer/render_mode.hpp —— 一帧渲染的**执行策略**
//
// 【它是什么，不是什么】
//
// 它**不**描述"这一帧画什么"（那是 FramePacket / 场景的事），
// 也**不**描述"用哪个后端"（那是 BackendApi 的事）。
// 它只回答一个问题：**这一帧的渲染代码，在哪条线程上跑。**
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么是运行期开关，不是编译期宏】
//
// UE 把它做成了运行期开关（见 docs/render-thread-design.md §2.7）：
// `r.RHIThread.Enable` 取 0/1/2、`r.rhicmdbypass` 取 0/1，
// 还有 `ERenderCommandPipeMode { None, RenderThread, All }`。
//
// 对我们来说，运行期切换是**唯一能二分定位线程 bug 的手段**：
// 画面坏了，第一个该问的问题是"单线程模式下也坏吗"。
// 而**两种模式共用同一套渲染代码**（`RenderOnce`），所以这个二分
// 真的能切开"渲染逻辑的 bug"与"线程调度的 bug"。
//
// 如果两条路径的代码不同，这个二分就失效了 —— 变量不止一个，
// 切了也看不出是谁的问题。**这正是"模式"必须先于"线程"引入的原因。**
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么编译期宏做不到这件事】
//
// 一个 `#ifdef` 只能回答"这个构建里有没有渲染线程"。
// 而我们要问的是"**这一次运行**里有没有"，因为：
//   * 探针要在两种模式下各跑一遍，然后比较像素是否逐字节相同
//   * 出问题时要在同一个二进制里来回切，而不是重新构建
// 前者是判据，后者是排查手段 —— 两者都要求它在运行期可变。
// ─────────────────────────────────────────────────────────────────────
//
#include <cstdint>

namespace Daedalus::Renderer
{

enum class RenderMode : uint8_t
{
    // 调用线程直接跑 `RenderOnce` —— **没有线程、没有队列**。
    //
    // 这是当前唯一可用的模式，也是默认值（默认值必须是"现在就该通过的东西"）。
    Immediate = 0,

    // 把帧数据投递给渲染线程，由它跑同一个 `RenderOnce`。
    //
    // `T2` 引入这个枚举值时它**还没有实现** —— 队列在 `T3`、线程在 `T5`。
    // 那时它必须**明确报错**，而不是悄悄按 Immediate 跑：
    // 后者会让"两种模式像素相同"这个判据**恒真**，
    // 也就是本项目反复吃亏的"不会失败的检查"。
    Threaded,
};

inline const char* ToString(RenderMode mode)
{
    switch (mode)
    {
        case RenderMode::Immediate: return "immediate";
        case RenderMode::Threaded: return "threaded";
    }
    return "unknown";
}

}  // namespace Daedalus::Renderer
