# 帧层阅读指南（`runtime/frame/`）

> **阅读顺序**：先读 [`docs/engine-architecture-blueprint.md`](../../../../docs/engine-architecture-blueprint.md) §6.1
> （这一层在目标体系里负责什么、要演进成什么形状），再读 `frame_queue.hpp` 的文件头，
> 最后看模板里的四态状态机与不变式。本文只回答「打开这个目录，哪些东西是活的、谁能依赖谁」。

## 这一层在哪、为什么存在

```
engine/source/runtime/
├── core/     基础设施（thread/log/timer）
├── frame/    ← 本文（通用有界帧队列，**不知道载荷是什么**）
└── render/   RHI / renderer / scene / resource / probe
        └── renderer/frame_packet.hpp   ← 载荷 FramePacket 住在这一侧
```

目标体系里 `frame` 位于 `core`（L1）与 `rhi`（L3）之间，是 L2。

**P1a（2026-10-17）完成了载荷与机制的拆分**：

* 第 21 轮把 `frame_packet.{hpp,cpp}` 从 `render/renderer/` 提到独立目录，但文件里
  include 了 `render_object.hpp` / `scene_frame.hpp` —— "通用帧层"反向依赖渲染器
  （S12）。`check_layering.ps1` 把它登记成一条带缺陷号的待迁移边。
* P1a 的拆法：
  * `frame/frame_queue.hpp`：`FrameQueue<Payload, MaxReady>` 模板，只认识
    `Payload`（默认可构造、可赋值），不读它的任何字段；
  * `render/renderer/frame_packet.hpp`：`FramePacket` 载荷 + 一行
    `using FramePacketQueue = Frame::FrameQueue<FramePacket, 1>;`；
  * 依赖只剩 `renderer → frame`，`frame` 只依赖标准库。待迁移边被删除，
    `check_layering.ps1` 的"豁免消失也必须失败"当场抓到了它的腐烂（构建先红）。

## 负责什么

* **`FrameQueue<Payload, MaxReady>`**：有界多槽位帧环（槽位 = `MaxReady + 2`，
  当前 `MaxReady=1` → 3 块）+ **显式四态状态机**
  （`Free / Producing / Ready / Reading`）+ 生产/消费/停止协议。
* **`RenderFence` / `FrameProgress` / `WaitResult`（P1d）**：跨线程等待的
  值类型。`FrameProgress` 区分 `submitted / completed / consumed` 三件事；
  `RenderFence` 是可拷贝的值（目标帧号 + 提交计数），`IsComplete(progress)`
  是纯函数、任意线程可读；阻塞等待在 `EngineRenderContext::WaitForFence`，
  返回 `WaitResult`（`Ok / Timeout / Stopped / Fatal`）。于是"等超时了"
  不再只打印一行，而是**调用方必须处理**的结果（B5）。
* **帧同步的可观测量**：`FramesBehind()` / `MaxFramesBehind()` / `WaitMicros()` /
  `WaitCount()` / `InvariantViolationCount()` / `OutOfOrderCount()`。
* **不变式与可证伪注入开关**：四条状态上界 + `Ready 数 == published - consumed`
  交叉判据；`kInjectSlotInvariantViolation` 是编译期常量，打开必须让进程失败。
* **帧序判据**：队列自己在 `Publish()` 写每槽的发布序号（P1a 之前读载荷的
  `frame_index`，那让通用队列知道载荷字段），消费侧按 +1 校验 FIFO。

## 不负责什么

* **不碰 RHI**：不创建设备/资源、不录制命令、不提交。载荷里的句柄只是被搬运的数据。
* **不决定"这一帧画什么"**：载荷内容由 renderer 定义；队列只管搬运与同步。
* **不管线程生命周期**：渲染线程的创建/停止归 `EngineRenderContext`；本层只提供等待/唤醒协议。
* **不做排队策略**：满时生产者等一块 `Free`（不丢帧、不排序、不区分优先级）。

## 依赖方向（P1a 之后）

* `renderer → frame`：单向。`frame` 不 include 任何 `render/` 头（`check_layering.ps1`
  的 `frame → *` 规则会拦住它；P5b 之后 layering 的**待迁移边为 0**：内容不再构造窗口/渲染上下文）。
* 反例自检：`frame/frame_queue.hpp` 里出现 `#include "runtime/render/..."` 即构建失败。

## 文件速查

| 文件 | 内容 |
|---|---|
| `frame_queue.hpp`（约 800 行） | 模板 `FrameQueue<Payload, MaxReady>`：`kSlotCount = MaxReady + 2`、`SlotState`、`SlotStateName`、可证伪开关、`Initialize/BeginProduce/Publish/TryConsume/WaitForPacketOrStop/ReleaseSlot/WakeAll/WaitForAllConsumed`、全部诊断量；真值 `m_slot_state[]`、“发布序号 `m_publish_sequence[]`”。 |
| `render_fence.hpp`（约 180 行，P1d） | `FrameProgress`（submitted/completed/consumed）、`WaitStatus`、`WaitResult`（`ok()`/`frame_number`/`waited_ms`）、`RenderFence`（`IsComplete`/`FramesBehind`/`FrameNumber`）。纯值类型，无锁无 CV —— 阻塞等待在 `EngineRenderContext::WaitForFence`。 |
| `input_snapshot.hpp`（P5a / D16） | 一帧的**不可变输入快照**：`InputKey`/`InputMouseButton` 抽象枚举、`down/pressed/released`（边沿语义）、鼠标绝对位置 + 帧位移 + 滚轮、失焦标记。**没有任何 OS/平台头** —— 宿主（`input/`）负责把 GLFW/Win32 事件翻译成它，内容只消费它。 |
| `../render/renderer/frame_packet.hpp`（载荷） | `FramePacket`：`kMaxObjects=1024`、`kMaxFrameSlots=4`、每 slot 的常量缓冲/BindGroup 句柄数组、`RenderObject objects[]`、resize 请求、`frame_index`；以及 `using FramePacketQueue = Frame::FrameQueue<FramePacket, 1>;`。 |

## 关键概念（读代码前先知道）

* **显式四态是第一真值**：`m_slot_state[]` 唯一决定"谁持有哪一块"；其他计数是
  缓存/诊断量，控制流不得依赖推导式状态（第 4/15 轮各产生过 ~600 次假阳性）。
* **不变式**：至多 `MaxReady` 块 `Ready`、至多一块 `Reading`、二者不重合、至多一块
  `Producing`，且 `Ready 数 == published - consumed`。违约打印
  `SLOT INVARIANT VIOLATED`（正常运行时零输出）并置 fatal。
* **可证伪注入**：`kInjectSlotInvariantViolation` 是**编译期常量**。
  实测（P1a 拆分后）：`--scene --render-mode threaded` 注入打开 → exit 1 +
  `INJECTED VIOLATION` + `SLOT INVARIANT VIOLATED`；恢复后全绿。
  *immediate 模式不经过队列（直接写 `m_immediate_packet`），所以注入它不会触发 ——
  这是两种模式的真实差异，不是检查失效。*
* **等待都有理由**：生产者等"目标槽 `Free` 且 `ReadyCount < MaxReady`"；消费者用
  `WaitForPacketOrStop(100ms)` 的超时分支做 `STARVATION` 诊断；停止请求唤醒挂起线程。
* **信用设施已删除**：`CountedSemaphore` 与 `ReturnAllCredits` 在 P1a 中整体删除
  （S04）；背压由四态状态机提供，不依赖任何"归还"动作。

## 边界检查覆盖

`engine/cmake/check_rhi_boundary.ps1` 把 `frame/` 纳入**公共层**检查
（第 21 轮教训：提层后文件掉出检查范围 = 从未被检查）。公共层实测 **37 个文件**
（含本层 4 个：`frame_queue.hpp` / `render_fence.hpp` / `input_snapshot.hpp` / `engine_runtime_context.hpp`），
探针层 16、验收代码层 6；另有 `scripts/check_layering.ps1`
检查层依赖方向。规则见 `engine/cmake/README.md`。

## 状态与演进（第 16–22 轮 → P1a）

* 第 16 轮：显式四态 + 状态计数不变式（第一次真正触发的不变式）。
* 第 17 轮：全局谓词修正 + 停止唤醒 → 间歇失败归零（`f41b6c0`）。
* 第 18 轮：把"等"变成可观测的量（`WaitCount` / `WaitMicros` / `FramesBehind`）。
* 第 19–20 轮：FIFO 环两次尝试，均未落地（失败点是 `produce_index` 与 `ready_head` 双游标分叉）。
* 第 21 轮：提成 `runtime/frame/` + 加可证伪注入开关；第 22 轮：删调试遗留与死代码。
* **P1a（2026-10-17）**：队列模板化（`FrameQueue<Payload, MaxReady>`）+ 载荷移回
  `render/renderer/frame_packet.hpp`；`frame → renderer` 待迁移边删除；包大小/槽位数/
  四组合签名逐字节不变。
* 完整记录：`docs/architecture-refactor-plan.md` §13–§17；当前状态摘要见 `docs/roadmap.md` §3。

> **本层没有自己的进度表，也不写"下一步"。** 状态权威是 `docs/roadmap.md` §3；
> "下一步"只有 `docs/roadmap.md` §4.2 一处（见蓝图 §12.1 的文档职责表）。
