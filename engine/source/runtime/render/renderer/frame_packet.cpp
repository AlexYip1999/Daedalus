#include "runtime/render/renderer/frame_packet.hpp"

#include <cstdio>

namespace Daedalus::Renderer
{

size_t FramePacketQueue::PacketBytes()
{
    return sizeof(FramePacket);
}

bool FramePacketQueue::Initialize()
{
    if (m_packets != nullptr)
    {
        return true;
    }

    // 【为什么放堆上】见 frame_packet.hpp 的文件头：一个包约 336 KB，
    // 直接放进 `EngineRenderContext` 会把持有它的栈打爆 —— 而
    // `SceneContext` 恰好是栈上的局部变量。
    //
    // 这不是"每帧分配"：整个进程生命周期里只在这里分配一次。
    // 设计要避免的是**跨线程的每帧分配**，那会让"谁拥有这块内存"
    // 变成一个每帧都要回答的问题。
    m_packets = std::make_unique<FramePacket[]>(2);
    if (m_packets == nullptr)
    {
        std::fprintf(stderr,
                     "[frame-queue] Initialize: allocation failed (%zu bytes x2)\n",
                     sizeof(FramePacket));
        return false;
    }

    m_produce_index = 0;
    m_ready_index = 0;
    m_has_ready = false;
    m_last_consumed_slot = 0;
    m_slot_alternations = 0;
    m_credit_return_pending = 0;
    m_has_credit_to_return = false;
    // 两块都能写 —— 见 frame_packet.hpp 里 `m_slot_credits` 的说明。
    m_slot_credits = std::make_unique<CountedSemaphore>(2);
    m_published.store(0, std::memory_order_relaxed);
    m_consumed.store(0, std::memory_order_relaxed);
    return true;
}

FramePacket& FramePacketQueue::BeginProduce()
{
    // 没初始化就返回一个空的静态包 —— 不返回引用会逼所有调用方写空检查，
    // 而那会让"忘了 Initialize"从一个启动期错误变成一个运行期分支。
    // 这里宁可让消费方看到 object_count == 0（画面空），也不要 UB。
    if (m_packets == nullptr)
    {
        static FramePacket s_empty;
        s_empty.object_count = 0;
        return s_empty;
    }

    // 取一份槽位信用。取不到说明两块都在被用（一块在等消费、
    // 一块正在被消费），必须先等消费者还回来。
    //
    // 【这条在 T3 下无法被证伪，这是必须承认的】生产者与消费者是同一条
    // 线程、天然交替，所以信用永远够用 —— 实测把 `Acquire()` 去掉，
    // 600 帧的签名与 `alternations` **一个都不变**。
    // 它保护的是"有第二条线程且生产者跑得更快"那个情形，
    // 而那要等渲染线程真的接上（T5）才能被触发。
    // 在那之前它是**一条靠推理而不是靠断言维持的机制**。
    m_slot_credits->Acquire();
    return m_packets[m_produce_index];
}

void FramePacketQueue::Publish()
{
    if (m_packets == nullptr)
    {
        return;
    }

    {
        // 锁只加在"换索引"这一瞬 —— 见头文件的说明。
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_ready_index = m_produce_index;
        m_has_ready = true;
        m_produce_index = (m_produce_index + 1) % 2;

        // 【为什么在生产方也 ++】"生产了几份"与"发布了几份"在这里是同一步
        // （没有"写了一半"的中间态可言——Publish 是唯一的分界）。
        m_published.fetch_add(1, std::memory_order_relaxed);
    }
    m_ready.notify_one();
}

const FramePacket& FramePacketQueue::Consume()
{
    std::unique_lock<std::mutex> lock(m_mutex);

    // 【谓词而不是裸 wait】条件变量会被伪唤醒，而伪唤醒之后拿到一份
    // 根本没发布的包，症状是"偶发地画出一帧旧内容" —— 最难查的那一类。
    m_ready.wait(lock,
                 [this]
                 {
                     return m_has_ready;
                 });

    return TakeReadyLocked();
}

const FramePacket* FramePacketQueue::TryConsume()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_has_ready)
    {
        return nullptr;
    }
    return &TakeReadyLocked();
}

const FramePacket* FramePacketQueue::WaitForPacketOrStop(uint32_t timeout_ms)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_ready.wait_for(lock,
                     std::chrono::milliseconds(timeout_ms),
                     [this]
                     {
                         return m_has_ready || m_stop_requested.load(std::memory_order_acquire);
                     });
    if (!m_has_ready)
    {
        return nullptr;
    }
    return &TakeReadyLocked();
}

void FramePacketQueue::WakeAll()
{
    // 不持锁通知 —— 持着锁通知会让被唤醒的线程立刻再阻塞一次。
    m_ready.notify_all();
}

void FramePacketQueue::ReturnAllCredits()
{
    // 【为什么它必须自己持锁】
    //
    // `m_has_credit_to_return` 与 `m_credit_return_pending` 是**普通非原子**
    // 成员，它们唯一的另一处读写在 `TakeReadyLocked()` 里、**持锁**进行
    // （`frame_packet.cpp:174-179`）。
    //
    // 而本函数原本**不持锁**读写同一个 `m_has_credit_to_return` —— 于是
    // "检查后清除"在两侧都不是原子的：
    //
    //     if (m_has_credit_to_return) { Release(); m_has_credit_to_return = false; }
    //
    // 消费侧（渲染线程，`TakeReadyLocked` 内）与生产侧（主线程，
    // `StopRenderThread` 里）**可能同时读到 true**，于是 `m_slot_credits`
    // 被**重复 Release** —— 信用从 2 变 3，生产者就能覆盖消费者正在读的
    // 那一块。那正是这套机制本身要防的事（见头文件里那段"它挡住的缺陷"），
    // 而这里等于在上锁的门上开了一扇不锁的窗。
    //
    // 【为什么修基元，而不是删掉调用点】
    // 审计建议过直接删掉 `StopRenderThread` 里那次调用。但 `:416-417`
    // 那条理由成立："只 `RequestStop()` 不够 —— 它唤醒的是等在消费侧的
    // 线程，而主线程可能正等在 `BeginProduce()` 的信用上。"
    // 删掉它会把一个**可能**的竞态换成一个**可能**的死锁，那不是改进。
    // 让它持锁，则两个调用点（渲染线程退出路径、生产者侧的关停兜底）
    // 都安全 —— 这也正是 `TakeReadyLocked` 名字里那个 `Locked` 的纪律。
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_has_credit_to_return)
    {
        m_slot_credits->Release();
        m_has_credit_to_return = false;
    }
}

// 调用方**必须持有 `m_mutex`**。
const FramePacket& FramePacketQueue::TakeReadyLocked()
{
    const uint32_t taken = m_ready_index;

    // 先算"换没换块"，再更新 last —— 顺序反了就永远相等。
    if (m_consumed.load(std::memory_order_relaxed) > 0 && m_last_consumed_slot != taken)
    {
        ++m_slot_alternations;
    }

    m_has_ready = false;
    m_last_consumed_slot = taken;
    m_consumed.fetch_add(1, std::memory_order_relaxed);

    // 【还信用：还的是**上一次**消费的那块，不是刚取到的这块】
    //
    // 刚取到的这块消费者正要读，现在还不能还给生产者 —— 还了就正好
    // 允许它覆盖你正在读的内容，也就是这套机制本身要防的事。
    //
    // 上一次那块则确实读完了。于是"每消费一帧还一份"，
    // 净效果是生产者在两块都占满时停下。
    if (m_has_credit_to_return)
    {
        m_slot_credits->Release();
    }
    m_credit_return_pending = taken;
    m_has_credit_to_return = true;

    return m_packets[taken];
}

}  // namespace Daedalus::Renderer
