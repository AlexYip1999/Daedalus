#pragma once
//
// core/thread/thread_affinity.hpp —— "这次调用允许落在哪条线程上"
//
// 【为什么它住在 core/】
// 与 thread_id.hpp 同源：**两个后端要用同一条判据**。放在渲染层会让
// `rhi/d3d12/` 反过来依赖渲染层 —— 依赖方向反了。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么表达"允许集合"，而不是"某一条固定线程"】
//
// 这一条是从 UE 的源码里改过来的结论，不是风格偏好。
// 见 docs/render-thread-design.md §2.3：
//
//   RHIResources.cpp:86     check(IsInRenderingThread());
//   D3D12Buffer.cpp:71      if (!IsInRHIThread() && !IsInRenderingThread())
//
// 第二条是关键：资源上传**允许两条线程中的任一条**，因为 UE 有
// "有没有专职 RHI 线程"两种配置。也就是说它断言的不是"唯一线程"，
// 而是**一个随配置变化的允许集合**。
//
// 写死任意一条线程，都会让另一种配置下的全部调用变成误报 ——
// 而"全部误报"和"全部漏报"一样没用，因为它不再携带信息。
// ─────────────────────────────────────────────────────────────────────
//
// 【"所有者是谁"由调用方持有，本文件只负责比较与报告】
//
// 因为所有者随模式变化，而**两种模式下的规则其实是同一条**：
//
//     Threaded   渲染线程建好设备  ->  所有者 = 渲染线程（T5）
//     Immediate  主线程建好设备    ->  所有者 = 主线程
//
// 一句话：**设备由谁创建，就归谁。** 于是这里不需要知道模式 ——
// 模式只决定"是谁调用了 Device::Create"。
//
// 这也是为什么 owner 是**参数**而不是本文件里的一个全局变量：
// 全局会让"两个设备"这种形状无法表达，而我们付出的代价只是多传一个整数。
//
// ─────────────────────────────────────────────────────────────────────
// 【Debug-only，Release 下整个分支被消掉】
//
// UE 的 check() 在 Shipping 被整体裁掉，我们做同样的选择，
// 但要说清代价：**Release 下这些断言不存在**，越界调用不报错，
// 只会表现成随机的画面错误或数据竞争。
//
// 这是刻意的取舍 —— 归属检查是"开发期指出哪些调用点需要搬"的手段，
// 不是运行期的安全网。它的价值集中在 T4/T5 前后：
// 一旦渲染线程起来，它会**立刻点名**哪些调用点还留在主线程上。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/core/thread/thread_id.hpp"

#include <cstdint>

namespace Daedalus
{

// 一次调用的线程归属约束。
//
// 【为什么现在只有两项】
// 第三项（UE 那种 `RenderOrRHI`，用于"将来加了并行录制后允许集合会扩大"）
// 要等到真的引入 RHI 线程才有意义。现在加它就是一个**没有生产者的枚举值** ——
// 与 render-thread-design.md §5.0b 否掉 worker 池是同一条理由。
enum class ThreadAffinity : uint8_t
{
    // 只读查询、无状态、或只是入队：任意线程。
    //
    // 【它存在的意义不是"放行"，而是让分类是**完备**的】
    // 有了它，"这个入口被检查过且判定为任意线程"与"这个入口还没被
    // 检查过"才是两件不同的事。少了它，未检查的入口会看起来像已检查的。
    Any = 0,

    // 触碰设备状态或帧状态：必须是设备的所有者线程。
    RenderOwner,

    // ── 【2026-10 加的第三项，D09 逼出来的】（D09）──────────────────
    //
    // 触碰设备，但**在渲染已经停下之后是安全的**：所有者的线程身份不再是
    // 判据，因为已经没有在飞的工作了。
    //
    // 【为什么必须有它，而不是"要么 RenderOwner 要么 Any"】
    // 关停路径上归属线程**已经退出**，所以给这些入口加 `RenderOwner`
    // 会立刻失败。时序（`EngineRenderContext::Shutdown`）：
    //
    //     630  StopRenderThread()        ← 归属线程在这里退出
    //     ...
    //     671  m_device->DestroySwapChain(...)   ← 主线程
    //     672  RHI::Device::Destroy(m_device)    ← 主线程
    //
    // 而这两步**必须**在停线程之后（线程还活着时销毁设备资源，Vulkan 侧
    // 没有退役队列兜底 —— 那是 UAF）。所以"主线程在归属线程退出后销毁设备"
    // 不是缺陷，是正确顺序。
    //
    // 【用它标了哪些入口】`Destroy*` / `DestroySwapChain` /
    // `MapBuffer` / `UnmapBuffer` / `WaitIdle` —— 都满足"要么在所有者线程上，
    // 要么在它停下之后"。
    //
    // 【它标不了什么】`BeginFrame` / `EndFrame` / `GetCommandList` /
    // `GetCurrentBackBuffer` / 全部录制操作 —— 那些**在帧内有意义**，
    // 停线程之后调用它们是逻辑错误，不是"安全"。它们保持 `RenderOwner`。
    RenderOwnerOrStopped,
};

// 判据 + 报告。返回 true = 允许继续。
//
// 【为什么位置信息是参数，而不是在函数里取】
// 因为报告要指向**调用点**，而调用点只有调用方知道。这与
// `Daedalus_CMD_WHERE()` 是同一个目的：让报错同时给出"现象"与"位置"。
//
// 【为什么 file/line 不会带来 Release 成本】
// 它们是编译期常量。Debug 下只在失败路径上被格式化，Release 下整个函数
// 退化成 `return true`，连带调用点的 `if (!...)` 一起被消掉。
// 【`render_stopped` 为什么是参数】因为"渲染停了没"是**设备**的状态，
// 而本函数只有 `affinity` 与 `owner` 两个输入。让后端多传一个 bool，
// 比在这里猜一个更诚实。它只在 `RenderOwnerOrStopped` 那一档被读。
bool CheckThreadAffinity(ThreadAffinity affinity,
                         ThreadId owner,
                         bool render_stopped,
                         const char* what,
                         const char* file,
                         int line);

#if defined(_DEBUG)

// ── 归属检查**拒绝**过多少次（本进程内累计）────────────────────────
//
// 【为什么需要它：因为"检查不漏"这件事必须可数】
//
// 归属检查收在两个后端各自的录制守卫里，于是它自动覆盖 16 个操作。
// 但"自动覆盖"是一句**推理**，不是一次观测 —— 只要有一个操作没走
// 那个守卫（比如新加的第 17 个忘了），它就会静默地不受保护。
//
// 有了这个计数，探针可以从另一条线程对着 16 个操作各调一次，然后断言
// 计数**恰好等于 16**。漏掉任何一个，数字就对不上。
//
// 这与 `engine/cmake/README.md` 里"录制状态守卫覆盖度"那一行是同一个手法，
// 而那一行至今标着"探针版本尚未写" —— 这个计数器把缺口补上了。
uint32_t GetThreadAffinityRefusalCount();
void ResetThreadAffinityRefusalCount();

#endif  // _DEBUG

// 上面那个函数在 Release 下的替身。
//
// 【为什么用宏而不是给 CheckThreadAffinity 写两套实现】
// 因为 inline 函数**仍会求值它的实参**。`m_device->GetRenderOwner()`
// 虽然只是个成员读取，但"Release 下零成本"这句话就不精确了。
// 宏在 Release 下**完全不展开实参**，于是那句话是精确的。
#if defined(_DEBUG)
#define DAEDALUS_REQUIRE_THREAD_AFFINITY(affinity, owner, what) \
    ::Daedalus::CheckThreadAffinity((affinity), (owner), false, (what), __FILE__, __LINE__)
// 【第二个宏存在的理由：`RenderOwnerOrStopped` 需要多传一个状态】
//
// 不给第一个宏加第三个参数，是因为那会改掉**已有 4 处调用点**（两个后端
// 的帧/命令列表入口）—— 而它们与"停了没"无关，传一个恒为 `false` 的字面量
// 只是噪音。两个宏各自表达一件事：
//     第一个：这个入口**只在**所有者线程上有意义
//     第二个：这个入口在所有者线程上**或**渲染停下之后都有意义
//
// 名字里的 `_OR_STOPPED` 让调用点自己说明它属于哪一类 —— 读到那一行
// 就知道"这里允许归属线程已经退出"。
#define DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(affinity, owner, stopped, what) \
    ::Daedalus::CheckThreadAffinity((affinity), (owner), (stopped), (what), __FILE__, __LINE__)
#else
#define DAEDALUS_REQUIRE_THREAD_AFFINITY(affinity, owner, what) (true)
#define DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(affinity, owner, stopped, what) (true)
#endif

}  // namespace Daedalus
