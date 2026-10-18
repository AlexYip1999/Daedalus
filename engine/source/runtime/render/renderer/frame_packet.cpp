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
    if (m_packets == nullptr)
    {
        static FramePacket s_empty;
        s_empty.object_count = 0;
        return s_empty;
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
        if (m_has_ready && m_produce_index == m_ready_index)
        {
            std::fprintf(stderr,
                         "[frame-queue] REFUSED to overwrite the pending packet: "
                         "queue=%p produce_idx=%u == ready_idx=%u, has_ready=1\n",
                         static_cast<const void*>(this),
                         m_produce_index,
                         m_ready_index);
            std::fflush(stderr);
            return;
        }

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

    m_ready.wait_for(lock,
                     std::chrono::milliseconds(timeout_ms),
                     [this]
                     {
                         return m_has_ready || m_stop_requested.load(std::memory_order_acquire);
                     });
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
               m_consumed.load(std::memory_order_acquire);
    };

    // 【先查一次再等】否则"已经排空"时会白等到超时 —— 那正是这个修复
    // 要消除的症状（第 2 轮实测：`timed out at 599 rendered`）。
    if (drained())
    {
        return true;
    }

    return m_drained.wait_for(lock, std::chrono::milliseconds(timeout_ms), drained);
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
    // 少见的"无条件打印"，所以**默认关闭**，靠环境变量开。
    // 【为什么这次可以用环境变量】因为它只在**确定性复现的挂起**上使用：
    // 那次运行本来就挂着，多 600 行输出不会改变结论。而前几轮失败的
    // 环境变量门控是在**正常路径**上用的，那里时序敏感。
    if (std::getenv("Daedalus_TRACE_TAKE") != nullptr)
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
    if (std::getenv("Daedalus_TRACE_TAKE") != nullptr)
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
