//
// thread_probe.cpp —— `core/thread/` 的验收
//
// 【为什么它需要一个探针，而不是"用了没问题就行"】
//
// `ThisThreadId()` 的正确性有两条性质，而**两条都只能靠测量确认**：
//
//   1. 同一条线程上重复调用返回同一个值
//   2. **不同线程返回不同的值**
//
// 第 2 条是线程归属断言的全部依据 —— 如果两条线程拿到同一个 id，
// 断言会**静默失效**：它会在错误的线程上报告"一切正常"。
// 而这正是本项目反复吃亏的那一类（"检查在，但不会失败"）。
//
// 所以这里不是"跑一下看看崩不崩"，而是**数出不同的 id 有几个**。
//
// 【本文件刻意不碰任何同步原语】
// 它只起线程、join、读结果 —— 因为要验证的是线程原语本身，
// 引入另一套同步会让人在失败时分不清是哪一个坏了。
// `Join()` 自己就提供了所需的内存序（见下）。
//
#include "runtime/core/thread/thread.hpp"
#include "runtime/core/thread/thread_id.hpp"

#include <cstdint>
#include <cstdio>

namespace Daedalus::Render
{

namespace
{

bool Step(const char* what, bool ok)
{
    std::fprintf(stderr, "[thread-probe] %-56s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 【为什么起两条子线程，而不是一条】
// 一条只能证明"子线程 != 主线程"。两条才能证明"两条子线程之间也不同" ——
// 而后面这一条才是"每条线程唯一"的真正内容。
// 只测一条的话，一个"主线程返回 A、其它线程一律返回 B"的错误实现也能通过。
constexpr int kChildCount = 2;

}  // namespace

int RunThreadProbe()
{
    std::fprintf(stderr, "\n=== thread primitive probe ===\n");
    bool ok = true;

    // ── ① 同一条线程上稳定 ───────────────────────────────────────
    const Daedalus::ThreadId main_a = Daedalus::ThisThreadId();
    const Daedalus::ThreadId main_b = Daedalus::ThisThreadId();

    // 【为什么这条断言有意义而不是恒真】
    // 它排除"每次调用返回一个新鲜值"这种实现（例如把计数器自增写在了
    // 取值路径上，而不是缓存进 thread_local）。那种实现会让归属断言
    // **永远不相等** —— 症状与"永远相等"相反，但同样是坏的。
    ok = Step("ThisThreadId() is stable within one thread", main_a == main_b) && ok;
    ok = Step("main thread id is not the reserved invalid value",
              main_a != Daedalus::kInvalidThreadId) &&
         ok;

    // ── ② 不同线程上不同 ─────────────────────────────────────────
    Daedalus::ThreadId child_ids[kChildCount] = {};

    Daedalus::Thread child[kChildCount];
    for (int i = 0; i < kChildCount; ++i)
    {
        const bool started =
            child[i].Start("DaedalusThreadProbe",
                           [&child_ids, i]()
                           {
                               // 线程自己登记自己的 id —— 见 thread.hpp 文件头
                               // 关于"为什么 Thread 没有 Id()"的完整说明。
                               child_ids[i] = Daedalus::ThisThreadId();
                           });
        if (!started)
        {
            std::fprintf(stderr, "[thread-probe] failed to start child thread %d\n", i);
            ok = false;
        }
    }

    // 【这里为什么可以直接读 child_ids】
    //
    // `Join()` 建立 happens-before：子线程里对 child_ids 的写，
    // 在 join 返回之后对本线程可见。所以既不需要原子，也不需要自旋等待 ——
    // 而"不需要"是有意的：**同步越少，出错时越容易定位**。
    //
    // 顺带这也是"这条断言不可能因为时序而偶发失败"的保证：
    // join 之前不读，join 之后写一定已完成。
    for (int i = 0; i < kChildCount; ++i)
    {
        child[i].Join();
    }

    bool all_distinct = true;
    for (int i = 0; i < kChildCount; ++i)
    {
        if (child_ids[i] == Daedalus::kInvalidThreadId)
        {
            all_distinct = false;
        }
        if (child_ids[i] == main_a)
        {
            all_distinct = false;
        }
        for (int j = i + 1; j < kChildCount; ++j)
        {
            if (child_ids[i] == child_ids[j])
            {
                all_distinct = false;
            }
        }
    }

    // 【这一条同时证明了"线程真的跑过"】
    // id 是子线程自己写进去的，所以它非零就说明线程体执行过。
    // 把这条推理写下来，是因为不写的话每个读的人都要自己推一遍。
    ok = Step("both child threads ran and registered a non-invalid id",
              child_ids[0] != Daedalus::kInvalidThreadId &&
                  child_ids[1] != Daedalus::kInvalidThreadId) &&
         ok;
    ok = Step("all thread ids are distinct (main + 2 children)", all_distinct) && ok;

    std::fprintf(stderr,
                 "[thread-probe] ids: main=%u child0=%u child1=%u\n",
                 static_cast<unsigned>(main_a),
                 static_cast<unsigned>(child_ids[0]),
                 static_cast<unsigned>(child_ids[1]));

    std::fprintf(stderr, "\n=== thread probe %s ===\n", ok ? "DONE" : "FAILED");
    return ok ? 0 : 1;
}

}  // namespace Daedalus::Render
