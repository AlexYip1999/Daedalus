#pragma once
//
// renderer/frame_packet.hpp —— 一帧的**全部内容**，纯数据
//
// 【它解决什么】
//
// 见 docs/render-thread-design.md §3.2：我们不传 lambda，传固定 POD 帧包。
//
//   UE：`TUniqueFunction<void(FRHICommandList&)>`，任意闭包。
//       因为它要在**任意时刻** enqueue 任意工作（资产流送、资源销毁、
//       控制台命令），载荷是任意代码 + 任意捕获。
//   我们：**每帧一次**，内容固定，载荷是纯数据。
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
// 才能做的事。
//
// 所以如果包里存"这一个 slot 的句柄"，生产方就必须先知道 slot，
// 于是生产被逼回渲染线程，**队列就白建了**。
//
// 结论：slot 相关的句柄以数组形式进包，由消费方按已知的 slot 取。
// 这不是权宜之计 —— 它正是"生产方不碰设备"这条要求的直接推论。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么是固定容量】
//
// `kMaxObjects` 是**有意的上限，不是偷懒**。它把"物体数量超出预期"从
// "静默分配失败或性能崩塌"变成一条明确的报错。1024 远超当前场景的 16。
//
// 代价是**这块内存必须放在堆上**：一个包约 336 KB，两个约 672 KB
// （Debug 下实测值见启动时打印的那一行）。`SceneContext` 是栈上的局部变量，
// 直接放进对象里会把栈打爆 —— 而且是在运行期、在别人的机器上。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/core/thread/counted_semaphore.hpp"
#include "runtime/render/renderer/render_object.hpp"
#include "runtime/render/renderer/scene_frame.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

namespace Daedalus::Renderer
{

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
    // 【为什么它在这里，而"每物体"的东西不在】
    // 2026-09 之前 `FrameConstants::view` 装的是**每个物体的世界矩阵** ——
    // 于是 set 0 混着两种频率的数据，而材质正需要 set 2 的地方。
    // 现在世界矩阵在 `RenderObject` 里（走 push constant），
    // 这一组才真的是"整个 pass 共用一份"。
    FrameConstants frame;

    // 每帧常量缓冲是**按 frame slot 分槽**的（CPU 写这一帧时 GPU 可能还在
    // 读上一帧那份），所以缓冲与绑定都是每 slot 一个。生产方填全部，
    // 消费方按自己知道的 slot 取 —— 与下面那段"为什么句柄是数组"同理。
    //
    // 【为什么缓冲句柄也要进包】因为**生产方不碰设备**（见文件头那条约束）。
    // 场景创建这些缓冲，但写它们的只有消费方 —— 写入时机取决于 slot。
    RHI::BufferHandle frame_constant_buffers[kMaxFrameSlots];
    RHI::BindGroupHandle frame_bind_groups[kMaxFrameSlots];

    // ── 每个物体 ─────────────────────────────────────────────────
    //
    // 【它现在是完整的自描述了】世界矩阵在 `RenderObject` 里，
    // 而它需要的一切句柄都是 slot 无关的（pipeline / layout / mesh）。
    // 于是**包里一个按 slot 索引的每物体数组都不剩** ——
    // 这也是包从 344 KB 掉到约 120 KB 的原因。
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
    // 【为什么它必须在包里传，而不是生产方直接调 `Resize`】
    // 因为 `Resize` 会 `WaitIdle` + 重建交换链 + 重建深度缓冲 ——
    // 全都是**设备操作**，而 `Threaded` 下设备属于渲染线程。
    // 生产方（主线程）直接调它的实测后果（本轮撞到）：
    //
    //   D3D12 ：`ResizeBuffers failed (hr=0x887A0005)` +
    //           "command queue has an outstanding reference" ——
    //           主线程在销毁渲染线程仍在用的资源
    //   Vulkan：`[thread] MISUSE: GetCurrentBackBuffer ran on thread 1,
    //            but this device is owned by thread 2` —— 归属守卫直接拒绝
    //
    // 所以正确的形状是：**生产方只表达意图，消费方在拥有设备的那条线程上执行**。
    // 这与包里其它东西是同一条约束 —— 生产方不碰设备（见本文件开头）。
    //
    // 【为什么放在这里而不是另开一条消息通道】
    // 因为它天然是"这一帧的事"：尺寸变了，从这一帧起用新尺寸。
    // 而包本来就是"这一帧画什么"的完整描述，尺寸属于它。
    // 另开一条通道会引入第二个同步点，而两者的时序还必须相互对。
    uint32_t requested_width{0};
    uint32_t requested_height{0};

    // 追加一个物体位。返回 nullptr 表示**满了**。
    //
    // 【为什么由包自己管，而不是让每个写入方各自判界】
    // 判界写两处就会有一处忘。写在包里，写入方只有一条正确用法，
    // 而 `overflow_count` 自动跟着走。
    RenderObject* AddObject()
    {
        if (object_count >= kMaxObjects)
        {
            ++overflow_count;
            return nullptr;
        }
        return &objects[object_count++];
    }

    // pass 的描述。放进包里是因为它也是"这一帧怎么画"的一部分。
    float clear_color[4]{0.04f, 0.05f, 0.07f, 1.0f};
    float clear_depth{1.0f};
    bool use_depth{true};

    // 生产方看到的帧号（单调递增）。消费方用它做诊断，
    // 也用它检测"消费到了一份旧的包"。
    uint64_t frame_index{0};
};

// ─────────────────────────────────────────────────────────────────────
// 双缓冲队列 —— 这条**照抄 UE**
// ─────────────────────────────────────────────────────────────────────
//
// 见 docs/render-thread-design.md §3.3：
//
//   * 游戏线程写"生产"那一份，写完交换索引
//   * 渲染线程等条件变量，醒来后**一次搬走整个缓冲**
//   * **锁的粒度是"换指针"，不是"每条命令"**
//
// 【为什么是 2 而不是 N】游戏线程只领先一帧就够了。超过一帧意味着输入延迟
// 增加而吞吐不变 —— 那是净损失。这与 `frames_in_flight = 2` 是同一个数，
// 但**不是同一个概念**（那个是 GPU 侧在飞，这个是 CPU 侧生产）。
//
// 【T3 阶段它被怎么用】
// 渲染线程在 T5 才出现。T3 里生产者与消费者是**同一条线程**，
// 于是 `Consume()` 一定不会等到东西 —— 但整条数据通路（写哪一份、
// 发布、取哪一份）都是真的在跑。任何"交接丢了/取错了半块"的 bug
// 在这里就会显形，而不必等到有线程的时候。
class FramePacketQueue
{
public:
    FramePacketQueue() = default;
    ~FramePacketQueue() = default;

    FramePacketQueue(const FramePacketQueue&) = delete;
    FramePacketQueue& operator=(const FramePacketQueue&) = delete;

    // 分配两块包缓冲。
    //
    // 【为什么是显式的 Initialize，而不是构造时就分配】
    // 因为分配会失败，而"构造时静默失败"会让后面每次 Produce 都拿到空指针。
    // 显式返回 false，调用方就能把它变成一条启动期报错。
    bool Initialize();

    bool IsInitialized() const
    {
        return m_packets != nullptr;
    }

    static size_t PacketBytes();

    // ── 生产侧 ───────────────────────────────────────────────────
    //
    // 返回**可写**的那一份。写完必须调 `Publish()`，否则消费方看不到它。
    //
    // 【T5 之后它会阻塞】只有两块缓冲，所以生产者领先两帧之后必须等
    // 消费者把其中一块还回来 —— 否则它会覆盖消费者正在读的那块。
    // 见 `m_slot_credits` 的说明。T3 时消费者与生产者同线程，
    // 交替天然成立，所以那时它从不等。
    FramePacket& BeginProduce();

    // 写完调用：把当前这一份标成"可消费"，并把下一份切成可写的。
    void Publish();

    // ── 消费侧 ───────────────────────────────────────────────────
    //
    // 取一份已发布的包。没有就等条件变量。
    //
    // 【T3 下它一定不会阻塞】生产者与消费者是同一条线程，且 `Publish()`
    // 总在 `Consume()` 之前。这一点由 `published_count == consumed_count + 1`
    // 那个不变量保证 —— 断言就写在这里。
    const FramePacket& Consume();

    // 非阻塞版本：没有就绪的包时返回 nullptr，**不等待**。
    const FramePacket* TryConsume();

    // 等到"有新帧"**或**"被要求停"为止，然后取一帧（没有就返回 nullptr）。
    //
    // 【它为什么存在 —— 消除渲染线程的忙等】
    //
    // 渲染线程的循环天然要回答两个问题："有帧吗"与"要停吗"。
    // 只阻塞等前者，关停时线程会死在条件变量上（主线程正等它退出 →
    // 死锁）；只忙等后者，线程会空转烧 CPU。
    //
    // 这个函数把两件事放在**同一个条件变量**上：`Publish()` 与
    // `RequestStop()` 都会 `notify`，于是线程只在真的没事可做时睡下 ——
    // 既不是死锁，也不是自旋。
    //
    // 【为什么带超时】谓词已经覆盖了退出，所以超时不是正确性所必需，
    // 而是一道保险：万一将来有人加了第三种退出条件却忘了 notify，
    // 线程最多迟钝 `timeout_ms`，而不是永远不醒。
    const FramePacket* WaitForPacketOrStop(uint32_t timeout_ms = 100);

    // 让正在等待的线程醒来。关停时用：线程等的可能是"下一帧"，
    // 而那一帧永远不会来。
    void WakeAll();

    // ── 【等"已发布的包都被消费掉"】（D24 ② 第 3 轮）──────────────
    //
    // 【为什么需要它，而不是等"渲染线程跑了 N 帧"】
    // `EngineRenderContext::WaitForRenderedFrames(N)` 原来等的是
    // `m_rendered_frames >= N`。而那个计数与"生产者领先多少"有关：
    // 生产者发完 N 帧时，消费者可能只跑到 N-1 —— 于是**等待永远不满足**，
    // 超时之后调用方在"还有一帧没画"的状态下去回读。
    //
    // 实测（第 2 轮）：`--suspend-shutdown-probe` 与
    // `--scene --render-mode threaded` 两个判据因此**互斥** ——
    // 修好一边，另一边就变成
    //     WaitForRenderedFrames(600) timed out at 599 rendered
    //     published=600 consumed=599
    //
    // 【为什么"已发布 == 已消费"是对的条件】
    // 它说的是一件与**领先量无关**的事实：生产者已经交出去的每一帧，
    // 消费者都处理完了。而"渲染了 N 帧"说的是"消费者追上了某个绝对帧号"——
    // 那个帧号只有在生产者恰好领先 ≤ 1 时才追得上。
    //
    // 【它与 `WaitForRenderedFrames` 的分工】后者在**等一帧画完**时仍然是
    // 对的（例如 `SuspendRenderThread` 之前的那个等待）；本函数用于
    // **回读之前**，那里需要的正是"队列排空"。
    bool WaitForAllConsumed(uint32_t timeout_ms);

    // 把消费者手里攥着的槽位信用全部还给生产者。
    //
    // 【为什么关停时必须调它，而且必须在 join 之前】
    // 生产者可能正阻塞在 `BeginProduce()` 里等信用 —— 那说明消费者手里
    // 还有没还的。消费者退出而不还，生产者就永远醒不来，而它等的那个
    // "归还"已经不可能发生。**那是死锁。**
    // 【它自己持 `m_mutex` —— 这一点与 `TakeReadyLocked` 对称】
    //
    // 这两个字段（`m_credit_return_pending` / `m_has_credit_to_return`）是
    // **普通非原子**成员，唯一的另一处读写在 `TakeReadyLocked()` 里持锁进行。
    // 本函数原先不持锁，于是两边可能同时读到 `true` → 重复 `Release()`
    // → 信用从 2 变 3 → 生产者覆盖消费者正在读的那一块。
    // 细节与"为什么修基元而不是删调用点"写在 `frame_packet.cpp` 的定义处。
    //
    // 【持锁调用 `m_slot_credits->Release()` 是安全的】信号量的 `Release`
    // 只碰它自己的互斥量 + `notify_one`，不回调本队列，所以不存在
    // "队列锁 → 信号量锁"之外的反向获取。
    void ReturnAllCredits();

    // ── 关停 ─────────────────────────────────────────────────────
    //
    // 【为什么关停需要显式状态】因为"暂时没有帧"与"再也不会有帧"是
    // 两件不同的事，而队列自己分不出来。让调用方说出来，判据就只有一个。
    void RequestStop()
    {
        m_stop_requested.store(true, std::memory_order_release);
        WakeAll();
    }
    bool IsStopRequested() const
    {
        return m_stop_requested.load(std::memory_order_acquire);
    }

    // ── 【诊断：这一对数字必须守恒】（D24）───────────────────────
    //
    // 【不变式】`Available() + (published - consumed) == 2`（初始信用数）。
    //
    // 为什么是它：生产者 `Acquire()` 一份然后 `Publish()`，消费者
    // `TakeReadyLocked()` 里还**上一次**那一份。于是"已发布未消费"的每一帧
    // 都正好占着一份信用。任一侧算错，这个和就会漂移 —— 而漂移的表现
    // 是**死锁**（生产者等信用、消费者等包），也就是 D24 的栈形状。
    //
    // 【为什么是只读的】它的用途是**从调试器里读**（cdb 里
    // `?? queue.AvailableSlotCredits()`），不是在代码里做控制流 ——
    // 拿它判断会引入新的竞态。
    uint32_t AvailableSlotCredits() const
    {
        return m_slot_credits ? m_slot_credits->Available() : 0;
    }
    uint64_t PublishedCount() const
    {
        return m_published.load(std::memory_order_relaxed);
    }
    uint64_t ConsumedCount() const
    {
        return m_consumed.load(std::memory_order_relaxed);
    }

    // ── 统计（探针与诊断用）───────────────────────────────────────
    uint64_t GetPublishedCount() const
    {
        return m_published.load(std::memory_order_relaxed);
    }
    uint64_t GetConsumedCount() const
    {
        return m_consumed.load(std::memory_order_relaxed);
    }

    // 最近一次 Consume 拿到的缓冲下标（0 或 1）。
    //
    // 【它为什么值得暴露】"双缓冲到底有没有换"是这条队列唯一的核心性质。
    // 只看 `published_count` 是看不出来的 —— 一个"永远生产到第 0 块、
    // 永远从第 0 块消费"的实现照样能把计数对得整整齐齐。
    uint32_t GetLastConsumedSlot() const
    {
        return m_last_consumed_slot;
    }

    // 相邻两次消费拿到**不同**块的次数。
    //
    // 【为什么单看 GetLastConsumedSlot 不够】它只告诉你最后一块是哪个。
    // "每次都换"这件事要跨帧才看得出来，而跨帧的比较必须有人做 ——
    // 放在这里做，调用方就只需要一个数字。
    //
    // 【为什么像素验不出它】生产者与消费者在 T3 是同一条线程：
    // "永远用第 0 块"的实现照样能画出正确的画面（写第 0 块、读第 0 块，
    // 中间没有任何别的写入者）。所以这一条**必须**单独断言，
    // 否则双缓冲退化成一个普通成员而没有任何东西会发现。
    uint64_t GetSlotAlternations() const
    {
        return m_slot_alternations;
    }

private:
    std::unique_ptr<FramePacket[]> m_packets;

    // 生产方写这一份。
    uint32_t m_produce_index{0};
    // 已发布、等待消费的那一份。
    uint32_t m_ready_index{0};
    bool m_has_ready{false};
    // 最近一次消费取的是哪一份（诊断用，读它只在同线程下安全）。
    uint32_t m_last_consumed_slot{0};
    uint64_t m_slot_alternations{0};

    // 【锁只保护"哪一份是就绪的"这一个判断】
    // **不保护包的内容** —— 那正是双缓冲的意义：生产方写 A 的时候，
    // 消费方在读 B，两者不需要互斥。
    std::mutex m_mutex;
    std::condition_variable m_ready;
    // 【D24 ② 第 3 轮】"队列排空"的等待者（`WaitForAllConsumed`）。
    // 与 `m_ready` 共用 `m_mutex`，但谓词相反（那边等"有包"，这边等"没包"），
    // 所以分成两个 —— 见 `TakeReadyLocked` 里通知处的说明。
    std::condition_variable m_drained;

    // ── 槽位信用（双缓冲的背压）──────────────────────────────────
    //
    // 【它挡住的缺陷：覆盖正在被读的那一块】
    //
    // 只有两块缓冲，而生产者可以一直跑。T3 时消费者与生产者同线程，
    // "生产 -> 消费"天然交替，永远撞不上。**一有线程就不是了**：
    // 消费者读第 N 帧时，生产者已经能写第 N+1 帧，而如果它跑得更快，
    // 第 N+2 帧就会写回第 N 帧那一块。
    //
    // 症状是**画面偶尔撕裂或闪一下**，只在负载恰好合适时出现 ——
    // 属于最难复现的一类，而且两边都合法地读写同一块内存，不报任何错。
    //
    // 【在这之前这里是什么】一句注释："要撞上需要生产方连着跑两轮而
    // 消费方一轮都没跑完 —— 那是队列被误用的信号，由调用方（帧循环）
    // 保证不发生。" 而一有线程，**调用方保证不了**：谁快谁慢取决于负载。
    // 把注释里的不变量做成真的机制，是这一步的全部内容。
    //
    // 机制：每个槽位一份信用，初始 2 份（两块都能写）。
    //   `BeginProduce()` 取一份 —— 取不到说明两块都在用，阻塞等待
    //   `Consume()`     还上一份（还给**上一次**消费的那块）
    std::unique_ptr<CountedSemaphore> m_slot_credits;
    uint32_t m_credit_return_pending{0};
    bool m_has_credit_to_return{false};

    // 调用方**必须持有 `m_mutex`**。名字里的 `Locked` 就是这个意思。
    const FramePacket& TakeReadyLocked();

    std::atomic<bool> m_stop_requested{false};

    std::atomic<uint64_t> m_published{0};
    std::atomic<uint64_t> m_consumed{0};
};

}  // namespace Daedalus::Renderer
