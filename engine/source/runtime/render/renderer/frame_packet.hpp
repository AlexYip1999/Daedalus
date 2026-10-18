#pragma once
//
// render/renderer/frame_packet.hpp —— 一帧的**全部内容**（载荷），纯数据
//
// 【它为什么不在 frame/ 里】
// 这个结构体的每个字段都是渲染器概念：`RenderObject`、`SceneFrame`、
// RHI 句柄、pass 参数。第 21 轮它和通用队列一起放在 `runtime/frame/`，
// 结果是"通用帧层"反向包含渲染器的头（S12）。P1a 把它移到这里：
//
//   frame/frame_queue.hpp             <- 通用有界队列（模板，不知道载荷）
//   render/renderer/frame_packet.hpp  <- 本文件：载荷 + 队列别名
//
// 【设计约束（见 docs/render-thread-design.md §3.2）】
//
//   UE：`TUniqueFunction<void(FRHICommandList&)>`，任意闭包。因为要在
//       任意时刻 enqueue 任意工作（资产流送、资源销毁、控制台命令），
//       载荷是任意代码 + 任意捕获。
//   我们：**每帧一次**，内容固定，载荷是纯 POD 数据。
//
// 固定 POD 换来的是一整个类别的 bug 不可能发生：没有捕获、没有悬垂指针、
// 没有"捕获了栈上的东西"。UE 为了那份自由度，必须在换关卡/销毁对象时
// `FlushRenderingCommands()` 强制同步。
//
// ─────────────────────────────────────────────────────────────────────
// 【T3 落地时发现的一条约束：包里的句柄必须是**每 slot 一份的数组**】
//
// 设计文档给的形状是：
//
//     RenderObject   objects[kMaxObjects];
//     FrameConstants object_constants[kMaxObjects];
//
// 落地时顶到一件事：**每物体的绑定组与常量缓冲是按 frame slot 分的**
// （`frames_in_flight` 份轮转，见 SceneContext 里 `bind_groups[slot]` 的
// 由来）。而 frame slot 只有在 `BeginFrame` 之后才确定 —— 那是**消费方**
// 才能做的事。所以如果包里存"这一个 slot 的句柄"，生产方就必须先知道
// slot，于是生产被逼回渲染线程，**队列就白建了**。
//
// 结论：slot 相关的句柄以数组形式进包，由消费方按已知的 slot 取。
// 这不是权宜之计 —— 它正是"生产方不碰设备"这条要求的直接推论。
//
// 【为什么是固定容量】`kMaxObjects` 是**有意的上限，不是偷懒**。它把
// "物体数量超出预期"从"静默分配失败或性能崩塌"变成一条明确的报错。
// 1024 远超当前场景的 16。代价是这块内存必须放在堆上：一个包 Debug
// 实测 106,688 B，四个（队列 3 + immediate 1）约 418 KB。`SceneContext`
// 是栈上的局部变量，直接放进对象里会把栈打爆 —— 而且是在别人的机器上。
// ─────────────────────────────────────────────────────────────────────

#include "runtime/frame/frame_queue.hpp"
#include "runtime/render/renderer/render_object.hpp"
#include "runtime/render/renderer/scene_frame.hpp"

#include <cstdint>

namespace Daedalus::Renderer
{

// ── 【P2 / M6a：pass 列表是帧数据的一部分】────────────────────────────
//
// 【为什么 pass 必须进 FramePacket】蓝图 §2.1 P6："这一帧有哪些 pass
// 能从数据结构静态枚举"；B6："pass 拓扑由数据决定，可静态枚举、可计数"。
// M6a 之前一帧只有 1 个硬编码 pass，pass 的边界由 `RenderOnce` 的代码
// 顺序决定 —— 于是"这一帧有几个 pass"这个问题在数据结构上无答案，
// 也无法在探针里断言 passes 的数量。
//
// 【为什么要 first_object/object_count 而不是每个 pass 自带物体数组】
// 深度预通道与主通道画的是**同一批物体**（16 个）。把物体数组复制两份
// 会让包大小翻倍；用"切片"表达则 pass 只描述"画这一段的哪些物体"。
// 这是"数据驱动拓扑"的最小可用形状；将来的 RDG-lite 也是同一个方向。
//
// 【为什么是定长数组】生产方不得分配（跨线程安全的 POD 帧包）。
// `kMaxPasses = 4` 是**有意的上限**：超出时 `AddPass()` 记 overflow，
// 消费方据此报错，而不是静默丢 pass。
enum class FramePassKind : uint8_t
{
    DepthPrepass = 0,  // 只写深度、不写颜色
    MainColor,         // 写颜色（+ 深度测试）
};

struct FramePass
{
    FramePassKind kind{FramePassKind::MainColor};
    uint32_t first_object{0};
    uint32_t object_count{0};

    bool use_depth{true};
    bool write_color{true};
    // 【load 语义】true = 清，false = 保留上一 pass 的结果。
    // 多 pass 渲染到同一附件时，第二个及以后的 pass 必须为 false ——
    // 否则前一个 pass 的结果会被清掉，而且**不会报错**。
    bool clear_color{true};
    bool clear_depth{true};
    float color[4]{0.04f, 0.05f, 0.07f, 1.0f};
    float depth_clear{1.0f};
    char debug_name[24]{};
};

constexpr uint32_t kMaxFramePasses = 4;

struct FramePacket
{
    static constexpr uint32_t kMaxObjects = 1024;

    // 每物体的 slot 相关句柄要几份。
    //
    // 【为什么不是 frames_in_flight】那个值是运行期可配的，而这是编译期
    // 数组。取一个**上界**，并在消费时断言 `slot < kMaxFrameSlots` ——
    // 配得比它大就会在断言里炸，而不是越界读。
    static constexpr uint32_t kMaxFrameSlots = 4;

    // ── 每帧全局（set 0）─────────────────────────────────────────
    //
    // 世界矩阵在 `RenderObject` 里（走 push constant），这一组才真的是
    // "整个 pass 共用一份"。
    FrameConstants frame;

    // 每帧常量缓冲是**按 frame slot 分槽**的（CPU 写这一帧时 GPU 可能还在
    // 读上一帧那份），所以缓冲与绑定都是每 slot 一个。生产方填全部，
    // 消费方按自己知道的 slot 取 —— 与"为什么句柄是数组"同理。
    //
    // 【为什么缓冲句柄也要进包】因为**生产方不碰设备**。场景创建这些
    // 缓冲，但写它们的只有消费方 —— 写入时机取决于 slot。
    RHI::BufferHandle frame_constant_buffers[kMaxFrameSlots];
    RHI::BindGroupHandle frame_bind_groups[kMaxFrameSlots];

    // ── 每个物体 ─────────────────────────────────────────────────
    //
    // 世界矩阵在 `RenderObject` 里，而它需要的一切句柄都是 slot 无关的
    // （pipeline / layout / mesh）。于是包里一个按 slot 索引的每物体数组
    // 都不剩 —— 这也是包从 344 KB 掉到约 106 KB 的原因。
    RenderObject objects[kMaxObjects];
    uint32_t object_count{0};

    // 本帧**因为超出上限而没能放进来的**物体数。
    //
    // 【为什么它必须存在】越界写入是 UB，所以必须在写之前挡住；而"挡住了"
    // 如果没人知道，表现就是"少画了几个物体" —— 那看起来像场景的 bug。
    // 把"挡住"和"记下来"放在同一个地方，才不会一边挡一边漏报。
    uint32_t overflow_count{0};

    // ── 尺寸变化请求（D15）───────────────────────────────────────
    //
    // **0 表示"没有请求"**，非零表示"这一帧之前请把交换链改成这个尺寸"。
    //
    // 【为什么它必须在包里传，而不是生产方直接调 Resize】因为 Resize 会
    // `WaitIdle` + 重建交换链 + 重建深度缓冲 —— 全都是设备操作，而
    // Threaded 下设备属于渲染线程。生产方直接调它的实测后果：
    //
    //   D3D12 ：`ResizeBuffers failed (hr=0x887A0005)` +
    //           "command queue has an outstanding reference"
    //   Vulkan：`[thread] MISUSE: GetCurrentBackBuffer ran on thread 1,
    //            but this device is owned by thread 2`
    //
    // 所以正确的形状是：**生产方只表达意图，消费方在拥有设备的那条线程上
    // 执行**。这与包里其它东西是同一条约束 —— 生产方不碰设备。
    uint32_t requested_width{0};
    uint32_t requested_height{0};

    // 追加一个物体位。返回 nullptr 表示**满了**。
    //
    // 【为什么由包自己管，而不是让每个写入方各自判界】判界写两处就会有
    // 一处忘。写在包里，写入方只有一条正确用法，而 overflow_count 自动
    // 跟着走。
    RenderObject* AddObject()
    {
        if (object_count >= kMaxObjects)
        {
            ++overflow_count;
            return nullptr;
        }
        return &objects[object_count++];
    }

    // ── pass 拓扑（M6a）───────────────────────────────────────────
    //
    // 生产方填 pass 列表；消费方按序遍历、按 `first_object/object_count`
    // 提交该 pass 的物体。`pass_overflow_count` 与 `overflow_count` 同理：
    // 越界必须被记录，否则"少画了一个 pass"看起来像画面 bug。
    FramePass passes[kMaxFramePasses];
    uint32_t pass_count{0};
    uint32_t pass_overflow_count{0};

    FramePass* AddPass()
    {
        if (pass_count >= kMaxFramePasses)
        {
            ++pass_overflow_count;
            return nullptr;
        }
        return &passes[pass_count++];
    }

    // 生产方看到的帧号（单调递增）。消费方用它做诊断，也用它检测
    // "消费到了一份旧的包"。
    uint64_t frame_index{0};
};

// 队列别名：MaxReady=1（决策 D2 —— 生产者只领先一帧，延迟与 2 块时相同）。
// 槽位数 = MaxReady + 2 = 3，见 frame_queue.hpp 的说明。
using FramePacketQueue = Daedalus::Frame::FrameQueue<FramePacket, 1>;

}  // namespace Daedalus::Renderer
