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
固定线程，但 UE 的 `D3D12Buffer.cpp:71` 表明那是错的——它断言的是
`IsInRHIThread() || IsInRenderingThread()`，因为**允许集合会随配置变化**。

```cpp
enum class ThreadAffinity
{
    Any,               // 只读查询：任意线程
    RenderOnly,        // 帧生命周期、命令列表获取
    RenderOrRHI,       // 资源创建/销毁：将来加了并行录制后允许集合会扩大
};
```

断言**只在 Debug 生效**，零 Release 成本。落在 `Device` 的每个方法入口。

**为什么现在就能做、而且现在必然全绿**：所有调用目前都在主线程。

**它的真正价值在第 4 步**：加渲染线程时，它会**立刻指出哪些调用点需要搬**——
而这正是最花时间、最容易漏的部分。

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

---

## 五、分期落地（每步可单独验证）

| 步 | 做什么 | 怎么验证 |
|---|---|---|
| **1** | 线程归属契约 + Debug 断言（`ThreadAffinity` 枚举） | 现有全部测试仍绿；断言**不该触发**（现在全在主线程） |
| **2** | 内容创建回调 + 初始化时序搬迁 | `--scene` 像素**逐字节不变**（纯搬迁） |
| **3** | `FramePacket` + 双缓冲队列，**先在单线程下跑通** | `--scene` 像素不变 —— 队列在单线程下必须与原路径**逐字节等价** |
| **4** | 真起渲染线程 | 帧率、`FrameStats`、像素全不变；外加负向断言（故意从错误线程调 → 必须报错） |

**第 3 步是去风险的核心手法**：先在单线程下把 packet 路径跑通，再上线程。
这样"多线程引入的 bug"与"packet 化引入的 bug"能**分开定位**。

否则第 4 步一旦出问题，你会同时怀疑两件事。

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
