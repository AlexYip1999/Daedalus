#pragma once
//
// core/thread/thread.hpp —— 起一条有名字的线程
//
// 【它只做一件事，而且只做这一件】
//
// 起一条线程、给它一个名字（调试器里能看到）、join 它。
//
// **它不是一个 worker 池，也不打算变成 worker 池。** 见
// `docs/render-thread-design.md` §5.0b：worker 池的设计参数（几条线程、
// 任务粒度、要不要工作窃取）**全部取决于消费者**，而现在没有消费者。
// 现在建它等于写一个没有生产者的队列。
//
// 这个类型的唯一当前消费者是**渲染线程** —— 一条专职线程，与 worker 池
// 只共享 CPU，不是从池里借的（UE 也是这么分的：`FRunnableThread` vs Task Graph）。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么值得单独抽出来，而不是直接 std::thread】
//
// 三个理由，按重要性排：
//
//   1. **命名。** 调试器里一条叫 "DaedalusRenderThread" 的线程和一条叫
//      "msvcp140.dll!thread_start<...>" 的线程，排查体验完全不同。
//      而"给线程命名"不是可移植的标准功能 —— 平台细节收在这里。
//
//   2. **它需要一个 id。** 线程归属断言要知道"我在哪条线程上"。
//      那个 id 必须与 `ThisThreadId()` 是同一套编号，否则断言会静默失效。
//      收在一个类型里，这件事只有一处实现。
//
//   3. **将来加 worker 池时，"线程"这个原语已经在了。**
//      池是"管理 N 个 Thread"，不是重新发明线程。
// ─────────────────────────────────────────────────────────────────────
//
// 【这个类型**故意没有** `Id()` —— 那是一次被撤销的设计】
//
// 我最初给它加了 `ThreadId Id() const` + `bool Start(name, function<ThreadId()>)`，
// 让线程体把自己的 id 返回给 `Start()` 存下来。看起来很整齐，但它是错的：
//
//   子线程写 `m_id`、主线程在 `Start()` 返回后读 `m_id` ——
//   **两者之间没有任何同步关系**。子线程可能还没被调度，主线程就读了。
//   要修就得引入原子或条件变量，为了一个只在启动时确定一次的值。
//
// 更关键的是：**这个接口本来就不需要。** 消费者要的是"渲染线程的 id 是多少"，
// 而那个值在线程入口里调一次 `ThisThreadId()` 就拿到了 —— 而且那**天然发生在
// 就绪 fence 之前**，所以主线程在 fence 之后读到它时，同步由 fence 保证。
//
// 于是正确的用法是把 id 交给一个比 Thread 活得更久的容器：
//
// ```cpp
// RenderThreadOwner owner;                 // 活过 Thread
// Thread t;
// t.Start("DaedalusRenderThread", [&owner]
// {
//     owner.id = ThisThreadId();           // 线程自己登记
//     owner.fence.SignalReady();           // 然后才报告"就绪"
//     RenderLoop(owner);
// });
// owner.fence.WaitReady();                 // 主线程：此后 owner.id 是有效的
// ```
//
// 这也是 UE 的形状：`FRenderingThread` 自己把 `TaskGraphBoundSyncEvent`
// 触发掉，主线程再去 Wait。
#include "runtime/core/thread/thread_id.hpp"

#include <functional>
#include <string>
#include <thread>

namespace Daedalus
{

class Thread
{
public:
    Thread() = default;
    ~Thread();

    // 不可拷贝：它拥有一个线程的 join 责任。
    // 复制之后两个对象都会去 join —— 那是未定义行为。
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;

    using Entry = std::function<void()>;

    // 起线程。
    //
    // 【名字的用途】只用于调试器与诊断输出，不参与任何逻辑判断。
    // 空名字合法（会显示成 "<unnamed>"），但强烈建议给一个 —— 见理由 1。
    //
    // 【entry 不得抛异常】线程函数抛出且未被捕获会让进程直接终止
    // （`std::terminate`）。这里不替调用方捕获 —— 那是调用方的责任，
    // 而且捕获了也无处报告。真要在里面报错，用 stderr。
    //
    // 【返回值】false 表示线程没起来（起线程可能失败，例如资源耗尽）。
    // **不要忽略它** —— 启动失败与"线程启动但立刻结束"看起来一样，
    // 而后者会让基于它做的归属断言全部失效。
    bool Start(const char* name, Entry entry);

    // 等它结束。未启动或已 join 过时是安全的空操作。
    void Join();

    bool IsRunning() const
    {
        return m_thread.joinable();
    }

    // 【为什么名字有自己的 getter，但没有 id 的】名字在 `Start()` 里就确定了，
    // 读它没有竞争；id 是线程自己领的，见文件头的说明。
    const char* Name() const
    {
        return m_name.c_str();
    }

private:
    // 给线程命名。平台细节，失败不致命（只是调试器里看不到名字）。
    static void NameCurrentThread(const std::string& name);

    std::thread m_thread;
    // 【为什么名字存一份】线程名是"给调试器看的"，平台 API 各有各的写法；
    // 我们自己也留一份，这样诊断输出不必依赖平台能否读回线程名
    // （Windows 的 GetThreadDescription 有，别的平台不一定）。
    std::string m_name;
};

}  // namespace Daedalus
