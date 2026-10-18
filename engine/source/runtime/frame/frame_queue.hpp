#pragma once
//
// frame/frame_queue.hpp —— 通用有界帧队列（**不知道载荷是什么**）
//
// 【为什么这一层要独立】
// 第 21 轮把队列与载荷一起放在 `runtime/frame/`，而载荷（`FramePacket`）
// 里全是渲染器类型（`RenderObject`、`SceneFrame`、RHI 句柄）。于是
// `frame/` 反向依赖 `renderer/` —— 一个"通用帧层"却在包含渲染器的头。
// S12 / 蓝图 P1a 的修法：队列模板化，载荷留在 `render/` 内。
//
//   frame/frame_queue.hpp        <- 通用机制（本文件）
//   render/renderer/frame_packet.hpp <- 载荷 FramePacket + 别名
//
// 【这条队列的性质（从 D24 ② 的 20 多轮调试里活下来的部分）】
//   * 槽位数 = MaxReady + 2：`Ready` 至多 MaxReady、`Reading` 至多 1，
//     所以 3 块（MaxReady=1）时**必然有 1 块 Free** —— 生产者结构上不阻塞。
//     多出来的那块是"生产者正在写"的，延迟代价为零。
//   * 四态显式状态机：Free → Producing → Ready → Reading → Free。
//     真值只有 `m_slot_state[]` 一处；任何推导式状态（用计数反推）都在
//     第 4/15 轮产生过 ~600 次假阳性。
//   * 不变式四条 + 交叉判据：至多 MaxReady 块 Ready、至多 1 块 Reading、
//     二者不重合、至多 1 块 Producing，且 `Ready 数 == published - consumed`。
//     违约必须**可数**（`InvariantViolationCount`）并置 fatal —— 只打印
//     的断言等于没有断言（S03）。
//   * 锁只保护"哪一块就绪"这一判断（换索引），**不保护载荷内容** ——
//     生产者写 A 的同时消费者读 B，这是队列存在的意义。
//   * 生产者绝不等待由消费者控制的东西：等待谓词是"目标槽 Free 且
//     ReadyCount < MaxReady"，不依赖任何归还/信用动作（D02/S04 的教训）。
//
// 【它对应 UE 的什么】
// 见 docs/ue-and-modern-api-correspondence.md、docs/render-thread-design.md：
// UE 的 `FRenderCommandFence` 有 `Wait()` 与 `IsFenceComplete()`，所以
// "落后多少"在任何地方都可查。本类用 `FramesBehind()` / `MaxFramesBehind()`
// / `WaitMicros()` / `WaitCount()` 提供同一性质；累计量而不是瞬时布尔，
// 因为瞬时值取决于采样时机（第 19/20 轮就在这里反复误判）。
//
// 【P0-A1/S03 的注入开关】`kInjectSlotInvariantViolation` 是编译期常量：
// 改成 true 必须看到 `SLOT INVARIANT VIOLATED` 且进程失败 —— 用来验证
// 这条检查真的会失败。环境变量门控会碰环境块（锁），实测会扰动 D24。
// ─────────────────────────────────────────────────────────────────────

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>

namespace Daedalus::Frame
{

// ── 【每一块槽位的显式状态】（第 16–17 轮）──────────────────────────
//
// 第 4 与第 15 轮两次写出同一个假阳性检查（`has_ready == published - consumed`），
// 因为它比较的是**两个计数** —— 而那与"生产者领先几帧"耦合。
// 正确的问题是"Ready 的槽位有几个"，那只有状态显式时才成立。
enum class SlotState : uint8_t
{
    Free,
    Producing,
    Ready,
    Reading,
};

const char* SlotStateName(SlotState state);

// ── 可证伪开关（编译期常量；默认 false 时零成本）──────────────────
// 理由见文件头。改 true 后 `--scene` 必须失败；改回 false 必须全绿。

// 强制一条不变式违约，用来验证 `CheckSlotInvariant()` 真的会失败。
inline constexpr bool kInjectSlotInvariantViolation = false;

// 每次取包打印 TAKE/TAKE-OUT。它是 D24 ② 取证时唯一"时机正确"的观测点，
// 保留但默认关闭：每帧两行、且会改变时序。
inline constexpr bool kTraceTake = false;

// ─────────────────────────────────────────────────────────────────────
// FrameQueue<Payload, MaxReady>
//
// Payload 要求：可默认构造、可移动/拷贝赋值。**队列不知道它的任何字段**
// （P1a 之前队列直接读 `packet.frame_index`；现在顺序判据由队列自己
// 维护的发布序号表达，见 `m_publish_sequence`）。
// ─────────────────────────────────────────────────────────────────────
template <typename Payload, uint32_t MaxReady = 1>
class FrameQueue
{
public:
    static_assert(MaxReady >= 1, "at least one ready packet must be allowed");

    // 槽位数 = MaxReady + 2（Ready 至多 MaxReady、Reading 至多 1，
    // 于是必然有 1 块 Free）。MaxReady=1 → 3 块，与 P0/P1 的实测配置一致。
    static constexpr uint32_t kSlotCount = MaxReady + 2;

    FrameQueue() = default;
    ~FrameQueue() = default;

    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;

    // ── 初始化 ───────────────────────────────────────────────────
    // 【为什么显式 Initialize 而不是构造时分配】分配会失败，而"构造时
    // 静默失败"会让后面每次 Produce 都拿到空指针。显式返回 false，
    // 调用方就能把它变成一条启动期报错。
    bool Initialize()
    {
        if (m_packets != nullptr)
        {
            return true;
        }

        // 【为什么放堆上】一块载荷在渲染器里是 ~100 KB（Debug 实测
        // 106688 B），而持有队列的 `SceneContext` 是栈上的局部变量 ——
        // 直接内联会把栈打爆，且是在别人的机器上运行期爆。
        // 整进程只在这里分配一次。
        m_packets = std::unique_ptr<Payload[]>(new (std::nothrow) Payload[kSlotCount]);
        if (m_packets == nullptr)
        {
            // 【P0-A4：错误路径必须可达】std::make_unique 抛 bad_alloc，
            // 原来那个 if 是死分支 —— 内存不足时异常穿出而不是报错。
            std::fprintf(stderr,
                         "[frame-queue] Initialize: allocation failed (%zu bytes x%u)\n",
                         sizeof(Payload),
                         kSlotCount);
            return false;
        }

        m_produce_index = 0;
        m_ready_index = 0;
        m_reading_index = 0;
        m_ready_count = 0;
        m_last_consumed_slot = 0;
        m_slot_alternations = 0;

        // 【P0-A1：累计观测清零】重新 Initialize 必须回到干净状态，
        // 否则"第二次初始化后 INV 仍 >0"会被误读成真缺陷。
        m_max_frames_behind.store(0, std::memory_order_relaxed);
        m_invariant_violations.store(0, std::memory_order_relaxed);
        m_fatal_error.store(false, std::memory_order_relaxed);
        m_out_of_order.store(0, std::memory_order_relaxed);
        m_wait_timeouts.store(0, std::memory_order_relaxed);
        m_last_consumed_sequence = 0;
        m_has_last_consumed_sequence = false;

        for (uint32_t i = 0; i < kSlotCount; ++i)
        {
            m_slot_state[i] = SlotState::Free;
            m_publish_sequence[i] = 0;
        }

        m_published.store(0, std::memory_order_relaxed);
        m_consumed.store(0, std::memory_order_relaxed);
        return true;
    }

    bool IsInitialized() const
    {
        return m_packets != nullptr;
    }

    static size_t PacketBytes()
    {
        return sizeof(Payload);
    }

    // ── 生产侧 ───────────────────────────────────────────────────
    //
    // 返回**可写**的那一份。写完必须调 `Publish()`，否则消费方看不到它。
    // 等待谓词见文件头：目标槽 Free 且 ReadyCount < MaxReady。
    Payload& BeginProduce()
    {
        // 没初始化/fatal 时返回同一个空载荷 —— 不返回引用会逼所有调用方
        // 写空检查，而"忘了 Initialize"会从启动期错误变成运行期分支。
        // 宁可让消费方看到默认（空）载荷，也不要 UB。
        if (m_packets == nullptr || m_fatal_error.load(std::memory_order_acquire))
        {
            s_unavailable = Payload{};
            return s_unavailable;
        }

        {
            std::unique_lock<std::mutex> lock(m_mutex);

            // 【把"等"变成可观测的量】只在真的睡下时计时 —— 谓词通常
            // 第一次求值就为真，所以 WaitMicros() 非零本身就是"背压真的
            // 发生了"的证据（而不是"大概发生了"）。
            const bool already_ready = m_slot_state[m_produce_index] == SlotState::Free &&
                                       m_ready_count < MaxReady;
            if (!already_ready)
            {
                const auto t0 = std::chrono::steady_clock::now();
                m_ready.wait(lock,
                             [this]
                             {
                                 const bool slot_free =
                                     m_slot_state[m_produce_index] == SlotState::Free;
                                 // 【第 17 轮的修正：用 ReadyCount < MaxReady，
                                 // 不是 ReadyCount()==0】后者要等消费者把包
                                 // **取走**（取走后是 Reading），于是生产者
                                 // 得等它渲染完才能写下一帧 → 单缓冲乒乓。
                                 //
                                 // 【P0-A1：谓词必须包含 fatal】否则违约之后
                                 // 生产者会继续睡，关停只能靠超时兜底。
                                 return (slot_free && m_ready_count < MaxReady) ||
                                        m_stop_requested.load(std::memory_order_acquire) ||
                                        m_fatal_error.load(std::memory_order_acquire);
                             });
                const auto t1 = std::chrono::steady_clock::now();
                m_wait_micros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
                ++m_wait_count;
            }
            // 【P0-A1：fatal 时不推进状态机】
            if (m_fatal_error.load(std::memory_order_acquire))
            {
                s_unavailable = Payload{};
                return s_unavailable;
            }
            // 【关停时不卡住】谓词把"被要求停"也算成立，所以这里可能
            // 条件仍不满足。那种情况下照样返回 —— 调用方在关停路径上
            // 会丢弃这一帧（本来也没有消费者了）。
            if (m_slot_state[m_produce_index] == SlotState::Free && m_ready_count < MaxReady)
            {
                m_slot_state[m_produce_index] = SlotState::Producing;
            }
            CheckSlotInvariant("BeginProduce");
        }
        if (m_fatal_error.load(std::memory_order_acquire))
        {
            s_unavailable = Payload{};
            return s_unavailable;
        }
        return m_packets[m_produce_index];
    }

    // ── 可观测性（对标 UE FRenderCommandFence 的"可查"）──────────────
    uint32_t FramesBehind() const
    {
        const uint64_t published = m_published.load(std::memory_order_acquire);
        const uint64_t consumed = m_consumed.load(std::memory_order_acquire);
        return published > consumed ? static_cast<uint32_t>(published - consumed) : 0;
    }

    uint64_t WaitMicros() const
    {
        return m_wait_micros;
    }
    uint64_t WaitCount() const
    {
        return m_wait_count;
    }

    // 最大领先帧数（累计高水位）。它替代 `wait_count` 作为 FIFO 环的判据：
    // 有界队列下生产者稳态每帧必然等一次，wait_count 不因环而下降；
    // 环真正改变的是"最大领先帧数"（S01 / 蓝图 §6.1）。
    uint32_t MaxFramesBehind() const
    {
        return m_max_frames_behind.load(std::memory_order_acquire);
    }

    // 违约必须可数且改变进程结果（S03）。正常运行时恒 0 且零输出。
    uint64_t InvariantViolationCount() const
    {
        return m_invariant_violations.load(std::memory_order_acquire);
    }
    bool HasFatalError() const
    {
        return m_fatal_error.load(std::memory_order_acquire);
    }

    // 消费侧看到的帧序不连续次数（FIFO 语义判据）。正常路径恒 0。
    uint64_t OutOfOrderCount() const
    {
        return m_out_of_order.load(std::memory_order_acquire);
    }

    // 有界等待超时次数。不等于故障（低负载下可能自然超时），但必须可数 ——
    // 否则"卡住"与"还没到"无法区分。
    uint64_t WaitTimeoutCount() const
    {
        return m_wait_timeouts.load(std::memory_order_acquire);
    }

    // 写完调用：把当前这一份标成"可消费"，并把产生下一份的索引前移。
    void Publish()
    {
        if (m_packets == nullptr || m_fatal_error.load(std::memory_order_acquire))
        {
            return;
        }

        {
            const std::lock_guard<std::mutex> lock(m_mutex);

            // ── 【P0-A1：Publish 的前置条件必须被检查】（S06 的一半）────
            // 无条件把索引指向的槽置 Ready，会在"BeginProduce 之后因
            // fatal/关停跳过了状态转移"时把 Ready/Reading 的槽强行再标
            // Ready，状态与计数当场污染。不是 Producing 就拒绝发布 +
            // 计违约 + fatal：错误必须在发生的那一次暴露。
            if (m_slot_state[m_produce_index] != SlotState::Producing)
            {
                m_invariant_violations.fetch_add(1, std::memory_order_relaxed);
                m_fatal_error.store(true, std::memory_order_release);
                std::fprintf(stderr,
                             "[frame-queue] PUBLISH WITHOUT PRODUCING: slot=%u state=%s "
                             "published=%llu consumed=%llu violations=%llu\n",
                             m_produce_index,
                             SlotStateName(m_slot_state[m_produce_index]),
                             static_cast<unsigned long long>(m_published.load()),
                             static_cast<unsigned long long>(m_consumed.load()),
                             static_cast<unsigned long long>(m_invariant_violations.load()));
                std::fflush(stderr);
                return;
            }

            // 状态转移 Producing → Ready。`m_produce_index` 指的是
            // BeginProduce 标为 Producing 的那一块。
            const uint32_t published_slot = m_produce_index;
            m_slot_state[published_slot] = SlotState::Ready;
            m_ready_index = published_slot;
            ++m_ready_count;
            m_produce_index = (m_produce_index + 1) % kSlotCount;

            // 发布序号：队列自己维护（P1a 之前读载荷的 frame_index，
            // 那让通用队列知道载荷的字段）。与 published 同源，保证
            // 消费方按 +1 递增看到。
            m_publish_sequence[published_slot] = m_published.load(std::memory_order_relaxed);
            m_published.fetch_add(1, std::memory_order_relaxed);

            // 【P0-A1：更新"最大领先"高水位】领先量的峰值只可能出现在
            // "生产者刚发布"这一刻；放在这里把"最大领先 N 帧"变成累计、
            // 可事后查询的事实，而不是依赖某次采样恰好撞上峰值。
            {
                const uint64_t published_after = m_published.load(std::memory_order_relaxed);
                const uint64_t consumed_after = m_consumed.load(std::memory_order_relaxed);
                const uint32_t behind = published_after > consumed_after
                                            ? static_cast<uint32_t>(published_after - consumed_after)
                                            : 0;
                if (behind > m_max_frames_behind.load(std::memory_order_relaxed))
                {
                    m_max_frames_behind.store(behind, std::memory_order_relaxed);
                }
            }

            CheckSlotInvariant("Publish");
        }
        // 【通知所有等待者，不是 notify_one】生产者的条件（槽位变 Free、
        // 待取被取走）与消费者的一样都在这个 m_ready 上，notify_one
        // 可能唤醒错的那一个。
        m_ready.notify_all();
    }

    // ── 消费侧 ───────────────────────────────────────────────────
    // 非阻塞：没有就绪的包时返回 nullptr，不等待。
    const Payload* TryConsume()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_fatal_error.load(std::memory_order_acquire) || m_ready_count == 0)
        {
            return nullptr;
        }
        return &TakeReadyLocked();
    }

    // 等到"有新帧"或"被要求停"为止，然后取一帧（没有就返回 nullptr）。
    //
    // 【它为什么存在 —— 消除渲染线程的忙等】只阻塞等前者，关停时线程
    // 会死在条件变量上（主线程正等它退出 → 死锁）；只忙等后者会空转烧
    // CPU。这个函数把两件事放在同一个条件变量上：Publish 与 RequestStop
    // 都 notify，于是线程只在真的没事可做时睡下。
    //
    // 【为什么带超时】谓词已覆盖退出，所以超时不是正确性所必需，而是
    // 一道保险：将来若有人加了第三种退出条件却忘了 notify，线程最多
    // 迟钝 timeout_ms，而不是永远不醒。
    const Payload* WaitForPacketOrStop(uint32_t timeout_ms = 100)
    {
        std::unique_lock<std::mutex> lock(m_mutex);

        // fatal 之后不再假装"等得到货"：立即走退出路径，而不是睡到
        // 超时再被误判成"卡住"。
        if (m_fatal_error.load(std::memory_order_acquire))
        {
            return nullptr;
        }

        const bool signalled =
            m_ready.wait_for(lock,
                             std::chrono::milliseconds(timeout_ms),
                             [this]
                             {
                                 return m_ready_count > 0 ||
                                        m_stop_requested.load(std::memory_order_acquire) ||
                                        m_fatal_error.load(std::memory_order_acquire);
                             });
        // 超时次数可数："卡住"与"只是这次轮询没货"必须能区分。
        if (!signalled)
        {
            m_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        }
        if (m_fatal_error.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        if (m_ready_count == 0)
        {
            // 【诊断：超时时检查"生产者领先了多少"】（D24 ② 第 5 轮）
            //
            // 这个位置比前几轮那些快照检查可靠：它携带了快照没有的信息
            // —— **"我确实等过了"**。已经等满一个超时仍然没有包，
            // 而 published > consumed，那就是一个**持续**的矛盾：
            // 生产者交了货，而消费者看不到。正常运行时这一支不打东西。
            const uint64_t published = m_published.load(std::memory_order_relaxed);
            const uint64_t consumed = m_consumed.load(std::memory_order_relaxed);
            if (published > consumed)
            {
                std::fprintf(stderr,
                             "[frame-queue] STARVATION: queue=%p waited %u ms, ready=0, but "
                             "published=%llu > consumed=%llu -- the producer handed over %llu "
                             "packet(s) the consumer never sees\n",
                             static_cast<const void*>(this),
                             timeout_ms,
                             static_cast<unsigned long long>(published),
                             static_cast<unsigned long long>(consumed),
                             static_cast<unsigned long long>(published - consumed));
                std::fflush(stderr);
            }
            return nullptr;
        }
        return &TakeReadyLocked();
    }

    // 让正在等待的线程醒来。关停时用：线程等的可能是"下一帧"，
    // 而那一帧永远不会来。
    void WakeAll()
    {
        // 不持锁通知 —— 持着锁通知会让被唤醒的线程立刻再阻塞一次。
        m_ready.notify_all();
    }

    // ── 消费方读完一块之后必须显式释放（第 10 轮）────────────────────
    //
    // 为什么不能"下一次取包时顺带还"：D24 ② 的记账漂移表现是状态不一致
    // （包丢了但计数对得上），而不是计数越界；能不能抓住它取决于状态
    // 是不是显式的。ReleaseSlot 把 Reading → Free 变成一次显式转移，
    // 于是"至多一块 Reading""至多一块 Ready""二者不重合"可断言。
    //
    // 调用点共 3 处（都在 engine_render_context.cpp）：主路径、关停前排空、
    // 提前返回路径。漏掉任何一处都会让那一块永远停在 Reading —— 症状是
    // 生产者卡住，正是 D24 ② 的形态。所以必须显式调用（漏掉编译不过），
    // 不能只靠 RAII。
    void ReleaseSlot()
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // 【只从 Reading 转移】关停路径上可能重复调用；盲目置 Free 会把
        // 一块 Ready 的包当成可写，症状是"包丢了但计数对得上"。
        if (m_slot_state[m_last_consumed_slot] == SlotState::Reading)
        {
            m_slot_state[m_last_consumed_slot] = SlotState::Free;
        }
        else if (m_slot_state[m_last_consumed_slot] == SlotState::Ready)
        {
            // 【这一条要说出来】把 Ready 的块当 Free 用会让那个包静默消失。
            std::fprintf(stderr,
                         "[frame-queue] ReleaseSlot on a READY slot %u (published=%llu "
                         "consumed=%llu) -- that packet would be silently lost\n",
                         m_last_consumed_slot,
                         static_cast<unsigned long long>(m_published.load()),
                         static_cast<unsigned long long>(m_consumed.load()));
            std::fflush(stderr);
        }
        CheckSlotInvariant("ReleaseSlot");

        // 唤醒生产者：那块现在可以被写了。这是 ReleaseSlot 存在的主要
        // 理由 —— 原来"消费方读完"没有任何东西通知生产者。
        m_ready.notify_all();
    }

    // ── 等"已发布的包都被消费掉"（D24 ② 第 3 轮）────────────────────
    //
    // 为什么不用"渲染线程跑了 N 帧"：那个计数与生产者领先量有关，生产者
    // 发完 N 帧时消费者可能只跑到 N-1，于是等待永远不满足（实测
    // `WaitForRenderedFrames(600) timed out at 599 rendered`）。
    // "已发布 == 已消费"说的是一件与领先量无关的事实：生产者交出去的
    // 每一帧，消费者都处理完了。
    bool WaitForAllConsumed(uint32_t timeout_ms)
    {
        std::unique_lock<std::mutex> lock(m_mutex);

        // 谓词用两个原子计数而不是 m_ready_count：m_ready_count 在
        // TakeReadyLocked 里被清、m_consumed 也在同一处递增，两者等价，
        // 但计数表达**不受"有没有包正在被处理"影响** —— 消费者在
        // RenderOnce() 里时"排空"应已达成，因为那个包确实被取走了。
        const auto drained = [this]
        {
            return m_published.load(std::memory_order_acquire) <=
                       m_consumed.load(std::memory_order_acquire) ||
                   m_fatal_error.load(std::memory_order_acquire);
        };

        // 【先查一次再等】否则"已经排空"时会白等到超时。
        if (drained())
        {
            // fatal 不等于"排空"：返回 false 让调用方放弃回读。
            return !m_fatal_error.load(std::memory_order_acquire);
        }

        const bool drained_ok =
            m_drained.wait_for(lock, std::chrono::milliseconds(timeout_ms), drained);
        return drained_ok && !m_fatal_error.load(std::memory_order_acquire);
    }

    // ── 关停 ─────────────────────────────────────────────────────
    // "暂时没有帧"与"再也不会有帧"是两件不同的事，而队列分不出来。
    // 让调用方说出来，判据就只有一个。
    void RequestStop()
    {
        m_stop_requested.store(true, std::memory_order_release);
        WakeAll();
    }
    bool IsStopRequested() const
    {
        return m_stop_requested.load(std::memory_order_acquire);
    }

    // ── 状态查询（只读；诊断与测试用）──────────────────────────────
    SlotState GetSlotState(uint32_t slot) const
    {
        return slot < kSlotCount ? m_slot_state[slot] : SlotState::Free;
    }
    uint32_t ReadyCount() const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kSlotCount; ++i)
        {
            if (m_slot_state[i] == SlotState::Ready)
            {
                ++n;
            }
        }
        return n;
    }
    uint32_t ReadingCount() const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kSlotCount; ++i)
        {
            if (m_slot_state[i] == SlotState::Reading)
            {
                ++n;
            }
        }
        return n;
    }

    // ── 四条不变式 + 交叉判据（第 16 轮 + P0-A1）────────────────────
    //
    // 【为什么它成立，而前 6 次检查不成立】那些检查比较两个计数，
    // 而计数的差异在正常交错里本来就会短暂地"看起来不对"。这一个比较
    // 的是**状态的数量上界**，与"生产者领先几帧"无关：
    //   ① 至多 MaxReady 块 Ready  ② 至多 1 块 Reading  ③ 二者不重合
    //   ④ 至多 1 块 Producing
    // 它们在**任何**正确状态下恒成立，不存在"短暂不成立"的窗口。
    //
    // 交叉判据（P0-A1）：`Ready 数 == published - consumed`。P0-b 曾证明
    // "算术界"抓不住漂移：死锁那一刻 published=2 consumed=0 ready=0，
    // 左边正好等于上界。而"该有的包一定在某一块 Ready 的状态里"是语义
    // 性质，状态显式之后可以直接断言。
    bool CheckSlotInvariant(const char* where)
    {
        uint32_t ready = 0;
        uint32_t reading = 0;
        uint32_t producing = 0;
        for (uint32_t i = 0; i < kSlotCount; ++i)
        {
            switch (m_slot_state[i])
            {
                case SlotState::Ready: ++ready; break;
                case SlotState::Reading: ++reading; break;
                case SlotState::Producing: ++producing; break;
                case SlotState::Free: break;
            }
        }

        // ③ 二者不重合 —— 枚举保证一块只有一个状态，所以这条查的是两个
        //    索引是否指向同一块（它们各自只在对应状态存在时有效）。
        const bool index_conflict =
            (ready > 0 && reading > 0) && (m_ready_index == m_reading_index);

        // ── 【第 21 轮：不变式的可证伪注入】─────────────────────────
        //
        // 撤掉状态机的一步去验证"注入必须失败"时，表现是卡死（不可重复，
        // 不能放进回归）。更好的形状：给不变式一条**故意违反**它的路径，
        // 由编译期常量门控。打开 → 检查必须报出来；关掉 → 零成本。
        if constexpr (kInjectSlotInvariantViolation)
        {
            std::fprintf(stderr,
                         "[frame-queue] INJECTED VIOLATION (this is the falsifiability "
                         "hook, not a real defect): forcing ready=MaxReady+1 to prove the check "
                         "fires\n");
            std::fflush(stderr);
            ready = MaxReady + 1;
        }

        const uint64_t published_now = m_published.load(std::memory_order_relaxed);
        const uint64_t consumed_now = m_consumed.load(std::memory_order_relaxed);
        const uint64_t expected_ready =
            published_now >= consumed_now ? published_now - consumed_now : 0;
        const bool cross_count_mismatch = (ready != expected_ready);

        if (ready > MaxReady || reading > 1 || producing > 1 || index_conflict ||
            cross_count_mismatch)
        {
            // 【P0-A1：违约必须可数、且改变进程结果】见头文件说明。
            m_invariant_violations.fetch_add(1, std::memory_order_relaxed);
            m_fatal_error.store(true, std::memory_order_release);
            std::fprintf(stderr,
                         "[frame-queue] SLOT INVARIANT VIOLATED (%s): ready=%u expected_ready=%llu "
                         "reading=%u producing=%u max_ready=%u ready_idx=%u reading_idx=%u "
                         "produce_idx=%u published=%llu consumed=%llu violations=%llu\n",
                         where != nullptr ? where : "?",
                         ready,
                         static_cast<unsigned long long>(expected_ready),
                         reading,
                         producing,
                         MaxReady,
                         m_ready_index,
                         m_reading_index,
                         m_produce_index,
                         static_cast<unsigned long long>(published_now),
                         static_cast<unsigned long long>(consumed_now),
                         static_cast<unsigned long long>(m_invariant_violations.load()));
            std::fflush(stderr);
            return false;
        }
        return true;
    }

    uint64_t PublishedCount() const
    {
        return m_published.load(std::memory_order_relaxed);
    }
    uint64_t ConsumedCount() const
    {
        return m_consumed.load(std::memory_order_relaxed);
    }
    uint64_t GetPublishedCount() const
    {
        return PublishedCount();
    }
    uint64_t GetConsumedCount() const
    {
        return ConsumedCount();
    }

    // 最近一次消费拿到的槽位下标。暴露它是因为"槽位到底有没有轮转"是
    // 队列唯一的核心性质；一个"永远生产到第 0 块、永远从第 0 块消费"的
    // 实现照样能把计数对得整整齐齐。
    uint32_t GetLastConsumedSlot() const
    {
        return m_last_consumed_slot;
    }

    // 相邻两次消费拿到**不同**槽位的次数。
    // 【为什么单看 GetLastConsumedSlot 不够】"每次都换"要跨帧才看得出来；
    // 放在这里做，调用方只需要一个数字。
    uint64_t GetSlotAlternations() const
    {
        return m_slot_alternations;
    }

private:
    Payload& TakeReadyLocked()
    {
        if constexpr (kTraceTake)
        {
            std::fprintf(stderr,
                         "[frame-queue] TAKE: queue=%p ready=%u published=%llu consumed=%llu "
                         "produce_idx=%u ready_idx=%u\n",
                         static_cast<const void*>(this),
                         m_ready_count,
                         static_cast<unsigned long long>(m_published.load()),
                         static_cast<unsigned long long>(m_consumed.load()),
                         m_produce_index,
                         m_ready_index);
            std::fflush(stderr);
        }

        const uint32_t taken = m_ready_index;

        // 先算"换没换块"，再更新 last —— 顺序反了就永远相等。
        if (m_consumed.load(std::memory_order_relaxed) > 0 && m_last_consumed_slot != taken)
        {
            ++m_slot_alternations;
        }

        m_ready_count = 0;
        m_ready_index = taken;
        m_last_consumed_slot = taken;
        m_consumed.fetch_add(1, std::memory_order_relaxed);

        // ── 【P0-A1：FIFO 顺序的语义判据 —— 序号必须严格 +1】────────
        //
        // alternations 只证明"相邻两次拿到的槽不同"，而一个"槽轮转但
        // 内容顺序错"的实现照样能通过它；发布序号连续则直接对应 FIFO。
        // 发布序号由队列自己在 Publish 里维护（P1a 之前读载荷的
        // frame_index —— 那让通用队列依赖渲染器载荷的字段）。
        {
            const uint64_t taken_sequence = m_publish_sequence[taken];
            if (m_has_last_consumed_sequence &&
                taken_sequence != m_last_consumed_sequence + 1)
            {
                m_out_of_order.fetch_add(1, std::memory_order_relaxed);
                std::fprintf(stderr,
                             "[frame-queue] OUT OF ORDER: consumed sequence %llu after %llu "
                             "(expected %llu)\n",
                             static_cast<unsigned long long>(taken_sequence),
                             static_cast<unsigned long long>(m_last_consumed_sequence),
                             static_cast<unsigned long long>(m_last_consumed_sequence + 1));
                std::fflush(stderr);
            }
            m_last_consumed_sequence = taken_sequence;
            m_has_last_consumed_sequence = true;
        }

        // 【P1：标记"消费方正在读这一块"】（第 10 轮）
        //
        // 位置在 m_last_consumed_slot = taken 之后 —— ReleaseSlot() 用它
        // 找要清哪一块，两者必须一致。顺序反了会让 ReleaseSlot 清错槽位，
        // 症状是"生产者偶尔被卡住"（离根因很远的形态）。
        m_slot_state[taken] = SlotState::Reading;
        m_reading_index = taken;

        // 【第 12 轮：标记 Reading 之后必须唤醒生产者】生产者的等待谓词
        // 里有 ReadyCount < MaxReady，而 m_ready_count 刚清成 0 —— 谓词
        // 现在为真；不通知的话生产者会一直睡到下一次误唤醒（"卡住"）。
        m_ready.notify_all();
        CheckSlotInvariant("TakeReadyLocked");

        // 【D24 ② 第 3 轮：消费了就要唤醒"等队列排空"的人】位置在
        // m_consumed 递增之后 —— 否则被唤醒的线程看到旧计数会立刻睡回去
        // （经典的"通知早于状态"）。用独立条件变量是因为谓词相反：
        // m_ready 等"有包"，m_drained 等"没包"。
        m_drained.notify_all();

        if constexpr (kTraceTake)
        {
            std::fprintf(stderr,
                         "[frame-queue] TAKE-OUT: queue=%p published=%llu consumed=%llu "
                         "take_slot=%u\n",
                         static_cast<const void*>(this),
                         static_cast<unsigned long long>(m_published.load()),
                         static_cast<unsigned long long>(m_consumed.load()),
                         taken);
            std::fflush(stderr);
        }

        return m_packets[taken];
    }

    // 未初始化/fatal 路径返回的空载荷。每个实例化一份。
    static inline Payload s_unavailable{};

    std::unique_ptr<Payload[]> m_packets;

    // 生产方写这一份。
    uint32_t m_produce_index{0};

    // ── 显式槽位状态 —— 真值在这里 ─────────────────────────────────
    SlotState m_slot_state[kSlotCount]{};
    uint32_t m_ready_index{0};    // Ready 的槽位（只在存在时有效）
    uint32_t m_reading_index{0};  // Reading 的槽位（只在存在时有效）

    // 缓存，不是真值（由 m_slot_state 唯一决定）。控制流不得依赖它
    // 以外的推导 —— 使用它的地方都只是"ReadyCount < MaxReady"的快捷方式。
    uint32_t m_ready_count{0};

    // ── 可观测性（第 18 轮；非控制流依据）──────────────────────────
    uint64_t m_wait_micros{0};
    uint64_t m_wait_count{0};

    // ── 累计观测与 fatal 状态（P0-A1）──────────────────────────────
    // 用原子：这些量会被非生产线程读（探针在渲染结束后读、验收脚本读），
    // 而原诊断计数是普通成员，跨线程读是数据竞争（S19）。
    std::atomic<uint32_t> m_max_frames_behind{0};
    std::atomic<uint64_t> m_invariant_violations{0};
    std::atomic<bool> m_fatal_error{false};
    std::atomic<uint64_t> m_out_of_order{0};
    std::atomic<uint64_t> m_wait_timeouts{0};

    // 消费侧顺序记账（只在 m_mutex 内读写）。
    uint64_t m_last_consumed_sequence{0};
    bool m_has_last_consumed_sequence{false};

    // 每个槽位的发布序号（Publish 时写入，Take 时读）。
    uint64_t m_publish_sequence[kSlotCount]{};

    // 最近一次消费取的是哪一份（诊断用，读它只在同线程下安全）。
    uint32_t m_last_consumed_slot{0};
    uint64_t m_slot_alternations{0};

    // 【锁只保护"哪一份是就绪的"这一个判断】**不保护载荷的内容** ——
    // 那正是双缓冲的意义：生产方写 A 的时候消费方在读 B，不需要互斥。
    std::mutex m_mutex;
    std::condition_variable m_ready;
    // "队列排空"的等待者（WaitForAllConsumed）。与 m_ready 共用 m_mutex，
    // 谓词相反（那边等"有包"，这边等"没包"），所以分成两个。
    std::condition_variable m_drained;

    std::atomic<bool> m_stop_requested{false};
    std::atomic<uint64_t> m_published{0};
    std::atomic<uint64_t> m_consumed{0};
};

inline const char* SlotStateName(SlotState state)
{
    switch (state)
    {
        case SlotState::Free: return "Free";
        case SlotState::Producing: return "Producing";
        case SlotState::Ready: return "Ready";
        case SlotState::Reading: return "Reading";
    }
    return "?";
}

}  // namespace Daedalus::Frame
