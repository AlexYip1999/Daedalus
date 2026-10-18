# 帧层阅读指南（`runtime/frame/`）

> **阅读顺序**：先读 [`docs/engine-architecture-blueprint.md`](../../../../docs/engine-architecture-blueprint.md) §6.1
> （这一层在目标体系里负责什么、要演进成什么形状），再读 `frame_packet.hpp` 的文件头，
> 最后看 `frame_packet.cpp` 的状态机与不变式。本文只回答「打开这个目录，哪些东西是活的、谁能依赖谁」。

## 这一层在哪、为什么存在

```
engine/source/runtime/
├── core/     基础设施（thread/log/timer）
├── frame/    ← 本文（帧包 + 帧同步原语）
└── render/   RHI / renderer / scene / resource / probe
```

第 21 轮（`ef2008d`）把 `frame_packet.{hpp,cpp}` 从 `render/renderer/` 提成独立目录。

* **为什么不留在 `renderer/`**：它是「帧原语」，不属于渲染器的一部分；目标体系里位于
  `core`（L1）与 `rhi`（L3）之间，是 L2。
* **为什么不放进 `core/`**：`frame_packet.hpp` 当前 `#include` 了 `render_object.hpp` 与
  `scene_frame.hpp` —— 两个**渲染层类型**。移进 `core/` 会让 `core` 依赖 `render`（反向依赖）。
* 目标目录结构与迁移纪律见蓝图 §4.5；依赖矩阵见蓝图 §4.2。

## 负责什么

* **`FramePacket`**：一帧的**全部内容**（纯 POD、定长）。对象数组 + 每个 frame slot 一份的
  常量缓冲/BindGroup 句柄数组（`kMaxFrameSlots = 4`）。它只是数据，句柄的意义由 renderer 决定。
* **`FramePacketQueue`**：有界多槽位帧包环（`kSlotCount = 3`）+ **显式四态状态机**
  （`Free / Producing / Ready / Reading`）+ 生产/消费/暂停/停止协议。
* **帧同步的可观测量**：`FramesBehind()` / `WaitMicros()` / `WaitCount()`；
  不变式检查（正常路径零输出）与**可证伪注入开关** `kInjectSlotInvariantViolation`。

## 不负责什么

* **不碰 RHI**：不创建设备/资源、不录制命令、不提交。包里的句柄只是被搬运的数据。
* **不决定"这一帧画什么"**：载荷内容由 renderer 定义；队列只管搬运与同步。
* **不管线程生命周期**：渲染线程的创建/停止归 `EngineRenderContext`；本层只提供等待/唤醒协议。
* **不做排队策略**：满时生产者等一块 `Free`（不丢帧、不排序、不区分优先级）。

## 依赖方向（当前有已知的双向依赖）

* 当前：`renderer/` 使用 `frame/`；但 `frame_packet.hpp` include 了两个 `renderer/` 头
  （载荷类型）→ **双向依赖**，属于要消除的已知问题（蓝图 §6.1 第 7 点、P1 计划）。
* 目标形状：队列原语（模板 `FrameQueue<Payload, MaxReady>`）留在 `frame/`，
  载荷 `FramePacket` 留在 `renderer/`，一行 `using FramePacketQueue = Frame::FrameQueue<FramePacket, 1>;` 会合
  —— 之后依赖只剩 `renderer → frame`，`frame` 只依赖 `core`。

## 文件速查

| 文件 | 内容 |
|---|---|
| `frame_packet.hpp`（583 行） | `FramePacket`（:60）、`kMaxFrameSlots = 4`（:69）、`kSlotCount = 3`（:203）、`SlotState`（:221）、`FramePacketQueue`（:231）、`PacketBytes()`（:252）、`FramesBehind/WaitMicros/WaitCount`（:288–:295）；状态真值 `m_slot_state`（:505） |
| `frame_packet.cpp`（873 行） | `kInjectSlotInvariantViolation`（:22）、`CheckSlotInvariant`（:81）、`BeginProduce`（:256）、`Publish`（:384）、`TryConsume`（:539）、`WaitForPacketOrStop`（:549）、`ReleaseSlot`（:681）、`WaitForAllConsumed`（:717）、`TakeReadyLocked`（:745） |

## 关键概念（读代码前先知道）

* **显式四态是第一真值**：`m_slot_state[]` 唯一决定"谁持有哪一块"；`m_has_ready`/`m_ready_index`
  是历史派生量（第 16–17 轮的注释解释了为什么旧的推导式状态会漂移）。
* **不变式**：至多一块 `Ready`、至多一块 `Reading`、二者不重合。违约打印
  `SLOT INVARIANT VIOLATED`（正常运行时零输出）。
* **可证伪注入**：`kInjectSlotInvariantViolation` 是**编译期常量**（OFF 0 次 / ON 2400 次）。
  不要改成环境变量 —— 门控本身会扰动时序（本项目有实测教训）。
* **等待都有理由**：生产者等"这一块 `Free` 且没有待取的包"；消费者用
  `WaitForPacketOrStop(100ms)` 的超时分支做 `STARVATION` 诊断；停止请求会唤醒挂起线程（第 17 轮修复）。
* **信用设施是历史遗留**：`CountedSemaphore::Release()/Available()` 仍被队列调用，
  但 `Acquire()` 已在第 22 轮删除；整体待清理（`architecture-refactor-plan.md` §17）。

## 边界检查覆盖

`engine/cmake/check_rhi_boundary.ps1` 已把 `frame/` 纳入**公共层**检查
（第 21 轮教训：提层后文件掉出检查范围 = 从未被检查）。公共层实测 **27 个文件**
（含本层 2 个），探针层 13 个。规则见 `engine/cmake/README.md`。

## 状态与演进（第 16–22 轮）

* 第 16 轮：显式四态 + 状态计数不变式（第一次真正触发的不变式）。
* 第 17 轮：全局谓词修正 + 停止唤醒 → 间歇失败归零（`f41b6c0`）。
* 第 18 轮：把"等"变成可观测的量（`WaitCount` / `WaitMicros` / `FramesBehind`）。
* 第 19–20 轮：FIFO 环两次尝试，均未落地（第 20 轮失败点是 `produce_index` 与 `ready_head` 双游标分叉）。
* 第 21 轮：提成 `runtime/frame/` + 加可证伪注入开关；第 22 轮：删调试遗留与死代码。
* 完整记录：`docs/architecture-refactor-plan.md` §13–§17；当前状态摘要见 `docs/roadmap.md` §3。

> **本层没有自己的进度表，也不写"下一步"。** 状态权威是 `docs/roadmap.md` §3；
> "下一步"只有 `docs/roadmap.md` §4.2 一处（见蓝图 §12.1 的文档职责表）。
