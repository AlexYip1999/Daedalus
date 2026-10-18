#pragma once
//
// frame/engine_runtime_context.hpp —— 宿主与内容之间的**唯一接缝**（P5 / D16 甲）
//
// 【它为什么在 Frame 层，而不是以前的 context/（=Host 层）】
// 因为依赖方向：内容（scene）实现这个接口，宿主（engine）调用它。
// 如果接口住在 Host 层，内容就必须 include Host —— 那正是 D16 记录的
// "窗口职责倒置"的一部分。放到 Frame 层后：内容 → frame（允许）,
// 宿主 → frame（允许），没有内容 → 宿主这条边。
//
// 【接口里没有 WindowSystem，也没有任何 OS 类型】
// 内容在 StartSystems 里只收到：native window handle（`void*`）+ 实际尺寸。
// 窗口对象归宿主所有；内容需要窗口句柄是为了创建交换链，仅此而已。
//
// 【resize：单一意图通道】
// 宿主每帧比较窗口实际尺寸，**变化时只调用一次** OnResizeIntent。
// 内容不得自己问窗口 —— 那会造出第二条通道，而两条通道的典型症状是
// "有一次 resize 丢了/应用了两次"。
//
// 【输入：每帧一份快照】
// 宿主每帧调用一次 OnInputFrame（不可变快照）。内容可以读它，但不拥有它；
// 快照的生命周期至少到本帧 Update/Render 返回。
// ─────────────────────────────────────────────────────────────────────

#include "runtime/frame/input_snapshot.hpp"

#include <cstdint>

namespace Daedalus
{

class EngineRuntimeContext
{
public:
    virtual ~EngineRuntimeContext() = default;

    // 宿主初始化窗口之后调用一次。
    // 【参数是 native handle + 实际尺寸，不是 WindowSystem 对象】
    virtual void StartSystems(void* /*native_window*/,
                              uint16_t /*width*/,
                              uint16_t /*height*/)
    {
    }

    // 每帧一次，在 Render 之前。delta_time 由宿主按真实时间算好。
    virtual void Update(float /*delta_time*/) {}

    // 每帧一次，在 Update 之后、Present 之前。
    virtual void Render() {}

    virtual void ShutdownSystems() = 0;

    // 【单一 resize 意图通道】宿主检测到尺寸变化时调用（0x0 不调用）。
    virtual void OnResizeIntent(uint32_t /*width*/, uint32_t /*height*/) {}

    // 每帧一次输入快照。默认空实现：纯逻辑游戏可以不关心输入。
    virtual void OnInputFrame(const Frame::InputSnapshot& /*snapshot*/) {}
};

}  // namespace Daedalus
