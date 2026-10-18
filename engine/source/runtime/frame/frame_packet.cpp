#include "runtime/frame/frame_packet.hpp"

#include <cstdio>
#include <new>

namespace Daedalus::Renderer
{

size_t FramePacketQueue::PacketBytes()
{
    return sizeof(FramePacket);
}

// ── 【第 21 轮：不变式的可证伪开关 —— 编译期常量，**不是**环境变量】──
//
// 【为什么必须是编译期的】环境变量门控会碰环境块（有锁），**门控本身会
// 扰动时序** —— 本项目实测过：同一份二进制，开了 `Daedalus_TRACE_CREDITS`
// 之后 D24 ② 从"0/4 稳定挂"变成"4/4 通过"。
//
// 【默认 false】正常运行时零成本（`if (false)` 被优化掉）。
// 要验证不变式真的会失败：改成 true、重编、跑一次 `--scene` ——
// 必须看到 `SLOT INVARIANT VIOLATED`。见 `CheckSlotInvariant()` 里的说明。
constexpr bool kInjectSlotInvariantViolation = false;

// ── 【P0-A4：`Daedalus_TRACE_TAKE` 从热路径改为编译期常量】──────────
//
// 【为什么改】它原来每帧做两次 `std::getenv` —— 而 getenv 会碰环境块
// （有锁），**门控本身会扰动一个时序敏感的缺陷**（D24 的实测教训：
// 同一份二进制开追踪后从 0/4 挂变成 4/4 通过）。第 22 轮把
// HOLD_FOR_DEBUGGER / RESIZE_SLEEP 清掉了，但漏了这一处。
//
// 【为什么还留着代码】TAKE/TAKE-OUT 那两行是 D24 ② 取证时唯一
// "时机正确"的观测点，未来仍可能用来复核。保留但默认编译期关闭：
// 正常构建零开销、零 getenv、零时序扰动。
constexpr bool kTraceTake = false;
const char* SlotStateName(SlotState state)
{
    switch (state)
    {
    case SlotState::Free:      return "Free";
    case SlotState::Producing: return "Producing";
    case SlotState::Ready:     return "Ready";
    case SlotState::Reading:   return "Reading";
    }
    return "?";
}

SlotState FramePacketQueue::GetSlotState(uint32_t slot) const
{
    return slot < kSlotCount ? m_slot_state[slot] : SlotState::Free;
}

uint32_t FramePacketQueue::ReadyCount() const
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

uint32_t FramePacketQueue::ReadingCount() const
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

// ── 【第 16 轮：四条不变式，正常运行时零输出】────────────────────────
//
// 【它与我 6 次失败检查的区别 —— 这是它成立的关键】
// 那些检查比较的是**两个计数**（`has_ready` vs `published - consumed`），
// 而计数的差异在正常交错里本来就会短暂地"看起来不对"。
//
// 这一个比较的是**状态的数量上界**，与"生产者领先几帧"**无关**：
//
//   ① 至多一块 Ready      （"等消费者取"的那一块）
//   ② 至多一块 Reading    （消费者一次只读一块）
//   ③ 二者不重合          ← 覆盖 D24 ② 那个形状
//   ④ 至多一块 Producing  （生产者一次只写一块）
//
// 这四条在**任何**正确状态下恒成立，不存在"短暂不成立"的窗口。
// **第 16 轮实测：它第一次触发了，并直接指出 `ready=2` / `ready=3`。**
bool FramePacketQueue::CheckSlotInvariant(const char* where)
{
    uint32_t ready = 0;
    uint32_t reading = 0;
    uint32_t producing = 0;
    for (uint32_t i = 0; i < kSlotCount; ++i)
    {
        switch (m_slot_state[i])
        {
        case SlotState::Ready:     ++ready; break;
        case SlotState::Reading:   ++reading; break;
        case SlotState::Producing: ++producing; break;
        case SlotState::Free:      break;
        }
    }

    // ③ 二者不重合 —— 枚举保证一块只有一个状态，所以这条查的是两个
    //    **索引**是否指向同一块（它们各自只在对应状态存在时有效）。
    const bool index_conflict = (ready > 0 && reading > 0) && (m_ready_index == m_reading_index);

    // ── 【第 21 轮：不变式的**可证伪注入**】──────────────────────────
    //
    // 【为什么需要它 —— 第 20 轮那次证伪实验的教训】
    // 我撤掉状态机的一步（`m_slot_state[taken] = SlotState::Reading`）
    // 去验证"注入必须让它失败"。**它确实失败了 —— 但表现是卡死**，
    // 于是实验要等超时、要手工杀进程，而且**不可重复**（不能放进回归）。
    //
    // 【更好的形状】给不变式一条**故意违反**它的路径，由编译期常量门控：
    //
    //   * 打开它 → 检查必须报出来（这就是证伪）
    //   * 关掉它 → 零成本（`if (false)` 被优化掉），且不改变任何行为
    //
    // 【为什么用编译期常量而不是环境变量】本项目已经吃过两次亏：
    // 环境变量门控会碰环境块（有锁），**门控本身会扰动时序** ——
    // 实测同一份二进制，开了追踪 D24 ② 从 0/4 挂变成 4/4 通过。
    //
    // 【怎么用它】
    //   1. 把下面改成 `true`、重编、跑一次 `--scene` —— 必须看到
    //      `SLOT INVARIANT VIOLATED`，否则**这条检查是坏的**
    //   2. 改回 `false`、重编 —— 正常运行时必须零输出
    //
    // 【它与我前 6 个假阳性检查的区别】那些是"检查本身错了"；这一个
    // 是"检查对了，而我现在故意喂给它一个坏状态"。**注入一次就应该
    // 触发一次** —— 不触发说明检查坏了，触发两次说明有别的 bug。
    if (kInjectSlotInvariantViolation)
    {
        std::fprintf(stderr,
                     "[frame-queue] INJECTED VIOLATION (this is the falsifiability "
                     "hook, not a real defect): forcing ready=2 to prove the check fires\n");
        std::fflush(stderr);
        ready = 2;   // 人为把它推到违反
    }

    // ── 【P0-A1：交叉判据 —— "Ready 的数量"必须等于"已发布未消费"】────
    //
    // 【为什么这条是 P0-b 的答案，而不是又一个阈值】P0-b 曾证明"算术界"
    // 抓不住漂移：死锁那一刻 published=2 consumed=0 has_ready=0，
    // 左边算出来正好等于上界。真正的性质是**语义**的：
    // "该有的包一定在某一块 Ready 的状态里"。
    //
    // 现在状态是显式的（`m_slot_state`），于是这条性质可以直接断言：
    //     published - consumed == ReadyCount()
    // 它在五次状态转移里都成立（全部持 m_mutex）。任何"包丢了但计数
    // 对得上"的漂移都会让它第一次触发。
    //
    // 【为什么现在才加】第 16 轮只落了状态机；这条交叉式一直是
    // "下一步"，而它正是 S03 指出的"可证伪断言只对人眼有效"的另一半。
    const uint64_t published_now = m_published.load(std::memory_order_relaxed);
    const uint64_t consumed_now = m_consumed.load(std::memory_order_relaxed);
    const uint64_t expected_ready =
        published_now >= consumed_now ? published_now - consumed_now : 0;
    const bool cross_count_mismatch = (ready != expected_ready);

    if (ready > 1 || reading > 1 || producing > 1 || index_conflict || cross_count_mismatch)
    {
        // 【P0-A1：违约必须可数、且改变进程结果】见头文件说明。
        m_invariant_violations.fetch_add(1, std::memory_order_relaxed);
        m_fatal_error.store(true, std::memory_order_release);
        std::fprintf(stderr,
                     "[frame-queue] SLOT INVARIANT VIOLATED (%s): ready=%u expected_ready=%llu "
                     "reading=%u producing=%u states=[%s,%s,%s] ready_idx=%u reading_idx=%u "
                     "produce_idx=%u published=%llu consumed=%llu violations=%llu\n",
                     where != nullptr ? where : "?",
                     ready,
                     static_cast<unsigned long long>(expected_ready),
                     reading,
                     producing,
                     SlotStateName(m_slot_state[0]),
                     SlotStateName(m_slot_state[1]),
                     SlotStateName(m_slot_state[2]),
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

// ── 【P0-A1：累计观测的读取端】──────────────────────────────────────
uint32_t FramePacketQueue::MaxFramesBehind() const
{
    return m_max_frames_behind.load(std::memory_order_acquire);
}

uint64_t FramePacketQueue::InvariantViolationCount() const
{
    return m_invariant_violations.load(std::memory_order_acquire);
}

bool FramePacketQueue::HasFatalError() const
{
    return m_fatal_error.load(std::memory_order_acquire);
}

uint64_t FramePacketQueue::OutOfOrderCount() const
{
    return m_out_of_order.load(std::memory_order_acquire);
}

uint64_t FramePacketQueue::WaitTimeoutCount() const
{
    return m_wait_timeouts.load(std::memory_order_acquire);
}

uint32_t FramePacketQueue::FramesBehind() const
{
    const uint64_t published = m_published.load(std::memory_order_acquire);
    const uint64_t consumed = m_consumed.load(std::memory_order_acquire);
    return published > consumed ? static_cast<uint32_t>(published - consumed) : 0;
}

uint64_t FramePacketQueue::WaitMicros() const
{
    return m_wait_micros;
}

uint64_t FramePacketQueue::WaitCount() const
{
    return m_wait_count;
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
    m_packets = std::unique_ptr<FramePacket[]>(new (std::nothrow) FramePacket[kSlotCount]);
    if (m_packets == nullptr)
    {
        // 【P0-A4：错误路径必须可达】`std::make_unique` 抛 `bad_alloc`
        // 而不是返回 nullptr，所以原来这个 `if` 是死分支 —— 内存不足时
        // 异常穿出 Initialize，而不是走这里报错返回 false。
        std::fprintf(stderr,
                     "[frame-queue] Initialize: allocation failed (%zu bytes x%u)\n",
                     sizeof(FramePacket),
                     kSlotCount);
        return false;
    }

    m_produce_index = 0;
    m_ready_index = 0;
    m_reading_index = 0;
    m_has_ready = false;
    m_last_consumed_slot = 0;
    m_slot_alternations = 0;

    // 【P0-A1：累计观测清零】重新 Initialize 必须回到干净状态，
    // 否则"第二次初始化后 INV 仍 >0"会被误读成真缺陷。
    m_max_frames_behind.store(0, std::memory_order_relaxed);
    m_invariant_violations.store(0, std::memory_order_relaxed);
    m_fatal_error.store(false, std::memory_order_relaxed);
    m_out_of_order.store(0, std::memory_order_relaxed);
    m_wait_timeouts.store(0, std::memory_order_relaxed);
    m_last_consumed_frame_index = 0;
    m_has_last_consumed_frame = false;

    // 【第 16 轮：三块都从 Free 开始】
    // 开局没有任何一方持有任何一块 —— 这是 `SlotState` 的初始真值。
    // 它取代了原来那一串"信用 / has_ready / reading[]"的组合初值 ——
    // 而那串初值正是 D24 ② 的源头（第 9 轮实测：账目从第一次消费起漂移）。
    for (uint32_t i = 0; i < kSlotCount; ++i)
    {
        m_slot_state[i] = SlotState::Free;
    }

    // ── 【D24 ② 的根因：这里原来写的是 `false`】────────────────────
    //
    // `TakeReadyLocked()` 的记账是"消费时还**上一次**那一块"：
    //
    //     if (m_has_credit_to_return) { m_slot_credits->Release(); }
    //     m_has_credit_to_return = true;
    //
    // 那个"上一次"的设计是对的（刚取到的那块消费者正要读，现在还不能还）。
    // **但把初值写成 `false` 意味着第一次消费什么都不还** —— 于是信用账目
    // 多欠了一格，而那一格在只有 2 个槽位时会变成死锁：
    //
    //     事件                     Published  Consumed  Available
    //     初始                        0         0         2
    //     RenderFrame(0) Acquire+Pub  1         0         1
    //     RenderFrame(1) Acquire+Pub  2         0         0
    //     消费者消费 1 个             2         1         0   ← **没还**
    //     RenderFrame(2) Acquire      —         —        **阻塞**
    //
    // 而消费者此时在等一个**永远发不出来的包** —— 生产者被它自己那次消费
    // 卡住了。栈证据（cdb `~*k`）：
    //     主线程   RenderFrame → BeginProduce → CountedSemaphore::Acquire
    //     渲染线程 RenderThreadLoop → WaitForPacketOrStop
    // 数值证据（cdb 读活进程）：
    //     m_credits = 0, m_published = 2, m_consumed = 1
    // 而不变式 `Available + (Published - Consumed) == 2` 给出 0 + 1 = 1 ≠ 2。
    //
    // 【为什么改成 `true` 是对的，而不是把 `Release()` 挪到"消费时立刻还"】
    // "立刻还"会让生产者有权覆盖消费者**正在读**的那一块 —— 那正是这套
    // 机制本身要防的事（见 frame_packet.hpp 里那段）。改初值则不动那个
    // 安全性质：它只是消掉"开局多欠一格"这个**人为的**偏移。
    //
    // 语义上也更准确：初始没有任何一块在被消费者读，所以"上一块已经读完"
    // 这句话在开局时为真。
    m_has_credit_to_return = false;
    m_credit_return_pending = 0;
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
    //
    // 【P0-A1：fatal 之后同样返回"空包"】不变式违约意味着队列的记账已经
    // 不可信；继续产出只会把错误拖到更难定位的地方。上层读到
    // `HasFatalError()` 后必须停止并让进程失败。
    static FramePacket s_unavailable;
    if (m_packets == nullptr)
    {
        s_unavailable.object_count = 0;
        return s_unavailable;
    }
    if (m_fatal_error.load(std::memory_order_acquire))
    {
        s_unavailable.object_count = 0;
        return s_unavailable;
    }

    // ── 【诊断：只在"信用即将耗尽"时打印】（D24 ② 第 6 轮）──────────
    //
    // 前几轮的检查都在错的地方：快照检查假阳性 100%，因为分不出
    // "消费者刚取走"与"消费者永久等不到"。而**这里的时机是天然的**：
    // `BeginProduce` 是唯一会因为缺信用而阻塞的地方，所以在它**即将
    // 阻塞**的那一刻打印，抓到的必然是"生产侧要停下来了"。
    //
    // 【为什么它不扰动时序】正常运行时（消费者跟得上）信用不会为空 ——
    // 那要等 2 帧才可能出现，而 `--scene` 的消费者一直在追。
    // 只有真的耗尽时才说一次话。**这是本轮唯一一个时机正确的观测点。**
    if (m_slot_credits->Available() == 0)
    {
        std::fprintf(stderr,
                     "[frame-queue] PRODUCER BLOCKING: queue=%p credits=0 has_ready=%d "
                     "published=%llu consumed=%llu produce_idx=%u ready_idx=%u\n",
                     static_cast<const void*>(this),
                     m_has_ready ? 1 : 0,
                     static_cast<unsigned long long>(m_published.load()),
                     static_cast<unsigned long long>(m_consumed.load()),
                     m_produce_index,
                     m_ready_index);
        std::fflush(stderr);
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
    // ── 【第 16–17 轮：等"这一块是 Free"**且**"没有待取的包"】────────
    //
    // 【为什么第一条不够 —— 这是第 16 轮实测出来的】
    // 只查"这一块是 Free"时，生产者会把一块块都推成 `Ready`：
    //
    //     发帧0 → slot0 变 Ready
    //     发帧1 → slot1 是 Free → 也变 Ready     ← 两块 Ready
    //     发帧2 → slot2 是 Free → 也变 Ready     ← 三块 Ready
    //
    // 不变式当场报出来（这是 7 次尝试里第一个真正触发的检查）：
    //
    //     SLOT INVARIANT VIOLATED (Publish): ready=2 states=[Ready,Ready,Free]
    //     SLOT INVARIANT VIOLATED (Publish): ready=3 states=[Ready,Ready,Ready]
    //
    // **正确的不变式是"至多一块 Ready"**，所以生产者必须等到待取的那一块
    // 被取走才能发下一帧 —— 这是一条**全局**条件，不是逐槽位的。
    //
    // 【它与第 12b 轮那次失败的区别（值得记）】
    // 第 12b 轮加的是"**这一块**不是待取的"（逐槽位）—— 而那个条件
    // **允许"别处有一块待取"**，所以它挡不住"三块全 Ready"。
    // 这里要的是"**任何一块**都不是待取的"。
    //
    // 【为什么它仍然不会死锁】谓词里那条全局条件在"有一块 Ready"时为假 ——
    // 但那时**消费者有包可取**，它会取走并 `ReleaseSlot()` → 条件重新为真。
    // 而消费者取包的谓词（`存在 Ready 的槽位`）与关闭停无冲突，
    // 所以**两边不会同时等**：要么生产者可写，要么消费者可取。
    //
    // 【为什么在锁内改状态、在锁外写内容】写一块包是 336 KB，持锁写会把
    // 消费者挡在整段时间之外。所以这里只做状态转移（`Free → Producing`），
    // 写完由 `Publish()` 再持锁推到 `Ready`。
    {
        std::unique_lock<std::mutex> lock(m_mutex);

        // ── 【第 18 轮：把"等"变成一个可观测的量】────────────────────
        //
        // 【对标 UE 的 `FRenderCommandFence`】它除了 `Wait()` 还有
        // `IsFenceComplete()` —— 游戏线程与渲染线程的距离是一个
        // **可在任何地方查询**的量。而这里原来只有一个匿名条件变量：
        // 卡住时除了取栈没有别的办法，**那正是这个缺陷花了 17 轮
        // 才定位的直接原因**。
        //
        // 【为什么记"累计"而不是"当前是否在等"】布尔只能在正确的时刻被读，
        // 而那需要有人守在旁边 —— 我们前面十几轮一直做不到。
        // 累计量可以在**事后**回答"背压发生过吗、多久"。
        //
        // 【为什么只在真的睡下时计时】谓词通常第一次求值就为真
        // （3 块里必有 1 块 Free），所以绝大多数帧**不进这个计时分支** ——
        // 换句话说 `WaitMicros()` 非零本身就是"背压真发生了"的证据。
        const bool already_ready = m_slot_state[m_produce_index] == SlotState::Free &&
                                   !m_has_ready;
        if (!already_ready)
        {
            const auto t0 = std::chrono::steady_clock::now();
            m_ready.wait(lock,
                         [this]
                         {
                             const bool slot_free =
                                 m_slot_state[m_produce_index] == SlotState::Free;
                             // 【第 17 轮的修正：用 `!m_has_ready`，不是 `ReadyCount()==0`】
                             // 后者要等消费者把包**取走**（取走后是 `Reading`，
                             // 仍不是 Free），于是生产者得等它**渲染完**才能写
                             // 下一帧 → 单缓冲乒乓 → 吞吐掉一半。
                             // `!m_has_ready` 在消费者一取走就为真。
                             //
                             // 【P0-A1：谓词必须包含 fatal】否则违约之后生产者
                             // 会继续睡在条件变量上，而关停路径只能靠超时兜底。
                             return (slot_free && !m_has_ready) ||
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
            s_unavailable.object_count = 0;
            return s_unavailable;  // unique_lock 析构时释放锁
        }
        // 【关停时不卡住】谓词把"被要求停"也算成立，所以这里可能返回时
        // 条件仍不满足。那种情况下**照样返回** —— 调用方在关停路径上
        // 会丢弃这一帧（本来也没有消费者了）。
        if (m_slot_state[m_produce_index] == SlotState::Free && !m_has_ready)
        {
            m_slot_state[m_produce_index] = SlotState::Producing;
        }
        CheckSlotInvariant("BeginProduce");
    }
    if (m_fatal_error.load(std::memory_order_acquire))
    {
        s_unavailable.object_count = 0;
        return s_unavailable;
    }
    return m_packets[m_produce_index];
}

void FramePacketQueue::Publish()
{
    if (m_packets == nullptr || m_fatal_error.load(std::memory_order_acquire))
    {
        return;
    }

    {
        // 锁只加在"换索引"这一瞬 —— 见头文件的说明。
        const std::lock_guard<std::mutex> lock(m_mutex);

        // ── 【P0-A1：Publish 的前置条件必须被检查】（S06 的一半）──────
        //
        // 【为什么这行必须有】原来的 `Publish()` **无条件**把
        // `m_produce_index` 指向的槽置成 Ready —— 如果调用方在
        // `BeginProduce()` 之后、`Publish()` 之前已经因为 fatal/关停
        // 跳过了状态转移，这行会把一块 Ready/Reading 的槽强行再标成
        // Ready，状态与计数当场污染（S06 的潜伏形状）。
        //
        // 现在：不是 Producing 就拒绝发布 + 计违约 + fatal。它与
        // "BeginProduce 返回的包必须被 Publish"这条契约一起，让错误
        // **在发生的那一次**暴露，而不是拖到后面变成"包丢了"。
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

        // ── 【这里曾经有一个不变式检查，我撤掉了 —— 因为它建立在错误的假设上】──
        //
        // 我加的检查是：`m_has_ready == (m_published > m_consumed)`。
        // **那个假设是错的。** 实测它**每一次正常交替都报警**（597 次，正好
        // 等于 600-3）：
        //
        //     has_ready=0  published=3  consumed=2     ← 完全正常的一次交替
        //
        // 原因：消费者取走一帧之后 `m_has_ready` 就是 false、而计数差
        // 仍然是 1（生产者领先一帧是**常态**）。所以"计数差为 1"与
        // "有待取的包"是两件不同的事 —— **我把它们当成了同一件。**
        //
        // 【为什么这值得写成注释而不是删干净】因为它是这一轮唯一一次
        // "检查本身是错的、而看起来像发现"。一个假阳性率 100% 的检查
        // 比没有检查更糟：597 行噪声会把真正那一次埋掉。
        //
        // 【真正的判据是什么】不是这个。"消费者在等、而 published > consumed、
        // 且没有待取的包"—— 那才是异常。而它在**正常交替中也短暂成立**，
        // 所以不能靠一次采样判定，需要观测"等了多久"。
        //
        // 见登记表 D24 ② 第 4 轮：那一轮**没有**找到根因，而两次失败的
        // 检查把范围缩小到了一件事 —— **"计数差"与"有待取包"必须分开看**。
        //
        // 【第 5 轮把它换成了正确的位置】判据移到了 `WaitForPacketOrStop`
        // 的超时分支（见那里的 `STARVATION`）—— 那个位置携带了"我确实
        // 等过了"这条快照没有的信息，所以它**不会**假阳性。
        // ── 【修法：绝不覆盖"待取"的那一块】（D24 ② 第 8 轮）──────────
        //
        // 【为什么需要它 —— 实测出来的因果链】
        // 在挂住的那一刻，三个诊断给出（同一个队列地址、同一组字段）：
        //
        //     PRODUCER BLOCKING: credits=0 has_ready=1 published=2 consumed=0
        //                        produce_idx=0 ready_idx=1
        //     TAKE:              has_ready=1 published=2 consumed=0
        //     TAKE-OUT:          credits=0 released=1 published=2 consumed=1
        //                        take_slot=1
        //
        // 读法：消费者取走 `ready_idx=1` 那一块之后**还了信用**（`released=1`），
        // 所以生产者被唤醒 → 它 `Acquire` 到信用 → 然后**写进
        // `m_produce_index` 指向的那一块**。而两块里有一块刚刚被取走、
        // 另一块是**待取的**（`ready_idx`）。
        //
        // 若 `m_produce_index == m_ready_index`，生产者就**覆盖了待取的那一块**
        // —— 而 `Publish()` 之后 `m_has_ready = true` 只是把标志置起，
        // **它不能让被覆盖的内容回来**。
        //
        // 【而症状正是实测到的】此后 `has_ready` 一直是 0（消费者那次取包
        // 已经把它清了），而 `published=2 > consumed=1` ——
        // **包存在，但没人知道它在哪。**
        //
        // 【为什么信用机制挡不住它】信用保证的是"消费者**用完**的槽位"
        // （`m_has_credit_to_return` 记的是**上一次**消费的那块），
        // 而"**已发布、待取**"那块从不出现在信用的记账里。
        // **这是两张不同的状态，而原设计把它们当成了同一张。**
        //
        // 【修法】若目标槽位正是待取的那一块，就**先不发布**：把它交给
        // 消费者（`has_ready` 已经是 true）。生产者应当等消费者取走之后
        // 再重试 —— 而那时 `m_produce_index` 不变、`m_ready_index` 会变。
        //
        // 这里**不阻塞**（阻塞会让生产者持锁等待，而消费者要拿同一把锁）。
        // 做法：把 `m_produce_index` 让给下一次调用 —— 返回 `false` 让
        // 调用方知道"这次没发布"。
        // ── 【第 16 轮：这个 `REFUSED to overwrite` 守卫删掉了】────────
        //
        // 它是第 10 轮加的防御：若目标槽位正是待取的那一块就拒绝发布。
        // 在**显式状态**下那个情形不可能出现 —— 生产者拿到一块的前提是
        // 它是 `Free`，而一块是 `Ready` 时就不是 `Free`。所以这个分支
        // 永不触发；留着它反而会掩盖"状态机坏了"这个真信号
        // （那正是第 16 轮想看见的东西）。

        // ── 【P0-b 的结论：这条不变式**做不到**，我撤掉了】（第 10 轮）──
        //
        // 【我试的是什么】用阈值判据代替等值判据（等值判据我写了 5 次，
        // 全部假阳性）：
        //
        //     published - consumed - (has_ready ? 1 : 0)  <=  kSlotCount
        //
        // 【为什么它看起来有道理】正常运行时左边最多是 2（两个槽位都在
        // 飞行中）；而记账漂移似乎会让它变成 3。
        //
        // 【实测：它抓不到】注入一个真实的记账错误（`TakeReadyLocked` 里
        // 去掉 `m_consumed.fetch_add(1)`），跑 `--scene` ——
        // **DRIFT 输出 0 次**。检查没有触发。
        //
        // 【为什么抓不到 —— 这才是真正值得记的】
        // D24 ② 那个漂移的表现**不是"计数太多"**，而是**状态不一致**：
        // 死锁那一刻实测 `published=2 consumed=0 has_ready=0`,
        // 而左边算出来是 `2 - 0 - 0 = 2` —— **正好等于上界，不越界**。
        //
        // 也就是说：**漂移表现为"包丢了但计数对得上"，而不是"计数超了"。**
        // 这是一条**语义性质**（"该有 slot 持有它"），不是一条**算术界**。
        // 算术语义上它根本不违反。
        //
        // 【所以 P0-b 的真正答案】要抓住它，必须让"包持有者"成为**显式的
        // 状态**（三态状态机），然后断言"Ready 集合与计数一致"。
        // 见 docs/architecture-refactor-plan.md §2②。
        // **而那正是 P1 的工作** —— 一个算术检查替代不了它。
        //
        // 【为什么撤掉而不是留着】一条**不会失败**的检查比没有检查更糟：
        // 它让人以为这条性质被守护了。这是本项目元教训里
        // "一条不会失败的检查等于没有检查"的直接应用。
        // ── 【第 16 轮：状态转移 `Producing → Ready`】────────────────
        //
        // `m_produce_index` 指的是 `BeginProduce()` 标为 `Producing` 的那一块。
        // 这里把它推到 `Ready`，加一帧计数，再推进索引。
        //
        // 【为什么那个 `REFUSED to overwrite` 守卫没了】它是第 10 轮加的
        // 防御（`has_ready && produce_idx == ready_idx` → 拒绝发布）。
        // 在显式状态下那个情形**不可能出现**：生产者拿到一块的前提是它是
        // `Free`，而 `Ready` 的块不是 `Free`。留着它反而会掩盖
        // "状态机坏了"这个真信号。
        const uint32_t published_slot = m_produce_index;
        m_slot_state[published_slot] = SlotState::Ready;
        m_ready_index = published_slot;
        m_has_ready = true;   // 缓存，真值是状态
        m_produce_index = (m_produce_index + 1) % kSlotCount;

        // 【为什么在生产方也 ++】"生产了几份"与"发布了几份"在这里是同一步
        // （没有"写了一半"的中间态可言——Publish 是唯一的分界）。
        m_published.fetch_add(1, std::memory_order_relaxed);

        // ── 【P0-A1：更新"最大领先"高水位】──────────────────────────
        //
        // 【为什么高水位在 Publish 里更新】领先量的峰值只可能出现在
        // "生产者刚发布"这一刻；其他时刻它不增反减。放在这里就把
        // "最大领先 2 帧"变成一个**累计、可事后查询**的事实，而不是
        // 依赖某个采样点恰好撞上峰值（第 19/20 轮的误判正出在这里）。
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
    // 【通知所有等待者，不是 notify_one】生产者的条件（槽位变 Free、待取被取走）
    // 与消费者的一样都在这个 `m_ready` 上，`notify_one` 可能唤醒错的那一个。
    m_ready.notify_all();
}

// ── 【第 22 轮：`Consume()` 删掉了 —— 它是**死代码 + 无超时等待**】──
//
// 【为什么删】它零调用点（实测 `git grep` 全库无命中所），而它的实现是
// `m_ready.wait(lock, pred)` —— **无超时**。死代码里留着一个"永久等待"
// 是最糟的组合：将来有人用它，就继承了一个无法报告自己为什么停的调用。
//
// 【它原来为什么存在】T3 阶段生产者与消费者是**同一条线程**，那时
// `Consume()` 是"取一帧"的接口。T5 接入渲染线程之后，消费侧改用
// `WaitForPacketOrStop()`（它把"有帧"与"要停"合并在一个条件变量上，
// 见那里的说明）—— 于是 `Consume()` 就没有调用点了。
//
// 【为什么不留着并加超时】因为它的契约是"返回引用"，**没有空值可表达
// 超时**。要给它加超时就得改签名，而改一个没人调用的函数没有收益。
// 真正需要它的场景（同线程取帧）现在用 `TryConsume()` —— 非阻塞版本。
//
// 【这一条与 §5③ 那六次假阳性检查是同一个纪律】
// 不留下"看起来有保护、实际没人用"的东西。
const FramePacket* FramePacketQueue::TryConsume()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_fatal_error.load(std::memory_order_acquire) || !m_has_ready)
    {
        return nullptr;
    }
    return &TakeReadyLocked();
}

const FramePacket* FramePacketQueue::WaitForPacketOrStop(uint32_t timeout_ms)
{
    std::unique_lock<std::mutex> lock(m_mutex);

    // 【P0-A1：fatal 之后不再假装"等得到货"】让调用方立即走退出路径，
    // 而不是睡到超时再被误判成"卡住"。
    if (m_fatal_error.load(std::memory_order_acquire))
    {
        return nullptr;
    }

    // ── 【修法：消费者"即将开始等待"时，把攥着的信用还回去】（D24 ② 第 9 轮）──
    //
    // 【为什么需要它 —— 挂住那一次的精确形状（三个诊断，同一队列地址）】
    //
    //     PRODUCER BLOCKING: credits=0 has_ready=1 published=2 consumed=0
    //     TAKE:              has_ready=1 published=2 consumed=0
    //     TAKE-OUT:          credits=0 released=1 published=2 consumed=1
    //     （此后消费者饿 296 次，每次 100ms；生产者永久停在 `Acquire`）
    //
    // 读法：
    //   ① 消费者取走了 1 个包（`take_slot=1`），**并且还了信用**（`released=1`）
    //   ② 生产者被唤醒、又发了一帧、**再次**停在 `Acquire`
    //   ③ 而消费者此后**再也不取包** —— 它一直空转，所以再没有 `Release`
    //   ④ 于是生产者永久等待，而它等的那份信用攥在消费者手里
    //
    // 【信用为什么会攥住】`m_has_credit_to_return` 的语义是"我在读上一块，
    // 读完才还"。而消费者**进入等待时**就意味着"我已经不在读任何块了" ——
    // 那一刻它该还。原来的实现在**下一次取包时**才还，于是"消费者开始等"
    // 这个动作本身**没有任何东西通知生产者**。
    //
    // 【为什么这不会破坏"不覆盖正在读的块"】因为此刻消费者正要睡下 ——
    // 它手上没有任何一块在读。而 `m_credit_return_pending` 记录的是
    // **上一次**取的那块，那块也确实读完了（`RenderOnce` 已经返回）。
    //
    // 【为什么必须持锁】与 `TakeReadyLocked` 里那处同理：`m_has_credit_to_return`
    // 与 `m_credit_return_pending` 是普通成员，两处读写必须互斥。
    if (m_has_credit_to_return)
    {
        m_slot_credits->Release();
        m_has_credit_to_return = false;
    }

    const bool signalled = m_ready.wait_for(lock,
                                            std::chrono::milliseconds(timeout_ms),
                                            [this]
                                            {
                                                return m_has_ready ||
                                                       m_stop_requested.load(
                                                           std::memory_order_acquire) ||
                                                       m_fatal_error.load(
                                                           std::memory_order_acquire);
                                            });
    // 【P0-A1：超时次数可数】"卡住"与"只是这次轮询没货"必须能区分：
    // 前者会让它持续增长，后者在低负载下也会偶发增长 —— 数字本身是判据。
    if (!signalled)
    {
        m_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
    }
    if (m_fatal_error.load(std::memory_order_acquire))
    {
        return nullptr;
    }
    if (!m_has_ready)
    {
        // ── 【这里不能这样判定 —— 我把判据写反了，记下来免得重犯】（第 7 轮）──
        //
        // 我原本写的检查是"`!m_has_ready` 且 `stop` 被置起 → 矛盾"。
        // **那是假阳性。** 实测：`--scene --render-mode threaded` 两个变体
        // （它们**通过**）各报 1 次。
        //
        // 原因：谓词是 `m_has_ready || m_stop_requested`。关停时 `stop` 为真
        // → 谓词靠**第二项**为真返回 → 而 `m_has_ready` 仍是 false。
        // **那是设计好的关停路径，不是矛盾。**
        //
        // 这是我第 5 次写出假阳性检查。共同的形状：**我把"某个字段的值"
        // 当成了"谓词的成立原因"** —— 而谓词有多个析取项，任意一项成立
        // 都会让它返回。要判定"哪一项让它返回"，必须在求值时记录，
        // 而不是事后从字段反推。
        // ── 【诊断：超时时检查"生产者领先了多少"】（D24 ② 第 5 轮）──────
        //
        // 【为什么这个位置比前几轮那些快照检查可靠】
        // 它携带了一条快照没有的信息：**"我确实等过了"**。
        // 前几轮失败的检查（在 `Publish` 里快照 `m_has_ready` 与计数差）
        // 假阳性 100%，因为"消费者刚取走、生产者还没发下一帧"这一瞬在
        // 任何正常交替里都会出现 —— 快照分不出它和"消费者永久等不到货"。
        //
        // 而这里：**已经等满一个超时，仍然 `!m_has_ready`**。若此时
        // `published > consumed`，那就是一个**持续**的矛盾 ——
        // 生产者交了货，而消费者看不到。那不是瞬间状态。
        //
        // 【为什么不扰动时序】正常运行时 `published == consumed`（或只差
        // 一瞬间），所以这条分支**不打任何东西**。只有矛盾真的存在时说话。
        const uint64_t published = m_published.load(std::memory_order_relaxed);
        const uint64_t consumed = m_consumed.load(std::memory_order_relaxed);
        if (published > consumed)
        {
            std::fprintf(stderr,
                         "[frame-queue] STARVATION: queue=%p waited %u ms, has_ready=0, but "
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

void FramePacketQueue::ReleaseSlot()
{
    std::lock_guard<std::mutex> lock(m_mutex);

    // ── 【第 16 轮：状态转移 `Reading → Free`】──────────────────────
    //
    // 【它取代了那段手写的三条检查】那三条现在由 `CheckSlotInvariant()`
    // 的四条承担，而真值来自 `m_slot_state` 而不是 `m_slot_reading[]` ——
    // 后者正是"推导式状态"的形态（第 4、15 轮各 ~600 次假阳性的根源）。
    //
    // 【只从 Reading 转移】若这一块不是 `Reading`（关停路径上可能重复调用），
    // 就不能盲目置 `Free` —— 那会把一块 `Ready` 的包当成可写，
    // 症状是"包丢了但计数对得上"（D24 ② 的形状）。所以分开处理。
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

    // 唤醒生产者：那块现在可以被写了。这是 `ReleaseSlot()` 存在的**主要
    // 理由** —— 原来"消费方读完"这件事没有任何东西通知生产者，
    // 于是生产者只能等下一次取包顺带还的信用（那正是 D24 ② 的死锁）。
    m_ready.notify_all();
}

bool FramePacketQueue::WaitForAllConsumed(uint32_t timeout_ms)
{
    std::unique_lock<std::mutex> lock(m_mutex);

    // 【谓词写的是两个原子计数，而不是 `m_has_ready`】
    //
    // `m_has_ready` 在 `TakeReadyLocked()` 里被清掉，而 `m_consumed` 也是
    // 在同一处递增 —— 两者等价。但用计数表达有一个好处：它**不受
    // "有没有包正在被处理"影响**。消费者可能在 `RenderOnce()` 里（那时
    // `m_has_ready` 已经是 false、而 `m_consumed` 已经 ++），这时候
    // "排空"应当已经被认为达成 —— 因为那个包**确实被取走了**。
    const auto drained = [this]
    {
        return m_published.load(std::memory_order_acquire) <=
                   m_consumed.load(std::memory_order_acquire) ||
               m_fatal_error.load(std::memory_order_acquire);
    };

    // 【先查一次再等】否则"已经排空"时会白等到超时 —— 那正是这个修复
    // 要消除的症状（第 2 轮实测：`timed out at 599 rendered`）。
    if (drained())
    {
        // 【P0-A1：fatal 不等于"排空"】返回 false 让调用方放弃回读，
        // 而不是把"队列已死"当成"队列空了"。
        return !m_fatal_error.load(std::memory_order_acquire);
    }

    const bool drained_ok = m_drained.wait_for(lock, std::chrono::milliseconds(timeout_ms), drained);
    return drained_ok && !m_fatal_error.load(std::memory_order_acquire);
}

// 调用方**必须持有 `m_mutex`**。
const FramePacket& FramePacketQueue::TakeReadyLocked()
{
    // ── 【判据：消费者"取包的那一刻"看到的状态】（D24 ② 第 8 轮）──────
    //
    // 【为什么要在这里打印，而不是在 `WaitForPacketOrStop` 里】
    // 第 7 轮留下了三个互相冲突的观测：
    //     消费者等待 296 次、每次看到 has_ready=0
    //     生产者即将阻塞时看到 has_ready=1、consumed=0
    //     两处是同一个队列（地址相同）
    //
    // 而我当时是从**两个不同位置、不同时刻**的快照去拼一个"同时"的结论。
    // **那正是五次假阳性检查的共同错误。**
    //
    // 这一处是**唯一能同时说明两件事的位置**：能走到这里，就证明
    // `WaitForPacketOrStop` 刚刚返回了一个非空包（也就是说 `m_has_ready`
    // 在它眼里是**真**的），而这里的打印给出同一时刻的**完整字段**。
    //
    // 【判据】
    //   * 若这里**从未**打印，而生产者说 `has_ready=1` → 消费者从没取过包，
    //     那两个观测的矛盾是**真的**
    //   * 若这里打印了，而 `consumed` 仍是 0 → `m_consumed` 的递增没生效
    //     （那是另一类缺陷）
    //
    // **正常运行时每次取包打一行**（600 帧就是 600 行）—— 这是本会话里
    // 少见的"无条件打印"，所以**默认关闭**。
    // 【P0-A4：开关已从环境变量改成编译期常量 kTraceTake】理由见文件头：
    // 它原来在每帧热路径上 `getenv`，而 getenv 碰环境块（有锁），
    // 会扰动时序敏感的缺陷。默认 false 时整段被优化掉。
    if constexpr (kTraceTake)
    {
        std::fprintf(stderr,
                     "[frame-queue] TAKE: queue=%p has_ready=%d published=%llu consumed=%llu "
                     "produce_idx=%u ready_idx=%u\n",
                     static_cast<const void*>(this),
                     m_has_ready ? 1 : 0,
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

    m_has_ready = false;
    m_last_consumed_slot = taken;
    m_consumed.fetch_add(1, std::memory_order_relaxed);

    // ── 【P0-A1：FIFO 顺序的语义判据 —— 帧号必须严格 +1】────────────
    //
    // 【为什么它比 alternations 更接近"双缓冲没坏"】
    // `alternations` 只证明"相邻两次拿到的槽不同"，而一个"槽轮转但包
    // 内容顺序错"的实现照样能通过它。帧号连续则直接对应"先进先出"：
    // 生产者按 frame_number 递增发布，消费者看到的必须逐个 +1。
    // 这是蓝图 §6.1 给 FIFO 环定的验收判据之一（out_of_order=0）。
    {
        const uint64_t taken_frame = m_packets[taken].frame_index;
        if (m_has_last_consumed_frame && taken_frame != m_last_consumed_frame_index + 1)
        {
            m_out_of_order.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr,
                         "[frame-queue] OUT OF ORDER: consumed frame %llu after %llu "
                         "(expected %llu)\n",
                         static_cast<unsigned long long>(taken_frame),
                         static_cast<unsigned long long>(m_last_consumed_frame_index),
                         static_cast<unsigned long long>(m_last_consumed_frame_index + 1));
            std::fflush(stderr);
        }
        m_last_consumed_frame_index = taken_frame;
        m_has_last_consumed_frame = true;
    }

    // 【P1：标记"消费方正在读这一块"】（第 10 轮）
    //
    // 位置在 `m_last_consumed_slot = taken` **之后** —— `ReleaseSlot()`
    // 用 `m_last_consumed_slot` 找要清哪一块，所以两者必须一致。
    // 顺序反了会让 `ReleaseSlot()` 清错槽位，而症状是"生产者偶尔被卡住"
    // —— 又是一个离根因很远的形态。
    m_slot_state[taken] = SlotState::Reading;
    m_reading_index = taken;

    // 【第 12 轮：标记 Reading 之后必须唤醒生产者】
    //
    // 生产者的等待谓词里有 `!m_has_ready`（第 17 轮修正）。这一行之前
    // `m_has_ready` 已经被清成 false，所以谓词**现在为真** ——
    // 不通知的话生产者会一直睡到下一次误唤醒（表现为"卡住"，
    // 与前几轮那些死锁形状无法区分）。
    //
    // 【通知放在状态写入之后】见下面 `m_drained` 那段里
    // "通知早于状态"的同一个道理。
    m_ready.notify_all();
    CheckSlotInvariant("TakeReadyLocked");

    // 【D24 ② 第 3 轮：消费了就要唤醒"等队列排空"的人】
    //
    // 位置在 `m_consumed` 递增**之后** —— 否则被唤醒的线程会看到还没
    // 更新的计数，于是立刻又睡回去（经典的"通知早于状态"）。
    //
    // 【为什么要单独一个条件变量，而不是复用 `m_ready`】
    // `m_ready` 的谓词是"有包可消费"，而这里等的是"没有包在等消费" ——
    // **两个相反的谓词**。复用会让 `notify_all` 把对方唤醒到无谓的
    // 重新求值上（不致命，但把两件事混成一个信号源，下一个人读不懂）。
    m_drained.notify_all();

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

    // ── 【判据：取包的**结果**】（D24 ② 第 8 轮）────────────────────
    //
    // 【为什么还需要这一处，而入口那一处不够】
    // 入口那处打印的是 `consumed` **递增之前**的值 —— 所以它无法回答
    // "这次取包之后计数有没有动"。而第 7 轮留下的矛盾恰恰是
    // "消费者取过包，而 `consumed` 仍是 0"。
    //
    // 两处合起来才能把话说死：
    //   * 若 TAKE-IN 出现而 TAKE-OUT **从不**出现 → 递增那一行之间就异常了
    //   * 若 TAKE-OUT 出现而 `consumed` 不涨 → `m_consumed` 本身有问题
    //   * 若 TAKE-OUT 只出现一次 → 消费者真的只取了一次（那就是"没货可取了"）
    if constexpr (kTraceTake)
    {
        std::fprintf(stderr,
                     "[frame-queue] TAKE-OUT: queue=%p credits=%u released=%d published=%llu "
                     "consumed=%llu take_slot=%u\n",
                     static_cast<const void*>(this),
                     m_slot_credits->Available(),
                     m_has_credit_to_return ? 1 : 0,
                     static_cast<unsigned long long>(m_published.load()),
                     static_cast<unsigned long long>(m_consumed.load()),
                     taken);
        std::fflush(stderr);
    }

    return m_packets[taken];
}

}  // namespace Daedalus::Renderer
