# 渲染线程设计：按 UE 的思路，做我们自己的

> **这份文档解决什么**
>
> 已决定采用 **A 方案：专职渲染线程**——游戏线程只做逻辑，渲染线程拥有全部 RHI。
> 本文把 UE 的做法查清（源码为证），然后给出**我们的形态**，并写明白
> **哪些照抄、哪些必须不一样、为什么**。
>
> **它不是"照 UE 抄一份"。** UE 的形态是它自身需求的产物：它要在任意时刻
> enqueue 任意工作（资产流送、资源销毁、控制台命令），所以它传 lambda。
> 我们没有那个需求，照抄会承担它的复杂度而拿不到它的收益。
>
> **这份文档的目标是让"我们为什么不一样"可查。**
>
> **全局排期见 `docs/roadmap.md`。** 本文件定义 `T0`–`T5`，但**不声称
> 自己是"下一步"** —— 曾经有四份文档各自声称，而其中两处的"第 2 步"
> 含义不同。另外 `T4` 被材质系统（`R4` = M6）挡住，见 §5.0c。

---

## 一、证据边界

UE 源码在 `E:\GameEngineSource\UnrealEngine`。本文**实际读过**的：

| 读过的 | 位置 | 用途 |
|---|---|---|
| `FRenderingThread` / `StartRenderingThread` | `RenderCore/Private/RenderingThread.cpp:620-700` | 启动顺序、所有权交接 |
| `FRenderThreadCommandPipe::EnqueueAndLaunch` | 同上 `:1522-1553` | 双缓冲队列 |
| `FRenderCommandPipe` | `RenderCore/Public/RenderingThread.h:404-470` | 命令的形态 |
| `FRenderCommandFence` | `RenderCore/Public/RenderCommandFence.h` 全文 + `RenderingThread.cpp:1036-1108` | 跨线程等待 |
| `ENQUEUE_RENDER_COMMAND` | `RenderingThread.h:599` | 宏的展开 |
| 线程断言 | `RHI/Private/RHIResources.cpp:86`、`D3D12RHI/Private/D3D12Buffer.cpp:71` 等 8 处 | 归属检查的形态 |
| `RHIAcquire/ReleaseThreadOwnership` | `RHI/Public/DynamicRHI.h:724-725`、`RHICommandList.h:6018-6023` | 所有权模型及其废弃 |
| Parallel Rendering Overview（官方文档） | 见文末链接 | `r.*` 开关的语义 |

**没有读过的**：UE 的 task graph 实现、`FRDGBuilder`、资产流送的渲染侧、
`RHICommandContext` 的状态影子（state shadowing）实现。
凡涉及这些的结论，本文一律不写。

---

## 二、UE 的形态（源码为证）

### 2.1 跨线程传的是 **lambda**，不是数据

```cpp
// RenderCore/Public/RenderingThread.h:407
using FCommandListFunction = TUniqueFunction<void(FRHICommandList&)>;
```

执行时（`RenderingThread.cpp:1546`）：

```cpp
Command.Function(RHICmdList);   // 在渲染线程上、在 RHICmdList 作用域内展开
```

游戏侧写起来是这样（`RenderingThread.h:599` 的宏）：

```cpp
ENQUEUE_RENDER_COMMAND(名字)([](FRHICommandListImmediate& RHICmdList)
{
    // 这段代码在渲染线程上跑
});
```

**要点：传过去的是一段"要做什么"的代码，不是"做了什么"的数据。**

### 2.2 双缓冲队列，锁只加在换缓冲那一瞬

`RenderingThread.cpp:1522-1553`：

```cpp
Mutex.Lock();
bool bWasEmpty = Queues[ProduceIndex].IsEmpty();
Queues[ProduceIndex].Emplace(...);
Mutex.Unlock();

if (bWasEmpty) { /* 派发一个 task 去消费 */ }
```

消费侧：

```cpp
Mutex.Lock();
TArray<FCommand>& ConsumeCommands = Queues[ProduceIndex];
ProduceIndex ^= 1;          // 换缓冲
Mutex.Unlock();

for (FCommand& Command : ConsumeCommands) { Command.Function(RHICmdList); }
ConsumeCommands.Reset();
```

**锁的粒度是"换指针"，不是"每条命令"。** 生产者在锁外写，消费者一次搬走整个缓冲。

### 2.3 线程归属用**断言**，而且表达的是"允许集合"

```cpp
// RHI/Private/RHIResources.cpp:86
check(IsInRenderingThread());

// D3D12RHI/Private/D3D12Buffer.cpp:71
if (!IsInRHIThread() && !IsInRenderingThread()) { ... }
```

第二条值得注意：**资源上传允许两条线程中的任一条**，因为 UE 有"有没有专职
RHI 线程"两种配置。也就是说它断言的不是"唯一线程"，而是**允许集合**。

### 2.4 启动是一次显式的"所有权交接"

`RenderingThread.cpp:620-697`，顺序完整：

```cpp
check(IsInGameThread());
SuspendTextureStreamingRenderTasks();
FlushRenderingCommands();                     // 1. 先排空
GDynamicRHI->RHIReleaseThreadOwnership();     // 2. 显式交出所有权
GRenderingThreadRunnable = new FRenderingThread();
FRunnableThread::Create(GRenderingThreadRunnable, ...);   // 3. 起线程
((FRenderingThread*)GRenderingThreadRunnable)->TaskGraphBoundSyncEvent->Wait();
ENQUEUE_RENDER_COMMAND(LatchBypass)(...);
FRenderCommandFence Fence;  Fence.BeginFence();  Fence.Wait();   // 4. 等它真的在跑
```

> **历史**：UE 5.5 起 `RHIAcquireThreadOwnership` / `RHIReleaseThreadOwnership`
> 被标为废弃 —— *"Thread ownership of the RHI is automatic, so this function
> is redundant."*（`RHICommandList.h:6018-6023`）
> 所以第 2 步是**历史做法**，现在由运行时自动判定。但它记录了一个事实：
> **线程切换是一次需要显式处理的交接**，不是默默换个线程调。

### 2.5 跨线程等待是**逻辑依赖**，不是线程阻塞

`FRenderCommandFence` 内部只有一个成员（`RenderCommandFence.h:52`）：

```cpp
mutable UE::Tasks::FTask CompletionTask;
```

`BeginFence()` 的实现（`RenderingThread.cpp:1084-1107`）enqueue 一条命令，
那条命令在渲染线程上**触发一个 task event**：

```cpp
ENQUEUE_RENDER_COMMAND(BeginFence)([Event, SyncDepth](FRHICommandListImmediate& RHICmdList) mutable
{
    ...
    Event.Trigger();
});
CompletionTask = MoveTemp(Event);
```

游戏线程不需要立刻等——`BeginFence()` 只是**插入一个标记**，
真正需要时再 `Wait()`。

而且它有**深度**（`ESyncDepth`）：

| 深度 | 谁来触发 |
|---|---|
| `RenderThread` | 渲染线程处理完那批命令 |
| `RHIThread` | 那批命令**提交到 GPU** 之后 |
| `Swapchain` | **交换链翻转**之后（部分平台支持） |

### 2.6 UE 最初**不是**这样的

官方文档对 `r.rhicmdbypass=1` 的说明原文：

> *"will completely disable command list generation and make the renderer
> **behave like it originally did**, directly calling the RHI commands on the
> Render Thread **without a command list**"*

**UE 最初就是"渲染线程直接调 RHI、没有命令列表"。** 命令列表层是后来为了
RHI 线程（前端/后端翻译分离）才加的——这也解释了为什么它需要留一个
`r.rhicmdbypass` 逃生舱。

### 2.7 UE 把"跑在哪条线程上"做成了**运行期开关**

这一节单独列出来，因为它是一个**需求**，而不只是一个机制。

UE 的 `r.*` 族里有一组开关专门控制这件事（见 `RenderingThread.cpp:1490-1518`
与 `RenderingThread.h:263-275`）：

```cpp
// RenderingThread.h:263
enum class ERenderCommandPipeMode
{
    /** Bypasses the render command pipe system altogether. */
    None,
    /** The render command pipe on the render thread pipe is active... */
    RenderThread,
    /** All render command pipes are active. */
    All
};

// RenderingThread.cpp:1494-1506
case 0: GPendingRHIThreadMode = ERHIThreadMode::None;            // 关掉
case 1: GPendingRHIThreadMode = ERHIThreadMode::DedicatedThread; // 专职线程
case 2: GPendingRHIThreadMode = ERHIThreadMode::Tasks;           // 任务线程
```

加上 `r.rhicmdbypass`，UE 实际上有**两个独立的轴**：

| 轴 | 开关 | 取值 |
|---|---|---|
| 翻译线程 | `r.RHIThread.Enable` | 无 / 专职线程 / 任务线程 |
| 命令列表层 | `r.rhicmdbypass` | 有 / 无 |

**为什么这值得当成需求，而不是"调试便利"**：

1. **它是唯一能二分定位线程 bug 的手段。** 画面坏了，第一个该问的是
   "单线程模式下也坏吗"。两种模式共用同一套渲染代码，所以这个二分
   **真的能切开**"渲染逻辑的 bug"与"线程调度的 bug"。
2. **它是线程契约的验证器。** 归属断言如果只在一种模式下测过，就不知道
   它在另一种模式下会不会误报。
3. **它让"先在单线程下跑通"从一次性手段变成常驻能力。** 本文第 5 步
   原本把单线程当"落地过程中的临时阶段"，它其实应该是**永久可选的模式**。

**代价**：两条执行路径意味着**两倍的验证面**。所以判据必须是
"两种模式产出逐字节相同"，而不是"两种模式都能跑"。

> **T5 落地时缩小了这个需求的适用范围，必须写清楚。**
>
> UE 那两个开关是**运行期**可切的；我们的模式是**启动期**选的 ——
> 这才是当前的实情。**运行期切换没有被拒绝，而是"允许但两条路都坏"**
> （2026-10 架构审计发现，见本节末尾的更正）。
>
> 理由不是"懒得做"，而是**设备的归属在启动时就定了**（T1：设备由谁创建
> 就归谁）。`Immediate` 下设备由**调用方线程**创建；`Threaded` 下由
> **渲染线程**创建。要在运行期换模式，就得换"谁是设备的 owner" ——
> 那是 UE 的 `RHIReleaseThreadOwnership` 那种显式交接，是另一件事，
> 不该藏在一次 `SetRenderMode` 里。
>
> **上面那三条理由一条都没丢**：二分定位、契约验证、常驻能力，
> 全都靠 `--render-mode` 这个**启动参数**兑现。丢掉的只是
> "不重启进程就能切" —— 而那个用法的实际场景是"按一个键看看还坏不坏"，
> 在一个探针驱动的项目里收益远小于"把归属交接做对"的成本。
>
> 将来真要做运行期切换，形状是明确的：**先等渲染线程把在飞的帧做完、
> 停掉它、把设备所有权交回去，再反向重建**。难点全在交接，不在开关。

> ### ⚠️ 2026-10 更正：上面这段曾经是**假的**
>
> 这一节最初写的是"`SetRenderMode` 现在**明确拒绝**运行期切换（打印原因
> 并返回）"。**那个实现在任何一次提交里都不存在。**
>
> 事实（`engine_render_context.cpp:550-569`，`git log -S "REFUSED runtime
> mode switch"` 零命中）：
>
> ```cpp
> void EngineRenderContext::SetRenderMode(RenderMode mode)
> {
>     if (mode == m_render_mode) return;              // 只挡"切到同一个"
>     std::fprintf(stderr, "[render] render mode: %s -> %s\n", ...);
>     m_render_mode = mode;                            // 直接切
> }
> ```
>
> 而且**两个方向都会坏**（审计 B/C 各自独立得出）：
>
> | 方向 | 症状 |
> |---|---|
> | `Immediate` → `Threaded` | **没有任何线程被启动**（线程只在 `Initialize` 里起），而 `RenderFrame()` 走 Threaded 分支 → 队列信用初始 2 份 → 第 3 帧主线程在 `CountedSemaphore::Acquire()`（**无超时**）上**永久阻塞** |
> | `Threaded` → `Immediate` | 渲染线程仍活着，主线程去调 `BeginFrame`/`GetCommandList` → 被归属断言拒绝返回 nullptr → `engine_render_context.cpp:687-688` **空指针解引用**（Release 下断言不存在，是数据竞争） |
>
> **这条更值得记的是它怎么产生的**：`REFUSED` 版本曾存在于某一轮的工作树里，
> 但那一轮我从 `a3b5ce5` 恢复了文件重做 T5，覆盖掉了它 ——
> 而随后我按记忆把它的行为写进了文档并提交。**文档描述了一个从未提交的
> 实现，而代码与它相反。**
>
> 教训与 §6.1 那条同源：**"我以为我写了"与"它被提交了"是两件事。**
> 写文档声称某个行为时，应当以 `git show HEAD:文件` 为准，而不是以记忆为准。

---

## 三、我们的形态

### 3.0 我们站在哪

```
① 主线程直接画                       ← 我们现在在这
② 渲染线程直接调 RHI（无命令列表层）    ← 本文要做的 A
③ 渲染线程 + 命令列表 + RHI 线程        ← UE 的现在
```

**我们在走 UE 走过的同一条路，只是早一个阶段。** 所以在 ② 引入命令列表层
是过早的——而且会像 UE 那样，最终不得不为它留逃生舱。

### 3.1 总览

```
游戏线程                                 渲染线程
────────                                 ────────
Update(delta)                            等待帧包
  ├─ 逻辑、输入、动画                      ↓
  └─ 构建 FramePacket                    收到 → 校验
       · RenderObject[]                  → BeginFrame
       · 每物体常量                       → 录制
       · 清屏色 / 相机                    → EndFrame（含 Present）
       · frame_index                     → 唤醒等待该帧的 fence
  投递 ──────────────────────────────►
  （不等待，继续下一帧）
```

**关键收益**：游戏线程不再被 GPU 拖住。现在 `Present` 的延迟（vsync 下尤其
明显）是在主循环里等的。

### 3.1b 单线程模式与多线程模式：**同一个渲染函数，两种执行策略**

需求：渲染要能在**运行期**切单线程 / 多线程两种模式（§2.7）。

**错误做法（必须先排除）：为两种模式写两条渲染路径。**

```
模式 A 的代码:  BuildPacket(); RenderPacket(packet);        // 直接调
模式 B 的代码:  BuildPacket(); Enqueue(packet); RenderLoop(); // 投递
```

两条路径会**各自演化**：给 B 加一个 pass 时忘了改 A，于是两种模式行为不同，
而"切模式"这个调试手段本身失效了——它不再能二分定位，因为变量不是一个。

**正确做法：只有一个 `RenderOnce(packet)`，模式只决定它在哪里被调用。**

```cpp
// 一次渲染的全部内容。两种模式共用，一字不差。
void RenderOnce(const FramePacket& packet);

// 执行策略。两种模式的区别只在这里。
enum class RenderMode
{
    Immediate,   // 调用线程直接跑 RenderOnce —— 没有线程、没有队列
    Threaded,    // 投递给渲染线程，由它跑 RenderOnce
};
```

数据流：

```
Immediate 模式
    游戏线程 ──► RenderOnce(packet)          ← 同步，无队列

Threaded 模式
    游戏线程 ──► [双缓冲队列] ──► 渲染线程 ──► RenderOnce(packet)
```

**注意 `FramePacket` 在两种模式下都存在。** 单线程模式不是"绕过 packet"，
而是"packet 就地消费"。这一点很重要：

| | 好处 |
|---|---|
| packet 在两种模式下都是唯一的数据形状 | 不存在"单线程能跑、多线程跑不了"的字段 |
| `Renderer::Submit` 在两种模式下写法相同 | 它只管往 packet 里写，不知道谁消费 |
| 模式切换不改变任何数据结构 | 切换是**纯执行策略**，不是两套代码 |

**为什么这不是"为了灵活性付两倍代价"**：代价确实存在（验证面翻倍），
但**没有第二条代码路径**——只有第二个调用点。翻倍的是**测试**，不是代码。

#### 模式与线程归属断言的关系（这一条直接影响本节第 1 步）

归属断言的判据**随模式变化**：

| 模式 | 允许调 RHI 的线程 |
|---|---|
| `Immediate` | **调用线程自己**（通常是主线程） |
| `Threaded` | **渲染线程**（主线程只能投递 packet） |

所以断言必须写成"**与当前模式声明的允许集合相符**"，而不能写死成
"必须在渲染线程上"。写死的后果很具体：

- 如果断言 = "必须在渲染线程上"，那么 **Immediate 模式下全部断言失败**
- 如果断言 = "必须在主线程上"，那么 **Threaded 模式下全部断言失败**

> 这正是本文 §3.4 那条"表达允许集合而不是固定线程"的**第二个理由**——
> 第一个理由是"将来加并行录制时允许集合会扩大"，第二个是"**它随模式变化**"。
> 两个理由指向同一个设计，所以那个设计的信心比单看任一条时更高。

#### 判据

**两种模式的输出必须逐字节相同**，而不是"两种模式都能跑"。

`--scene` 已经给出确定性签名（`43699/877901/0/7`），所以判据现成：

```
rhi_probe --scene --render-mode immediate   ->  43699/877901/0/7
rhi_probe --scene --render-mode threaded    ->  43699/877901/0/7
```

两个数相同才算过。**而"都能跑不崩"是不够的**——它无法发现
"多线程模式少画了一个物体"这类问题。

### 3.2 我们**不**传 lambda —— 传固定 POD 帧包

**UE 的做法**：`TUniqueFunction<void(FRHICommandList&)>`，任意闭包。

**我们的做法**：

```cpp
// 固定容量，避免跨线程分配；容量是"这个引擎当前的场景上限"
struct FramePacket
{
    static constexpr uint32_t kMaxObjects = 1024;

    RenderObject   objects[kMaxObjects];
    FrameConstants object_constants[kMaxObjects];
    uint32_t       object_count{0};

    float    clear_color[4];
    uint64_t frame_index{0};
};
```

**为什么不一样**

| | UE 需要 lambda | 我们不需要 |
|---|---|---|
| 何时 enqueue | **任意时刻**——资产流送、资源销毁、控制台命令随时插入 | **每帧一次**，内容固定 |
| 载荷性质 | 任意代码 + 任意捕获 | 纯数据 |

**固定 POD 换来的是一整个类别的 bug 不可能发生**：没有捕获、没有悬垂指针、
没有"捕获了栈上的东西"。UE 为了那份自由度，必须在换关卡/销毁对象时
`FlushRenderingCommands()` 强制同步——这是它 `Resource->Release()` 那条路
复杂的根源之一。

> **判据：接口的形状要为未来的需求留位置，但不为它付代价。**
> 等真需要 enqueue 任意工作（资产流送）时再放宽——那时会知道具体需要什么。

**`kMaxObjects` 是有意的上限，不是偷懒。** 它把"物体数量超出预期"从
"静默分配失败或性能崩塌"变成**一条明确的报错**。而 1024 远超当前场景的 16。

### 3.3 双缓冲队列 —— 这条**照抄**

UE 的形态是对的，我们直接采用：

```cpp
class FramePacketQueue
{
    FramePacket m_packets[2];          // 双缓冲
    std::atomic<uint32_t> m_produce{0};
    std::mutex m_swap_mutex;           // 只在换缓冲时持有
    std::condition_variable m_ready;   // 渲染线程等待
};
```

- 游戏线程写 `m_packets[produce]`，写完交换索引
- 渲染线程等 `m_ready`，醒来后**一次搬走整个缓冲**
- **锁的粒度是"换指针"，不是"每条命令"**

**为什么是 2 而不是 N**：游戏线程只领先一帧就够了。超过一帧意味着输入延迟
增加而吞吐不变——那是净损失。这与 `frames_in_flight = 2` 是同一个数，
但不是同一个概念（那个是 GPU 侧在飞，这个是 CPU 侧生产）。

### 3.4 线程归属用断言，且表达**允许集合**

**这里修正一个我原先的错误建议。** 我最初打算给每个 `Device` 方法标一个
固定线程，但 UE 的 `D3D12Buffer.cpp:71` 表明那是错的 —— 它断言的是
`IsInRHIThread() || IsInRenderingThread()`，因为**允许集合会随配置变化**。

```cpp
enum class ThreadAffinity
{
    Any,               // 只读查询、无状态、或只是入队：任意线程
    RenderOwner,       // 触碰设备状态或帧状态：必须是设备的所有者线程
};
```

断言**只在 Debug 生效**，零 Release 成本。落在两个后端的
`Device` 入口与**录制守卫 `RequireRecording`** 上。

**为什么现在就能做、而且现在必然全绿**：所有调用目前都在主线程。

**它的真正价值在 T4/T5 之前**：一旦渲染线程起来（或一旦 `RenderMode` 引入，
见 §3.1b），它会**立刻指出哪些调用点需要搬** —— 而这正是最花时间、
最容易漏的部分。

#### 3.4b T1 落地时改掉的一处设计（**"帧所有者" → "设备所有者"**）

原设计写的是「`Immediate` 模式下允许集合 = **调用 `BeginFrame` 的那条线程**」。
落地时发现那样**盖不住帧外的调用**：

| 入口 | 在帧的边界上吗 |
|---|---|
| `BeginFrame` / `EndFrame` | 就是边界本身 |
| `GetCommandList` / `GetCurrentBackBuffer` | 帧外也会调（初始化、resize 前后） |
| **`Device::Create*`（资源创建）** | **完全在帧外** |

而资源创建恰恰是渲染线程化之后**最需要搬**的那部分。用"帧所有者"的话，
它正好落在覆盖范围之外。

**改成的规则是一句话：设备由谁创建，就归谁。**

```cpp
// 两个后端的设备里，写成默认成员初始化器（不是 Initialize 里的一步）
ThreadId m_render_owner{ThisThreadId()};
```

于是：

| 模式 | 谁调 `Device::Create` | 所有者 |
|---|---|---|
| `Immediate` | 主线程 | 主线程 |
| `Threaded`（T5） | 渲染线程 | 渲染线程 |

**两种模式不需要分支** —— 模式只决定"是谁在调 `Device::Create`"。
这比原方案更简单，而且覆盖范围从"帧内"扩大到"全部"。

**为什么写成默认成员初始化器，而不是 `Initialize` 里赋值一次**：
后者留下一条"忘了赋值"的路径，而忘了赋值的表现是
**检查永远放行、其它探针全绿** —— 正是本项目反复吃亏的
"检查在，但不会失败"。初始化器让构造函数兜住它，那个状态在结构上不存在。

> **这一条是被一次注入逼出来的。** 把 Vulkan 侧的 `m_render_owner`
> 改成 `kInvalidThreadId` 之后，`--affinity-probe --backend vulkan`
> 报 `0 of 16`（而 D3D12 仍是 16）—— 那就是"忘了记所有者"长什么样。

#### 3.4c 覆盖度：16 个操作**数得出来**

归属检查收在两个后端各自的 `RequireRecording` 里，于是它**自动覆盖**
16 个会产生命令的操作。但"自动覆盖"是一句**推理**，不是一次观测 ——
只要有一个操作没走那个守卫（新加的第 17 个忘了），它就静默地不受保护。

所以 `--affinity-probe` 从**另一条线程**对着 16 个操作各调一次，断言
拒绝计数**恰好等于 16**：

| 注入 | 结果 |
|---|---|
| 两个后端都正常 | `16 of 16 ... refused` ok |
| 归属检查永远放行 | `0 of 16` FAILED |
| 只把 `SetPipeline` 的检查改成 `Any` | `15 of 16` FAILED —— **只有这一条断言失败** |
| Vulkan 忘了记所有者 | Vulkan `0 of 16` FAILED，**D3D12 不受影响** |

它**同时**验反向：所有者线程自己调用**不该**被拒 ——
否则一个"永远拒绝"的实现也能通过第一条。

> 这条把 `engine/cmake/README.md` 里标着"**探针版本尚未写**"的
> "录制状态守卫覆盖度"一并补上了：同一批 16 个调用点。

### 3.5 跨线程等待：一个能做三件事的 fence

对照 UE 的 `ESyncDepth`，我们只需要两档，但**结构要留出第三档的位置**：

| 我们的档 | 语义 | 什么时候用 |
|---|---|---|
| `RenderDone` | 渲染线程处理完这一帧的命令 | 帧数据包复用前 |
| `GpuDone` | 这一帧**提交到 GPU** 之后 | 读回、资源销毁 |
| （`Presented`） | 交换链翻转之后 | 现在不做——需要平台支持，而且我们的 `DrainQueue` 已经在设备侧覆盖了它 |

实现比 UE 简单：一个 `std::atomic<bool>` + `std::condition_variable`，
或 `std::binary_semaphore`。**不需要 task graph。**

**注意与已有的 `DrainQueue` 的分工**（见 `known-issue-dxgi-teardown.md`）：

| | 覆盖 |
|---|---|
| `Device::DrainQueue()` | 设备内部：队列排空，**包括 Present** |
| `RenderFence` | 线程之间：游戏线程等渲染线程 |

两者解决的问题不同，都要有。

### 3.6 启动顺序：所有权交接

对照 UE 的 `StartRenderingThread`，我们的形态：

```
主线程                                    渲染线程
──────                                    ────────
① 建窗口（必须主线程 —— 消息循环在那）
② 起渲染线程
③ 等"设备就绪" fence  ◄──────────────   ④ Device::Create
                                        ⑤ CreateSwapChain
                                        ⑥ 调用内容创建回调
                                           （着色器/管线/网格/纹理）
                                        ⑦ 触发"设备就绪" fence
⑧ 进入主循环
```

**第 ⑥ 步是关键，也是现在最实质的结构改动。**

现在这一切都在 `SceneContext::StartSystems()` 里、主线程上：

```
主线程 StartSystems()
  ├─ 开窗口                              ← 留主线程
  ├─ EngineRenderContext::Initialize()   ← 移到渲染线程（Device + SwapChain）
  └─ CreateShaders / CreatePipeline / CreateObjects / CreateReadback
                                          ← 移到渲染线程（全部 Device::Create*）
```

**做法**：给 `EngineRenderContext` 加一个**内容创建回调**，
在设备就绪之后、帧循环开始之前、**在渲染线程上**调用它。

这正是 `SetFrameCallbacks` / `SetPreRecordCallback` 那个模式的第三次使用——
不是新机制。

**为什么这个设计特别顺**：资源创建与使用**天然串行**在这一条线程上，
于是完全不需要考虑"资源创建到一半被别的线程用了"。

**为什么不在主线程先建好再移交给渲染线程**：UE 的做法是 `RHIReleaseThreadOwnership()`
显式交接，而我们直接**让渲染线程自己建**更简单——因为我们的初始化不需要
主线程参与（不像 UE 要处理资产流送与编辑器）。

---

## 四、明确**不做**的（以及为什么）

| 不做 | 为什么 |
|---|---|
| **类型擦除的 render command lambda** | 见 3.2。我们每帧一包、载荷是纯数据，没有 enqueue 任意工作的需求 |
| **RHI 线程（前端/后端翻译分离）** | 那是 ③ 阶段的事。`r.rhicmdbypass=1` 的说明证明 ② 不需要它 |
| **Task Graph 依赖系统** | UE 用 `UE::Tasks::FTask` 是因为它有完整的任务图基建。我们只需要"等一帧处理完"，一个 atomic + condvar 就够 |
| **`Device` 接口拆分** | 收益只是"注释更整齐"，代价是全后端重构。用断言表达归属更便宜也更准确 |
| **`CommandList` 加命令缓冲 / Flush** | 见 `renderer-layer-proposal.md` §7 与本文 3.0：没有缓冲就没有什么需要刷 |
| **多线程并行录制** | 那是 B 方案。`renderer-layer-proposal.md` §7.8 写了触发条件（物体上三位数 + CPU 录制成为瓶颈） |
| **`Presented` 档的 fence** | 需要平台支持（`RHITriggerTaskEventOnFlip` 那类），而我们的 `DrainQueue` 已经在设备侧覆盖了 Present 的收尾 |

> **"多线程并行录制"不等于"多线程渲染模式"。** 这两条很容易混，
> 所以单独说清 —— 上表那条否掉的是**前者**：
>
> | | 是什么 | 做吗 |
> |---|---|---|
> | **多线程渲染模式**（`Threaded`） | 帧工作**在那一条专职渲染线程**上执行 | ✅ 做，见 §3.1b |
> | **多线程并行录制**（B 方案） | **N 条 worker** 各自录制命令列表 | ❌ 不做，触发条件见 §7.8 |
>
> 前者是"换成哪条线程做"，后者是"几条第线程一起做"。
> 前者是**执行策略**，后者是**录制并行度**。

---

## 五、分期落地（每步可单独验证）

> **本表的步号在跨文档引用时写作 `T0`–`T5`**（其余文档也有自己的步号）。
> 全局排期见 `docs/roadmap.md`。
>
> **`T4` 被 `R4`（材质系统，= M6）挡住**，见下面 5.0c。

| 步 | 做什么 | 怎么验证 |
|---|---|---|
| **T0** | `core/thread/` 最小原语（线程 + 当前线程 id） | 起一条线程、命名、join；`ThisThreadId()` 主线程与子线程不同 ✅ **已完成** |
| **T1** | 线程归属契约 + Debug 断言（`ThreadAffinity` 枚举，**含模式相关的允许集合**） | 现有全部测试仍绿；断言**不该触发**（现在全在主线程）。**用"设备所有者"语义**，见 3.4b ✅ **已完成** |
| **T2** | `RenderMode` 枚举 + 统一的 `RenderOnce(packet)`（此时只有 `Immediate` 实现） | `--scene` 像素**逐字节不变** —— 纯重构 ✅ **已完成**（`RenderOnce` 此时还**没有参数**，packet 在 T3 引入，见 5.0e） |
| **T3** | `FramePacket` + 双缓冲队列；`Threaded` 模式但**暂不真起线程**（队列就地消费） | 两种模式像素相同 —— 队列必须与原路径逐字节等价 ✅ **已完成**（两处设计修正见 5.0f） |
| **T4** | 内容创建回调 + 初始化时序搬迁 | `--scene` 像素不变（纯搬迁）；两种模式都要过 ✅ **已完成**（落地记见 5.0g） |
| **T5** | 真起渲染线程，`Threaded` 模式生效 | 两种模式像素**相同**；外加负向断言（渲染线程 id ≠ 调用者 id）✅ **已完成**（落地记见 5.0h） |

**第 2 步是新增的，而且是关键**：它先把"模式"这个概念**引入代码但只实现一种**，
于是 T3 加队列时，"模式引入的 bug"与"队列引入的 bug"能分开。

原来的第 3 步（"先在单线程下跑通"）现在变成 **T2 + T3**：
T2 建模式与统一入口，T3 建队列但**不真起线程**。

**T5 的判据必须是"两种模式像素相同"**，而不是"多线程模式能跑" ——
后者发现不了"少画了一个物体"。

**T2 + T3 是去风险的核心手法**：先只引入"模式"这个概念（T2，只有
一种实现），再加队列但**不真起线程**（T3）。这样三类 bug 能分开定位：

| 出问题的层 | 在哪一步暴露 |
|---|---|
| 模式引入的（packet 字段不全、两处调用不同） | **T2** |
| 队列引入的（交接、生命周期） | **T3** |
| 线程引入的（时序、归属） | **T5** |

否则 T5 一旦出问题，你会同时怀疑三件事。

> 这是对一条通用手法的具体化：**每次只引入一个新变量。**
> 本项目在 M3 就用过它 —— 三角形的着色器不读任何 Buffer，
> 因为"管线通不通"与"绑定模型对不对"必须分开验证。

### 5.0 为什么需要步 0（这一条是补上的）

我最初把"线程归属断言"写成 T1，但**断言需要"当前线程 id"这个概念，
而它现在不存在** —— 全仓库（排除 3rdparty）只有两处线程相关代码，
都是 `std::this_thread::sleep_for`（节流）。

| | |
|---|---|
| `std::thread` / `mutex` / `atomic` / `condition_variable` | **0 处** |
| `core/` 下 | 只有 `log/`、`thread/`、`timer/`（`math/` 与 `memory/` 已于 2026-09 删除 —— 两者都零调用点） |

所以 T0 是 T1 的前提。

**为什么线程 id 必须住在 `core/` 而不是渲染层**：两个后端都要用线程归属断言
（资源创建在 D3D12 与 Vulkan 上是同一类约束）。放在渲染层会让后端依赖渲染层 ——
依赖方向反了。

### 5.0b T0 **不**包括 worker 池

这是刻意的。"渲染线程"和"worker 池"是**两件事**：

| | 是什么 | A 方案需要吗 |
|---|---|---|
| 渲染线程 | **一条**专职线程，拥有 RHI | ✅ |
| worker 池 / job system | **N 条**线程从任务队列拉活 | ❌ |

UE 里两者都在，但**渲染线程不来自 worker 池** —— 它是独立的 `FRunnableThread`，
与 Task Graph 只共享 CPU。

**现在建 worker 池等于写一个没有生产者的队列**，与本文第四节否掉
"proxy 命令队列"是同一个理由。它的设计参数（线程数、任务粒度、
要不要工作窃取）**全部取决于消费者**，而现在的候选消费者一个都不存在：

| 候选 | 可并行 | 现在有意义吗 |
|---|---|---|
| 录制命令 | ✅ | 那是 **B 方案**，且 16 个物体时线程开销 > 收益 |
| 每物体常量写入 | ✅ | 16 × 208 字节 = 3.3 KB |
| 视锥剔除 | ✅ | 没有视锥剔除 —— 相机（2026-09）**刚有**，剔除本身仍未做 |
| 资产加载 | ✅ | 没有资产系统 |

**worker 池属于 B 方案。** 做 B 时会知道形状（粗粒度还是细粒度、
几条线程、有没有依赖），那时建才是对的。

### 5.0c T4 被 R4 挡住（这一条是补上的）

**T4 要搬的三块是 `CreateShaders` / `CreatePipeline` / `CreateObjects`,
而 `renderer-layer-proposal.md` 的 R4（材质系统，= M6）要重写这三块。**

那份提案自己写了这句话（`renderer-layer-proposal.md` §9.2 结尾）：

> `index_buffer_override` 与 `SetPreRecordCallback` **都是 M6 的占位**。
> 材质系统定下来之后，它们都该被删掉。

先搬后改 = 白搬一次。**所以 T0–T5 不可能在 R4 之前走完。**

| | 依赖谁 |
|---|---|
| T1 / T2 / T3 | **不依赖任何未完成的东西** —— 可以立刻推进 |
| T4 | T3 **且 R4** |
| T5 | T4 |

**这条依赖此前只存在于推理里** —— 本文（在补上这一节之前）全文 0 次
提到 M6 或"材质"。`roadmap.md` §4.1 把它画进了依赖图。

**推论**：`T1 → T2 → T3` 是一条可以立刻推进、**且不会返工**的短链；
走到 T3 结束时必须回答"转 R4 还是硬做 T4"（见 `roadmap.md` §4.3）。

### 5.0d T1 的归属语义：从**帧所有者**改成**设备所有者**（T1 落地时）

用户当时拍的是**帧所有者**（`BeginFrame` 时记下调用者），理由是这个语义
在两个模式下都能抓 bug，而"写死渲染线程"会让 `Immediate` 模式全部误报。

**落地时发现还有第三个选项，而它更强** —— 见 §3.4b 的完整推理。
结论：**设备由谁创建，就归谁**。两种模式下是同一条规则，不需要分支，
而且覆盖范围从"帧内"扩大到"全部"（包括帧外的资源创建）。

| 方案 | `Immediate` 下 | 帧外的 `Device::Create*` | 判断 |
|---|---|---|---|
| 写死"渲染线程" | 全部误报 | 管不到 | ❌ |
| 帧所有者（原拍板） | 正确 | **管不到** | 🟡 可用但不完整 |
| **设备所有者（落地采用）** | 正确 | **管得到** | ✅ |
| 干脆不断言 | 恒真 | 管不到 | ❌ |

原始那三个方案里，"帧所有者"确实是最优的；**第四个方案是写代码时才出现的**。
把它记在这里，是因为下一次仍然会有人先想到"在某处记一下当前线程"。

**§3.4 的"允许集合"设计没有变**：变的只是"集合的内容由谁决定"。
将来加 RHI 线程时，`ThreadAffinity` 会多出第三项，而那个位置已经留好了。

### 5.0e T2 落地：`RenderOnce` **还没有参数**（这是刻意的）

§3.1b 把它写成 `RenderOnce(const FramePacket& packet)`。落地时分了两步：

| 步 | 引入什么 | `RenderOnce` 的形状 |
|---|---|---|
| **T2** | "模式"这个概念 | `RenderOnce()` —— **无参数** |
| `T3` | "数据形状"这个概念 | `RenderOnce(const FramePacket&)` |

**为什么不在 T2 一次做完**：因为 `T2` 与 `T3` 各自会引入一类 bug ——
"模式引入的"（路由错、两处调用不同）与"队列引入的"（交接、生命周期）。
一次做完，出问题时你会同时怀疑两件事。分两步，每类 bug 有自己的暴露点。

**T3 加参数时，`RenderFrame()` 的调用点一个都不改**：两种模式传同一个 packet。
这正是"没有第二条代码路径，只有第二个调用点"的字面体现。

#### T2 的一个具体决定：`Threaded` 必须**报错**，不能回退

`T2` 引入了 `RenderMode::Threaded` 这个枚举值，但它还没有实现。
它可以有两种处理：

| 处理 | 后果 |
|---|---|
| 悄悄按 `Immediate` 跑 | "两种模式像素相同"这个判据**恒真** —— 两种模式其实跑同一条路径 |
| **明确报错并拒绝** | 响亮。没有 `Threaded` 就是没有，不会被误读成"通过了" |

采用了后者，而且是**两处**拒绝：探针在 `--render-mode threaded` 时直接
退出码 2；`EngineRenderContext::RenderFrame()` 的 `Threaded` 分支也拒绝 ——
即使有人绕过探针直接调它。

> 这是本项目那条纪律的又一次应用：**一条永远不会失败的检查比没有检查更糟**，
> 因为它给出错误的信心。`T3` 把队列填进去时，这两个拒绝点会被替换掉，
> 而它们下面的 `RenderOnce()` 一个字都不改。

### 5.0f T3 落地：两处设计没预料到的事

#### ① 包里的 slot 相关句柄**必须是每 slot 一份的数组**

§3.2 给的形状是：

```cpp
RenderObject   objects[kMaxObjects];
FrameConstants object_constants[kMaxObjects];
```

落地时顶到一件事：**每物体的绑定组与常量缓冲是按 frame slot 分的**
（`frames_in_flight` 份轮转）。而 frame slot 只有在 `BeginFrame` **之后**
才确定 —— 那是**消费方**才能做的事。

于是如果包里存"这一个 slot 的句柄"，生产方就得先知道 slot，
**生产被逼回渲染线程，队列白建**。

实际形状因此变成：

```cpp
struct Object
{
    RenderObject draw;                              // 与 slot 无关
    RHI::BindGroupHandle bind_groups[kMaxFrameSlots];      // ← 数组
    RHI::BufferHandle    constant_buffers[kMaxFrameSlots]; // ← 数组
    FrameConstants       constants;                 // 纯数据
};
```

**这不是权宜之计，是"生产方不碰设备"这条要求的直接推论。**
代价是包变大：Debug 实测 **344,104 字节/个**，三个（immediate 一个 + 队列两个）
共约 1 MB —— 所以它在**堆上**，且只在启动时分配一次。

#### ② **双缓冲的"换块"性质，像素验不出来**

这是本次最值得记的一条。

生产者与消费者在 T3 是同一条线程，于是"永远用第 0 块、永远读第 0 块"
的实现**照样能画出完全正确的画面** —— 中间没有别的写入者。

实测确认：把 `Publish()` 里的换块那行注释掉之后 ——

| | |
|---|---|
| 像素 | `43699/877901/0/7` —— **一个字节都没变** |
| `alternations` | `599` → **`0`** |
| 新增的那条断言 | **FAILED** |

也就是说：如果没有那条 `alternations` 断言，**双缓冲会退化成普通成员，
而没有任何东西会发现**。像素、跨后端比较、退出码，全都照常。

**而"发现了"还不够**：第一版把那条断言写成了只打印 FAILED、不进 `scene_ok`，
于是 `exit=0` —— 在自动化里它等于不存在。现在它计入退出码。

#### ③ 顺带补上的另一个空子

Immediate 模式下 `consumed == 0`，而 `alternations == consumed - 1`
在 `consumed <= 1` 时**直接放行** —— 那条断言在 Immediate 下是**空过**的。

于是"`threaded` 悄悄退化成 `immediate`"这个最要命的失败模式，
**像素相同 + 队列断言空过**，两边都发现不了。

补了一条按模式分岔的断言：

| 模式 | 断言 | 它挡住什么 |
|---|---|---|
| `Immediate` | `consumed == 0` | 两种模式其实走了同一条路（判据变成同义反复） |
| `Threaded` | `consumed == 帧数` | threaded 悄悄退化成了 immediate |

注入验证（让 `Threaded` 分支直接走 `m_immediate_packet`、不碰队列）：
`render mode: threaded` 照常打印、像素正确，**而这条断言 FAILED、exit 1**。

### 5.0g T4 落地：判据从"像素不变"之外**必须再加一条**

T4 按 §3.6 的设计做了：给 `EngineRenderContext` 加 `SetupCallbacks`，
在 `Initialize` 内部、设备与交换链就绪之后、`m_initialized = true` **之前**
调一次，返回值参与失败回滚。`SceneContext` 的
`CreateShaders / CreatePipeline / CreateObjects / CreateReadback`
整个搬进那个回调，并且**设备改成从回调参数拿**，不再 `m_render.GetDevice()`。

**但"像素逐字节不变"这条判据有一个真实的缺口，落地时必须补**：

> T4 唯一的目的就是**线程归属**，而今天这个属性**像素验不出来** ——
> 一个"内容创建其实还在调用方线程上"的实现照样渲染出完全相同的图像
> （现在全都是一条线程）。子线程化尚未发生（那是 T5），
> 所以没有任何可见差异。

所以回调**自己报告线程身份**并在线程不符时**拒绝继续**：

```
[scene] content setup on thread 1 (device owner 1, same -- T4 holds)
```

**为什么这两个 id 现在必然相等**：回调就在 `Initialize` 里、紧跟设备创建
之后被调，中间没有任何线程切换的机会。**T5 之后这条才真正开始工作** ——
而它那时会**立刻**指出"内容创建被安排到了主线程"，
而不是让 RHI 层的归属断言在一个 `CreateBuffer` 上报错。

**这一步顺带把 `GetRenderOwner()` 提到了 `Device` 接口上**。此前它只是
两个后端各自的非虚方法：后端内部的断言够用，但**上层拿不到**。
"后端能用"只够维持断言；"上层能用"才让**安排回调的人就地检查自己的安排**。

**注入验证**：

| 注入 | 结果 |
|---|---|
| 回调返回 `false` | `Initialize` 失败并回滚，探针 `exit=1`（`content creation callback failed`） |
| ~~把回调放到另一条线程~~ | 未做 —— T5 之前**没有第二条线程可放**，这条要等 T5。**这是一个明确的待办，不是"验过了"** |

### 5.0h T5 落地：**渲染线程接上了**，而它卡住的原因是一个漏掉的赋值

T5 第二次才做成。第一次卡住，第二次做成了 —— 两次都值得记，
因为**卡住的原因与当时怀疑的方向完全不同**。

#### 判据（两种模式像素相同）之外，**必须再加一条线程身份的检查**

`T3` 时那条判据说的是"队列的数据通路对不对"。而**它在 T3 就已经通过了** ——
T3 的就地消费同样能让两种模式像素相同。所以像素相同**区分不了 T3 与 T5**。

能区分的是**线程身份**。`ThisThreadId()` 发单调的号，于是探针报两个数：

```
[render] Initialize: caller thread 1        ← 调用者
[render-thread] up: mine=2 owner=2 owns-device   ← 渲染线程
```

`mine != caller` 才是"真的有第二条线程"的证据。验收脚本按这两行比较。

> **这一条判据第一版写错了，而且是注入验证抓出来的。**
> 第一版拿 `[render-thread] up` 里的 `owner` 去跟调用者比 ——
> 但 `owner` 与 `mine` 来自**同一个表达式**，于是那条检查**恒真**。
> 实测：把渲染线程的 id 谎报成调用者的 id，验收**照样通过**。
> 改成 `mine` vs `caller` 之后，同一个注入 → 两后端各 2 条 FAIL、exit 1。
> **一条不会失败的判据在自动化里等于没有判据。**

#### 第一次卡住：`native_window` 是一个没被赋值的成员

第一轮的症状是**挂起**（主线程在 `WaitForRenderThreadReady()` 上等到超时），
而且插桩显示内容创建回调进得去、出不来。当时怀疑的是**状态竞争**
（回调跑在另一条线程上、却在 `SceneContext::StartSystems()` 的调用链里）。

**那个怀疑是错的。** 真正的原因在第二轮才暴露：`Initialize` 里
`m_native_window` / `m_device_api` 两个成员**声明了但没赋值**，
于是渲染线程拿到空窗口句柄：

```
[RHI][D3D12] CreateSwapChain: native_window is null
```

第一轮之所以表现为挂起而不是报错，是因为当时的代码在失败路径上还有别的
问题（清理块引用了尚未创建的设备）。**"挂起"这个症状把我带向了并发，
而根因是一个纯单线程的遗漏。**

教训：**插桩要看的是"最后一个成功的步骤"与"第一个缺失的步骤"之间的那段，
而不是"另一条线程"这个事实本身。** 我第一轮确认了"回调进得去"就转向了
竞争假设，而 `CreateSwapChain` 的失败信息一直没被看到 ——
因为它被埋在一段当时还没接通的错误路径里。

#### 第二个必须解决的时序问题：**画完 ≠ 取走**

接上之后像素变了：`43979/877621` vs immediate 的 `43699/877901`，
差 280 像素，而且**三次运行数字完全相同**。

确定性让它看起来像"渲染内容不同"，实际是**读到了另一帧还没画完的画面**：

| 错在哪 | 等的是什么 |
|---|---|
| 第一版 | `m_queue.GetConsumedCount() >= N` —— 消费者**取走**了第 N 帧，而 `RenderOnce` 才刚开头 |
| 正确 | 渲染线程**跑完** `RenderOnce` 之后自己 ++ 一个计数 |

于是加了 `WaitForRenderedFrames(N)`：渲染线程每画完一帧就在
`m_ready_condition` 上通知一次，`SceneContext::ReadBackLastFrame()`
在读之前等它。`Immediate` 下它是空操作。

> **`Threaded` 下 `RenderFrame()` 返回时这一帧并没有画完** ——
> 这是线程引入的、`Immediate` 下不存在的一个新事实。任何
> "帧之后"的动作（回读、截图、销毁资源）都要显式等它。
> 这正是 §3.5 说的"跨线程等待是逻辑依赖"的第一个真实消费者。

#### 最终状态

| 件 | 状态 |
|---|---|
| 渲染线程自己建设备 | ✅ `mine == owner`，两后端都是 |
| 两种模式像素相同 | ✅ 四组合（两后端 × 两模式）全部 `43699/877901/0/6` |
| 关停顺序：先停线程、再销毁设备 | ✅ 接进 `Shutdown()` |
| 就绪栅栏报**成功与失败**两种结果 | ✅ 失败时不报，主线程只能等到超时，而超时指向症状 |
| 每帧"画完"的通知 | ✅ `WaitForRenderedFrames` |
| 队列的**背压**（槽位信用） | ✅ `bbb7190` —— **到这里才第一次真的工作** |
| 验收脚本的线程身份判据 | ✅ 且**被注入证伪过** |

#### 顺带：背压到这里才第一次真的工作

`FramePacketQueue` 的双缓冲原本**没有背压**，它的 `Consume()` 结尾写着
"由调用方（帧循环）保证不发生" —— T3 时那句成立只因为生产者与消费者
是同一条线程。**一有线程就不成立**：生产者跑得快就会覆盖消费者正在读的
那一块，症状是偶发画面撕裂，且不报任何错。修法见 `bbb7190`。

它在 T3 下无法被证伪（实测去掉 `Acquire()` 签名一个字节都不变）——
**而 T5 一接上，去掉它就会挂起**：注入"线程不启动"时，主线程在第 3 帧的
`BeginProduce()` 上永远等不到信用。那一次挂起是这条机制在正确工作的证据。

---

## 六、代价（认可它才做）

| 代价 | 说明 |
|---|---|
| 每个子系统都要说清线程归属 | 输入、资源、UI —— 断言就是这份清单的载体 |
| 调试变难 | 断点跨线程、栈不再线性；但断言会把大部分误用挡在发生之前 |
| 帧延迟 +1 | 游戏线程投递、渲染线程消费，画面至少晚一帧 |
| 生命周期变复杂 | 对象不能在游戏线程随手销毁 —— 这正是 `RenderFence` 存在的理由 |
| `--scene` 的验收程序要改 | 它现在同步跑帧循环；`RunScene` 的循环结构要适配 |

最后一条容易被忽略：**探针是渲染线程的第一批用户**，
而它们现在的形状是"同步跑 N 帧然后回读"。这一步的改动量不小。

---

## 七、出处

| 结论 | 来源 |
|---|---|
| UE 命令是 `TUniqueFunction<void(FRHICommandList&)>` | `RenderCore/Public/RenderingThread.h:407` |
| 双缓冲队列 + 换缓冲加锁 | `RenderCore/Private/RenderingThread.cpp:1522-1553` |
| 启动顺序与所有权交接 | `RenderCore/Private/RenderingThread.cpp:620-697` |
| 线程所有权自动化的废弃说明 | `RHI/Public/RHICommandList.h:6018-6023` |
| fence 是 task event，有 `ESyncDepth` | `RenderCore/Public/RenderCommandFence.h`、`RenderingThread.cpp:1036-1108` |
| 归属断言表达"允许集合" | `RHI/Private/RHIResources.cpp:86`、`D3D12RHI/Private/D3D12Buffer.cpp:71` |
| UE 最初没有命令列表层 | [Parallel Rendering Overview](https://dev.epicgames.com/documentation/en-us/unreal-engine/parallel-rendering-overview-for-unreal-engine)，`r.rhicmdbypass` 条目 |
| `r.*` 各开关互相正交 | 同上，Debugging 一节 |
