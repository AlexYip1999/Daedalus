# Daedalus 目标体系蓝图（2026-10-17）

> **这份文档回答什么**：Daedalus 要成为什么样的引擎、它的完整体系长什么样、每一层为什么这样切、
> 我们"比 UE 更好"具体指什么（并且怎么验证）、以及从今天走到那里按什么顺序。
>
> **本文的角色（重要）**：
> - **蓝图 = 目标体系的唯一真源**（What / Why / 依赖顺序）；本文不写"哪一天做什么"。
> - **`docs/roadmap.md` = 排期的唯一真源**（When / 下一步）；它记录当前处于哪个阶段、下一步是什么。
> - `docs/architecture-defect-registry.md` = 缺陷与验证纪律的唯一真源；`docs/architecture-refactor-plan.md` = 技术债与历史轮次台账（不是排期）。
> - 各设计文档（`rendering-pipeline-design.md`、`render-thread-design.md`、`renderer-layer-proposal.md`、`material-abstraction-layers.md`、`ue-*.md`）= 证据与理由，不再各自声称"下一步"。
>
> **基线**：HEAD `f71ac29`（2026-10-07），工作树干净。所有"现状"数字来自 2026-10-17 的实测审查
> （`docs/engine-review-2026-10-17.md` + `build/review-2026-10-17/` 五份证据）。
> **设计证据**（会话内产出，未入库）：`build/architecture-2026-10-17/ue-reference-sheet.md`、
> `frame-rhi-target.md`、`renderer-content-target.md`；本文按需引用，未复述全部细节。
> **标注**：【UE 事实】= 仓库文档已核实的 UE 机制（给文档出处）；【我们的设计】= 本文决定；
> 【推断】= 有依据未实测；【现状】= HEAD 代码事实（给文件:行号）。

---

## 0. 结论摘要（先读这一节）

1. **"完整体系"在本项目的定义是"十个轴都成立"，不是"功能对标 UE"。**
   十个轴：帧模型与线程、资源与生命周期、RHI 抽象与后端、渲染执行（pass/RDG）、材质/PSO/绑定、
   内容/资产、宿主/窗口/输入、诊断/可观测、验证/CI/基线、文档/排期/缺陷治理。
   今天的现实：第 1/2/3/4/10 轴有明显缺口，第 5/6/7/8/9 轴是"半成品或没有"。
2. **"比 UE 更好"被定义成六条可检验的判据，而不是口号**：
   ① 可验证密度（每条不变量都能注入失败）、② 公共接口可收敛（预算 + 无预留面）、
   ③ 边界机械保证（零平台宏/零后端类型泄漏/层方向检查）、④ 状态与数字单一真源、
   ⑤ 等待与失败显式传播（没有 `void` 无界等待）、⑥ 声明式执行（pass 拓扑可静态枚举、屏障/剔除可数）。
   我们**不与 UE 比**平台覆盖、功能广度、性能上限、编辑器生态——那需要 Epic 的团队与十年。
3. **UE 对齐分三级**：A 级直接对齐（FRenderCommandFence 语义、FramesInFlight、显式所有权交接、
   DeviceCaps、RDG 的声明/屏障/剔除、GameEngine 拥有窗口、材质实例）；B 级对齐但更严格/更小
   （POD 帧包代替 lambda、句柄+世代代替引用计数、单一 CommandList、API 预算、线性 RDG 无重排/别名）；
   C 级明确不抄（全局收尸队列、宏反射、命令式 pass、平台宏、静态 MDC 缓存、双形态命令列表、RDG 关校验）。
4. **体系结构定为七层 + 两个横切面**：`core → platform → frame → rhi → renderer → content → host`，
   横切：diagnostics（可观测）、verification（验证与基线）。依赖方向由脚本机械检查，不靠约定。
5. **上一轮审查的每个问题都有 UE 对齐解法与阶段归属**（§7 映射表，40+ 条）：
   帧同步问题 → UE fence/FramesInFlight 语义 + 单一状态真值；RHI 问题 → UE 的设备状态/帧结果/上传批/能力分层
   + 我们的接口预算；渲染器问题 → UE RDG 的线性子集 + 声明式 pass；宿主问题 → UE 的"引擎拥有窗口/输入"；
   文档问题 → 单一真源 + 数字自动校验。
6. **落地分七个阶段（P0–P6），每个阶段自带判据与回退**：
   P0 判据与文档收口（约 3 天）→ P1 体系骨架（约 2 周）→ P2 渲染器成型（约 1.5 周）→
   P3 RDG-lite（约 2–3 周）→ P4 内容管线（约 1.5 周）→ P5 宿主/输入（约 1–2 周）→ P6 工程化收口（并行）。
   每阶段硬门禁：四组合签名 `43699/877901/0/6` 不变 + 全部探针绿 + 新增判据"注入必红、恢复必绿"。
7. **需要你拍板的只有 8 组**（§11）。其中真正影响"接口会不会改两次"的是：
   **窗口归属（D5：Engine 拥有窗口 + input 一起做）**、**RHI 加厚范围（D3：先最小包）**、
   **延迟预算（D2：MaxReady=1/2）**、**文档接线（D8：蓝图=目标真源、roadmap=排期真源）**。

---

## 1. 定位：这个引擎要成为什么

### 1.1 目标

一个**以"理解游戏引擎架构"为目标、以渲染为纵轴、但体系完整**的 C++17 教学/研究型引擎：

- **纵轴深**：RHI 双后端（D3D12 / Vulkan）、帧模型、渲染图、材质/PSO、内容管线，每一层都能讲清
  "为什么这样切、UE 怎么做、我们怎么验证"。
- **横轴完整**：平台/窗口/输入/资产/诊断/测试/文档，不是一个渲染 demo 加几个探针。
- **证据驱动**：每个设计决定都有可复跑判据；失败尝试入档（这是本仓库最值钱的资产）。
- **明确边界**：不做音频/物理/脚本/编辑器/网络/大世界；不追求平台覆盖与性能上限。

### 1.2 "完整"的十个轴（本蓝图的验收对象）

| # | 轴 | 现状（HEAD） | 目标（本蓝图） | 阶段 |
|---|---|---|---|---|
| 1 | 帧模型与线程 | 双模式可用；状态有 5 个重复字段、判据不可证伪、信用机制已死 | FrameContext 单一真源；环形队列 MaxReady 参数化；四态单一状态真值；fence 有界可观测 | P0/P1 |
| 2 | 资源与生命周期 | 句柄+世代、per-slot 退役已好；跨帧初始状态/帧外提交不可表达 | 句柄+世代保留；buffer 状态写回、上传批、统一退役契约 | P1/P6 |
| 3 | RHI 抽象与后端 | 1:9.18；真薄/虚胖/违约三形态并存；边界检查有盲区 | 公共 API 预算 ≤66；补 7 项"真薄"；删 4 类"虚胖"；边界 v2 + 层方向检查 | P0/P1 |
| 4 | 渲染执行 | 一帧 1 pass、命令式；无 pass 列表数据结构 | M6a 数据驱动多 pass → M7a 声明读写+自动屏障 → M7b 死 pass 剔除（线性、无重排/别名） | P2/P3 |
| 5 | 材质/PSO/绑定 | Material 刚完成；无模型实例；PSO KPI 无数字 | MaterialLibrary + MaterialInstance；PSO KPI 四指标；布局工厂单一真源；绑定分区固定 | P2 |
| 6 | 内容/资产 | 场景硬编码；glTF 零代码；json 子模块未接入 | Scene 数据模型（TRS+persistent_id）；glTF 最小子集；资产路径约定 | P4 |
| 7 | 宿主/窗口/输入 | 窗口职责倒置；input 空壳；resize 有 aspect/竞争缺陷 | Engine 拥有 WindowSystem/InputSystem；input 帧快照状态机；resize 单一意图通道 | P5 |
| 8 | 诊断/可观测 | 有 FrameStats/统计，但无机器可读结果行、无不变式计数 | `DAEDALUS_RESULT` 单行协议；不变式计数；注入开关矩阵 | P0/P6 |
| 9 | 验证/CI/基线 | 探针即测试很好；无单测/CI；acceptance 巨石无超时；空判据存在 | L0–L4 分层；headless unit-probe；CI；acceptance 拆分+超时；baseline.json 单一基线源 | P0/P6 |
| 10 | 文档/排期/治理 | 文档质量高但状态断裂带、两处"下一步"、数字过期 | 蓝图/roadmap/registry/refactor-plan 职责固定；数字自动校验；历史段标注 | P0 |

### 1.3 设计原则（"框架更完美"的七个操作定义）

| # | 原则 | 含义 | 机械检查 |
|---|---|---|---|
| P1 | **单一真源 + 派生** | 每类状态只有一个权威表示；派生量不存储 | 重复状态字段 grep/评审；`FrameContext` 断言 |
| P2 | **显式优于隐式** | 同步、所有权、等待、失败都必须被表达出来，不靠"约定" | 无 `void` 无界等待；错误有 token；状态有计数 |
| P3 | **类型与预算约束接口** | 形状错误在类型上不可表达；公共接口有预算 | `CommandList` 无 `Create*`；纯虚 ≤66；api-budget 行 |
| P4 | **判据先行、可证伪** | 每条检查都有注入方式，且影响退出码 | 注入矩阵；`kInject*` 编译期常量 |
| P5 | **单向依赖、机械检查** | 层方向由脚本强制，不靠评审 | `check_layering.ps1`（新增） |
| P6 | **数据驱动拓扑** | "这一帧有哪些 pass/物体"能从数据结构静态枚举 | pass 列表进 `FramePacket`；无拓扑 `if` |
| P7 | **文档即契约、可自动校验** | 文档不手写易漂移的数字；状态只有一处权威 | `check_docs_numbers.ps1`（新增）；文档职责表 |

---

## 2. "比 UE 更好"的定义（可检验，不是口号）

### 2.1 六个维度 + 当前值/目标值

| # | 维度 | 含义 | 当前值（HEAD） | 目标值 | 证明方式 |
|---|---|---|---|---|---|
| **B1** | **可验证密度** | 每条不变量/判据都能"注入即失败"并影响退出码 | selftest 16 条有注入；帧同步不变式**无人消费返回值**、验收不 grep；空判据 ≥3 处 | 所有不变量进清单且 100% 带注入；注入构建 exit≠0 | 注入矩阵表；CI 跑注入配置 |
| **B2** | **接口可收敛** | 公共接口是被管理的资产，不是只增不减 | 61 纯虚；3 类无实现/无消费者的"虚胖"面；`--dump-psos` 等悬空引用 | 纯虚 ≤66 + 删除纪律（B1–B7）+ 无预留面 | `--contract` 打印 api-budget；grep 删除项零命中 |
| **B3** | **边界机械保证** | 后端/平台/层方向错误在构建期失败 | 0 平台宏 ✅；后端类型零泄漏 ✅；但**层方向不检查**、`engine/test` 不在范围、caps 不对称 | 边界 v2 八条补丁：test 层/相对路径/缺失目录/块注释/cast/计数基线/层方向/caps | `check_rhi_boundary.ps1` + `check_layering.ps1` 注入测试 |
| **B4** | **状态与数字单一真源** | 同一概念只有一处权威 | 帧号 3 份、slot 状态 5 个重复字段、文档数字多处手写 | FrameContext 唯一；slot 状态唯一；`baseline.json` 唯一基线数字 | `I13` 断言；`check_docs_numbers.ps1` |
| **B5** | **等待与失败显式传播** | 没有静默等待/静默失败 | `WaitForRenderedFrames` 返回 void（2×10s 超时不传播）；`Suspend` 超时 void；drain 超时只打印 | 所有等待返回 `WaitResult`；超时计数；调用方必须处理 | 阻塞等待审计表；注入超时 → exit≠0 |
| **B6** | **声明式执行** | pass 拓扑由数据决定，可静态枚举、可计数 | 一帧 1 pass、命令式；pass 列表不存在 | `FramePacket::passes[]`；RDG-lite 自动屏障；barrier/cull 计数可断言 | `pass_count`/`barrier_count`/`culled_pass_count`；"无拓扑 if" 评审清单 |
| **B7** | **诚实与可回溯**（附加） | 失败尝试、未验证项、UE 对照都入档 | 本仓库已做得很好（这是相对 UE 的优势） | 保持：每阶段失败尝试入档；每条 UE 事实带出处 | 文档审查；registry 历史 |

### 2.2 我们**不**与 UE 竞争的四个维度（写清，防止目标膨胀）

1. **平台与功能广度**：UE 覆盖 PC/主机/移动、编辑器、Slate、资产热重载——需要团队与十年。
2. **性能上限**：Nanite/Lumen/GPU-driven/并行录制都不在本项目射程；我们做"可理解的正确性"。
3. **美术与内容生态**：没有美术、没有材质图编辑器 → 不做宏反射/材质图/资产注册表。
4. **引擎即产品**：不做向后兼容、不做 ABI 稳定、不做多项目发行。

> 一句话：**UE 是"功能与规模"的参照，我们是"结构与可验证性"的参照；"更好"只在后者成立。**

---

## 3. UE 参考系：继承、对齐但不同、明确不抄

### 3.1 A 级——直接对齐（语义继承）

| UE 机制 | UE 的做法（仓库文档事实） | 我们的目标形状 | 阶段 |
|---|---|---|---|
| **跨线程等待语义** | `FRenderCommandFence`：`BeginFence()` 只插入标记，`Wait()` / `IsFenceComplete()` 分离，且有同步深度（RenderThread/RHIThread/Swapchain）（`render-thread-design.md:130-159`） | `RenderFence`：`Begin/Wait(timeout)/IsComplete/FramesBehind/MaxFramesBehind/TimeoutCount`，两档深度（RenderDone 强制、GpuDone 可选） | P1 |
| **FramesInFlight** | 游戏线程最多领先 GPU 2–3 帧；有界队列满时游戏线程会等（`ue-rhi-critique-and-mini-engine-design.md:198` 引 Vulkan-Tutorial 理由；`render-thread-design.md:444` 记录"领先 > 1 是净损失"） | GPU 侧 `FramesInFlight=2`；CPU 帧包环 `MaxReady` 独立参数（默认 1，可选 2 并记录 +1 帧延迟） | P1 |
| **所有权交接** | 起渲染线程是一次显式交接：排空 → 交所有权 → 起线程 → 等它真的在跑（`render-thread-design.md:108-128`） | `ContextState` 单状态机 + 启动顺序断言 + `Suspend/Resume` 返回 bool | P1 |
| **线程归属 = 允许集合** | `IsInRenderingThread()` / `!IsInRHIThread() && !IsInRenderingThread()` 两档（`render-thread-design.md:95-106`） | 设备所有者语义 + 逐入口断言 + 暂时无 RHI 线程（明确不做） | P1 |
| **能力查询走数据结构** | UE 的 `GRHISupports*`/平台宏是反例；现代 API 用 caps（`ue-and-modern-api-correspondence.md:236-255`） | `DeviceCaps` 分 A/B/C 三层 + "上层不得假定"规则 + caps-tier 机械检查 | P1 |
| **RDG 的声明式执行** | RDG 在 RHI 之上：pass 声明读写 → 自动屏障 → 剔除（`ue-rhi-critique-and-mini-engine-design.md:57-69`；`ue-critique-and-our-roadmap.md:50-52`） | M7a/M7b：线性、无重排、无别名；pass 列表是帧包内定长数组，不另造图 | P3 |
| **GameEngine 拥有窗口/输入** | `GameEngine` + `GameViewportClient` + `PlayerInput`（仓库文档未展开 UE 细节——**标【推断】/未核实**，只对齐"引擎拥有平台"这一职责） | Engine 拥有 `WindowSystem`/`InputSystem`/`Tick`；内容只收 native handle + FrameContext | P5 |
| **材质实例** | UE 的 `UMaterial`/`UMaterialInstanceDynamic` 分层；我们文档结论：只有"运行期材质实例"层现在有依据（`material-abstraction-layers.md:95-121`） | MaterialLibrary（模板=PSO+layout）+ MaterialInstance（set 2 参数），无反射/无材质图 | P2 |

### 3.2 B 级——对齐但更严格/更小（这是"比 UE 更好"的主战场）

| 机制 | UE 的形状（仓库文档事实） | 我们的形状 | 为什么更好 | 阶段 |
|---|---|---|---|---|
| **跨线程传参** | 传 lambda：`TUniqueFunction<void(FRHICommandList&)>`，任意闭包（`render-thread-design.md:44-66`） | 传固定 POD `FramePacket`：无堆分配、可校验、可静态枚举 | 可验证/可 headless 测试；缺点是不支持任意时刻 enqueue——我们不需要 | P1 |
| **资源生命周期** | 引用计数 + 全局两级延迟删除队列，实测 `GatherResourcesToDelete` 每帧 >5ms（`ue-rhi-critique-and-mini-engine-design.md:10-16`） | `Handle{index, generation}` + per-frame-slot 退役数组；N-buffering 即"何时安全"的判据（`rendering-pipeline-design.md:92-137`） | 没有全局收尸热点；悬垂句柄可检测；"谁持有"与"GPU 还在用"分离 | 已有 ✅ |
| **命令列表形态** | Immediate/Deferred 双形态 + RHIThread 翻译层 + `r.rhicmdbypass` 逃生舱（`:35-45`） | 只有一个 `CommandList`，无 `Create*`（类型强制创建/录制分离） | 形状错误不可表达；没有逃生舱 | 已有 ✅ |
| **PSO 与绑定** | 换 PSO 作废 shader 绑定（RDG 文档原话，`rendering-pipeline-design.md:147-168`） | PSO 与 `PipelineLayout` 分离；set 0/1/2/3 按更新频率分区 | 换 PSO 不用重绑 set；减少切换开销 | 已有 ✅ |
| **后端依赖隔离** | 平台条件编译 + `PlatformCreateDynamicRHI()` + 全局开关（`:256-282`；注意 A1：文档说"静态自注册"，代码是显式注册 `device.hpp:271-281`） | 运行时注册表 + 边界脚本 + 层方向检查 +（可选）链接级 target 隔离 | 泄漏在构建期 FAIL；可关单后端 | P1/P6 |
| **公共接口规模** | `IRendererModule` 90 个纯虚跨 9 类职责；RHI 侧 ~60 个 `FRHICommand*`（`ue-critique-and-our-roadmap.md:48`；`ue-rhi-critique:47-49`） | 61 纯虚 + **预算上限 66** + 删除纪律 + 每条新增四件套 | 接口是"被管理的资产"；无预留面 | P1 |
| **RDG 范围** | 19,600 行、62 条校验规则、重排/别名/并行（`ue-critique-and-our-roadmap.md:52`） | 线性子集：声明读写 + 自动屏障 + 死 pass 剔除；不做重排/别名/瞬态/并行 | 为 2–4 个 pass 服务的最小图；每个计数都可断言 | P3 |

### 3.3 C 级——明确不抄（UE 被本仓库文档批评的形状）

| 不抄的形状 | 为什么（文档出处） | 我们对应的纪律 |
|---|---|---|
| 全局延迟删除队列 + 引用计数 | `ue-rhi-critique-and-mini-engine-design.md:10-16`：实测每帧 >5ms，且回答不了"GPU 还在用吗" | 句柄+世代 + per-slot 退役 |
| Immediate/Deferred 双形态、RHIThread 翻译层 | `:35-45`：为兼容旧代码与并行翻译付的税 | 单一 `CommandList`；渲染线程只做"换线程执行"，不做 RHIThread |
| 宏反射 / `SHADER_PARAMETER_STRUCT` | `:47-55`、`material-abstraction-layers.md:178-198`：为热重载/permutation 付税，我们无此需求 | 显式句柄绑定；无反射；Debug 反射只做**校验**（可选） |
| 命令式 pass 编排（2,220 行 `Render` / 197 个 if） | `ue-critique-and-our-roadmap.md:48,72`：不存在描述"本帧 pass 列表"的数据结构 | pass 列表进 `FramePacket`；`RenderOnce` 单循环零拓扑判断 |
| 能力开关散落（302 次能力/31 处平台 ifdef/500+ 分支） | `ue-critique-and-our-roadmap.md:53,73` | `DeviceCaps` 结构体 + caps-tier 检查 + 零平台宏 |
| 静态 MDC 缓存阻止按视图变化 | `ue-critique-and-our-roadmap.md:75`：一次为性能做的数据结构选择变成功能边界 | 不做跨帧 draw command 缓存（`renderer.hpp:9-15` 已写明） |
| RDG 并行时直接关掉资源校验 | `ue-critique-and-our-roadmap.md:78`："优化等级与安全等级反相关，设计上可疑" | 不做并行录制；校验永远开 |
| 无界"预留"接口/类型 | 我们的缺陷审查：`FenceHandle`/`TextureView`/Compute 词汇零实现 | B4 禁止预留面；删除纪律 |

---

## 4. 目标体系总图

### 4.1 七层 + 两个横切面

```
                    ┌──────────────── 横切：Diagnostics（可观测/结果行/注入计数）
                    │                 Verification（L0–L4 验证 / 基线 / CI）
                    ▼
  L6  Host         Engine / WindowSystem / InputSystem / Viewport / Tick
  L5  Content      Scene 数据模型 / Asset（glTF）/ MaterialLibrary（CPU 侧）
  L4  Renderer     FramePacket(pass 列表) / RenderGraph(RDG-lite) / Passes / Material·Mesh 池
  L3  RHI          Device / CommandList / Resources / Descriptors / SwapChain / Caps·Status
  L2  Frame        FrameContext / FrameQueue<Payload,MaxReady> / RenderFence / Progress
  L1  Core         thread / log / time / math / containers（无渲染、无帧概念）
  L0  Platform     window+input 的 OS 适配（glfw/win32）——唯一允许 OS 头的地方
       + Backends  rhi/d3d12、rhi/vulkan —— 唯一允许后端类型的地方
```

### 4.2 依赖矩阵（单向；`✗` = 脚本必须拦下）

| 从 \ 允许 include | core | platform | frame | rhi 公共 | renderer | content | host | 后端私有 |
|---|---|---|---|---|---|---|---|---|
| core | — | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ |
| platform | ✓ | — | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ |
| frame | ✓ | ✗ | — | ✗ | ✗ | ✗ | ✗ | ✗ |
| rhi 公共 | ✓ | ✗ | ✗ | — | ✗ | ✗ | ✗ | ✗（后端私有只被自己 .cpp include） |
| renderer | ✓ | ✗ | ✓ | ✓ | — | ✗ | ✗ | ✗ |
| content | ✓ | ✗ | ✓ | ✓ | ✓ | — | ✗ | ✗ |
| host | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | — | ✗ |
| test/probe | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓（允许 `BackendApi` 名字，仍禁止后端类型） |

> **说明**：`renderer` 依赖 `frame` 是单向的——`frame/` 必须是**载荷无关的通用原语**；
> 当前 `frame_packet.hpp` include 渲染层类型造成的双向依赖在 P1 消除（§6.1）。
> `platform` 与 `host` 的物理目录可以后迁（`window/` + `input/` + `engine.*` 逐步归位），
> 但**方向检查先上**：方向错即 FAIL，比搬家更便宜、更早拿到收益。

### 4.3 八层职责与所有权

| 层 | 拥有什么 | 不拥有什么 | 关键接口 | 阶段 |
|---|---|---|---|---|
| **Core** | 线程原语、日志、时间、数学、容器 | 任何渲染/帧/window 概念 | `thread_id`/`ThreadAffinity`/`Log` | 已存在，保持薄 |
| **Platform** | OS 窗口、原生输入事件、原生句柄 | 引擎循环策略、渲染 | `WindowSystem`（Create/Poll/Size/SetTitle） | P5 |
| **Frame** | 帧身份（FrameContext）、帧包环、fence、progress、暂停/停止协议 | 任何 RHI/渲染类型；"这一帧画什么" | `FrameQueue<Payload,MaxReady>`、`RenderFence`、`FrameProgress` | P1 |
| **RHI** | 设备、命令列表、资源、描述符、交换链、能力/状态、帧外提交 | 隐式状态跟踪、RDG、线程策略 | `Device`、`CommandList`、`diagnostics.hpp` | P1 |
| **Renderer** | 帧包载荷、pass 列表、RDG-lite、材质/网格池、绘制提交 | 窗口/输入、资产加载、设备所有权 | `FramePacket`、`RenderGraph`、`Renderer::PassDesc` | P2/P3 |
| **Content** | 场景数据模型、资产加载（glTF）、材质模板/实例数据 | 设备/窗口/GUI | `Scene`、`AssetRegistry`、`MaterialLibrary` | P4 |
| **Host** | 主循环、窗口/输入、viewport、节流、启停顺序 | 设备/交换链（归 `EngineRenderContext`）、内容定义 | `Engine`、`FrameHost`、`InputSystem` | P5 |
| **Diagnostics/Verification** | 统计、结果行协议、注入开关、基线、CI | 产品逻辑 | `DAEDALUS_RESULT`、`baseline.json`、`--unit-probe` | P0/P6 |

### 4.4 四条跨层接缝（没有第二条跨层通道）

1. **`WindowSystem&`**：宿主 → 内容（只在 `StartSystems` 交接一次）；内容不 include GLFW/Win32 具体实现。
2. **`FrameHost`**：宿主 → 内容，每帧只读（尺寸、输入快照、时间、帧号）；内容不回写宿主。
3. **`FramePacket`**：内容/游戏线程 → Renderer，唯一数据形状（POD、定长、跨线程安全）。
4. **`FrameContext`**：Renderer/Frame → 内容（`after_pass` 等回调），消费侧只读视图。

### 4.5 目标目录结构（增量迁移，不搞大爆炸）

```
engine/source/runtime/
  core/                                    # 保持：thread/log/timer/math
  platform/                                # 目标名：window/ + input/ 归位（P5 迁移）
  frame/                                   # 通用帧原语（P1 拆分后只依赖 core）
    frame_types.hpp  frame_context.hpp  frame_progress.hpp
    frame_queue.hpp  frame_fence.hpp  frame_inject.hpp
  render/
    rhi/                                   # 公共契约（+ diagnostics.hpp）
      d3d12/  vulkan/                      # 私有头+实现；唯一允许后端类型
    renderer/
      frame_packet.hpp  frame_packet_queue.hpp
      render_graph.{hpp,cpp}               # M7a 新增：纯 CPU，可 headless 测
      passes/                              # M6a 起：depth_prepass / main_pass
      renderer.*  material.*  mesh.*  camera.*  render_object.*
    scene/                                 # 保留为"渲染侧场景桥"（P4 再决定是否拆 content/）
    resource/                              # shader_loader；glTF 落点（+ gltf/）
  content/                                 # 目标新增：Scene 数据模型 + MaterialLibrary（P4）
  host/                                    # 目标新增：engine.* / context/ / window / input（P5）
engine/test/                               # 探针 + headless unit-probe + acceptance
scripts/                                   # 构建 + check_* 脚本
```

> **迁移纪律**：每层只在"被该阶段改动时"移动文件；移动的提交必须只做移动（review 可见），
> 边界检查的受检集合在同一提交内更新（第 21 轮教训：搬家掉出检查范围 = 从未被检查）。

---

## 5. 全局不变量（G1–G12）

> 规则：每条都必须有"检查手段 + 注入方式 + 验收判据"，否则不进入本表（这是 P4 的落地形式）。
> 注入一律用**编译期常量**（环境变量门控会扰动时序，`counted_semaphore.hpp:35-51` 有实测教训）。

| ID | 陈述 | 检查手段 | 注入 | 判据 | 阶段 |
|---|---|---|---|---|---|
| **G1** | 每类状态只有一个权威表示；派生量不存储 | 评审 + 字段清单；`FrameContext.slot` 断言 | 伪造 slot | 不一致 → FAIL/exit≠0 | P1 |
| **G2** | 帧身份唯一：`slot == frame_number % frames_in_flight`；尺寸 = 交换链**实际值** | `--scene` 每帧打印 + 断言 | 用请求尺寸当实际值 | 断言 FAIL | P1 |
| **G3** | 所有权：资源创建者销毁；跨线程只传值/句柄；退役由 fence 判据驱动 | 资源池世代/退役计数；teardown 顺序探针 | 越线程销毁 | 断言/探针 FAIL | 已有+P1 |
| **G4** | 线程归属：设备所有者线程唯一；所有公共入口 Debug 断言 | affinity 探针（16 录制操作） | 非所有者调用 | 被拒 | 已有 |
| **G5** | 后端中立：公共层零后端类型/零平台宏；层方向单向 | `check_rhi_boundary` + `check_layering` | 放一行后端类型/反向 include | 脚本 FAIL | P0/P1 |
| **G6** | 同步显式：RHI 只校验；状态记账在上层（RDG）；before 不符硬拒 | `TransitionStats.mismatched_before` | 写错 before | 计数 >0 / 后端拒绝 | P2/P3 |
| **G7** | 可观测：每个判定性状态有计数；等待有超时 token；正常路径零输出 | 结果行字段表 | 删一个计数字段 | 验收 FAIL | P0 |
| **G8** | 可证伪：每条新增检查配一条注入；注入构建 exit≠0；恢复后零输出 | 注入矩阵 | 全部 `kInject*` | 逐条红/绿 | P0+每阶段 |
| **G9** | 公共 API 预算：纯虚 ≤66；新增四件套；删除项 grep 零命中 | `--contract` api-budget 行 | 加一个无判据纯虚 | 预算行/账本 FAIL | P1 |
| **G10** | 拓扑数据化：本帧 pass/物体集合可静态枚举；无拓扑 `if` | `--scene` 输出 pass 列表；评审清单 | 把 pass 写成 if | 评审 + 静态枚举断言 | P2/P3 |
| **G11** | 文档单一真源：状态/数字/下一步各一处；数字能自动校验 | `check_docs_numbers.ps1`；文档职责表 | 改坏一个数字 | 脚本 FAIL | P0 |
| **G12** | 基线稳定：每步后四组合签名 + 全探针；有意变更须同步唯一基线源 | `baseline.json` + acceptance | 改基线不更新 | 脚本 FAIL | P0 起 |

---

## 6. 子系统目标设计（摘要；细节见设计证据）

### 6.1 Frame 层与线程模型

**目标定义**：帧身份 + 有界帧包环 + fence + 生产/消费/暂停/停止协议。不碰 RHI、不决定画什么。

**关键设计（全部为【我们的设计】，UE 对齐点见 §3）**：

1. **`FrameContext` 是一帧身份的唯一真源**（`frame_number / slot（派生）/ frames_in_flight / width / height`）。
   帧号只有生产侧一个写者；slot 不存储；尺寸取 `GetSwapChainInfo()` 的**实际值**（Vulkan surface 所有）。
   删除"设备绝对帧号/上层 packet 帧号"第三份帧号（当前 `engine_render_context.hpp:471` 与
   `d3d12_device.hpp:454` 各一份）。
2. **`FrameQueue<Payload, MaxReady>`**：容量 = `MaxReady + 2`（1 Producing + 1 Reading + MaxReady 待取）。
   - **默认 `MaxReady = 1`**：与今天逐字节等价、**零延迟变化**；结构收益（单一真值/高水位/无死锁）全部拿到。
   - `MaxReady = 2`：生产者可领先 2 帧、吸收单帧抖动，**代价 +1 帧延迟**（`render-thread-design.md:444`
     的"领先 > 1 是净损失"需要你重新裁决）——只改一个常量即可切换。
   - GPU 侧 `FramesInFlight = 2` 是**另一个轴**，不要与 `MaxReady` 混用同一个常量。
3. **单一状态真值**：`m_slot_state[kCapacity]` + `m_ready_head`；`produce/ready/reading/last_consumed`
   全部派生。删除 5 个重复字段与整套已死信用机制（`Available` 实测 2→601，`sync-findings.md` S04）。
4. **交叉不变式**（锁内）：`published - consumed == ReadyCount()`；Ready 是 head 起连续区；
   `ProducingSlot == (head+ready)%N`；`ReadingSlot == (head+N-1)%N`；帧号严格 +1；进度单调；
   `MaxFramesBehind <= MaxReady`；stop 收敛。**违约 → 计数 + fatal → 探针 exit≠0**（修 S03）。
5. **fence**：`RenderFence` 对标 UE `FRenderCommandFence`，但多三样——`WaitResult`（Ok/Timeout/Stopped）、
   超时传播、累计 `MaxFramesBehind`。告别 `void` 等待。
6. **生命周期协议**：单 `ContextState` 状态机替代 6 个 bool；Produce/Consume scope guard（异常安全）；
   `Suspend` 返回 bool 且失败不碰设备；停止协议有序幂等、teardown 恰好一次。
7. **`frame/` 与 `renderer/` 解耦**：队列原语（模板）在 `frame/`，载荷 `FramePacket` 在 `renderer/`；
   一行 `using FramePacketQueue = Frame::FrameQueue<FramePacket, 1>;` 会合。依赖只剩 renderer → frame。

**验收（P1 完成定义）**：默认 `MaxFramesBehind==1`、`INV=0`、`out_of_order=0`、drain 600/600；
7 条注入全部"注入即红、恢复即绿"；`--frame-queue-probe` headless 0 失败；四组合签名不变。

### 6.2 RHI 层

**目标定义**：设备/命令/资源/描述符/交换链/能力状态/帧外提交的公共契约；显式同步；统一后端语义。

**核心纪律（本设计最重要的一条）：公共 API 预算**：

- **B1** 纯虚 ≤66（当前 61）；`--contract` 打印 `api-budget: total=<n>/66`，超限即 FAIL。
- **B2** 每条新增必须有四件套：契约（前置/后置/失败语义）、两后端真实实现（禁止 NotImplemented 进公共面）、
  至少一条 machine-checkable 判据、一条注入。
- **B3** 删除必须删净（类型/字段/文档/探针引用 grep 零命中）。
- **B4** 禁止预留：没有创建路径的句柄、没有消费者的 caps 字段、没有实现的方法不得进公共头。
- **B5** 公共面 ≠ 后端能力全集；两边没有对应物的概念不进公共层。
- **B6** 每个公共字段标注能力层级（A 可分支 / B 上限 / C 仅诊断）与"谁可以读"。
- **B7** 每条接口写"它防住哪次具体失败"。

**加厚七项（按"防住哪次失败"排序）**：

| 项 | 内容 | 防住的具体失败 | 阶段 |
|---|---|---|---|
| **C1** | `Device::GetStatus()`（DeviceLost / OutOfDate / Suspended）+ `EndFrame() -> FrameResult`（presented、submitted_count、gpu_fence_value） | 设备丢失/out-of-date 上层不可见；今天 `EndFrame` 返回 void，而代码注释说"上层应该通过它停下来" | P1 |
| **C1b** | `Device::GetSwapChainInfo()`（实际尺寸/格式/缓冲数） | `FrameContext` 用请求值当实际值（D3D12 听请求、Vulkan 听 surface） | P1 |
| **C3** | 统一静态 `Device::EnumerateAdapters(api, ...)`（两个后端同一入口） | 适配器枚举不对称；`adapter_index` 选哪块卡不可验证 | P1 |
| **C4** | `SetResourceState(BufferHandle)`（与 Texture 版并列） | buffer 跨帧初始状态不可表达（M7 的地基） | P1 |
| **C5** | `TextureCopyRequirements.dst_offset_alignment` + 校验 | 同一回读代码 D3D12 拒绝/ Vulkan 通过（差 128 倍） | P1 |
| **C6** | `Device::GetShaderBytecodeFormat()` + `ShaderDesc` 校验 | 上层按后端手填 `.dxil/.spv` 与入口名（后端知识泄漏） | P1 |
| **C2** | `BeginUploadBatch/EndUploadBatch`（帧外一次性提交；**高风险，单独阶段**） | 两后端各一套上传脚手架（≈1,000 行）；N 次上传 N 次等待 | P6（可选） |

**删除四类"虚胖"**：`FenceHandle/CreateFence/Destroy(Fence)`（两后端 NotImplemented）、
`TextureViewHandle`（零创建路径）、Compute 词汇（`QueueType::Compute`/`ShaderStage::Compute`，
无 `Dispatch`/无 compute PSO）、`DeviceCaps.timeline_fence`（恒 false 的假能力）。

**违约修复**：Vulkan `GetFrameIndex()` 恒返回 0（`vulkan_device.cpp:1208-1213`）——改为返回
`m_frame_index`，并加 4 条契约断言（两后端序列相同、范围正确）。

**能力查询三层**：A 层（语义统一、上层可分支，如 `enhanced_barriers`/`bindless`）；
B 层（只表示上限，如 `max_*`，上层只能做"够不够"判断）；C 层（仅诊断/后端相关，如 binding tier，
**上层不得据此改变行为**）。所有 caps 字段在头文件标注层级；新增 caps-tier 检查脚本。

**边界检查 v2（八条补丁）**：① `engine/test/` 纳入检查（今天是盲区，而 `rhi_probe.cpp` 恰是后端条件编译最密处）；
② 相对路径 include 后端私有头；③ 缺失目录/文件必须报错（已有，补基线）；④ 块注释误报；
⑤ 探针 cast 绕过；⑥ 受检文件数基线（防止"搬家掉出范围"）；⑦ **层方向检查**（§4.2 矩阵）；
⑧ caps-tier 检查（C 层字段不得出现在上层）。

**后端 target 拆分结论**：**值得做但后置**。编译时间收益≈0（D20 的 GLOB 过滤已兑现省 TU 的收益）；
剩余价值是链接级强制、依赖卫生、开关对称（Vulkan 目前没有对称 option、`HAS_VULKAN` 是 PRIVATE）。
先补边界盲区 + 层方向检查；拆 target 放到 P6（若做）。

### 6.3 Renderer / RDG-lite

**目标定义**：把 `FramePacket` 变成命令列表命令；pass 列表是数据；M7 起自动屏障与死 pass 剔除；
不拥有设备、不做跨帧 draw 缓存、不重排 pass、不做内存别名。

**帧包 v2（P2 落地）**：`FramePacket` 增加 `FramePass passes[kMaxPasses=4]`（POD、定长）：
附件（color/depth、load/store、clear、**M6a 就加 `color_before`/`depth_before`**）、`frame_bind_group`、
物体区间 `[object_begin, +object_count)`、M7a 的资源读写声明、`writes_swap_chain`（M7b 的根）。
不变量：pass 数 1–4；每 pass 至少一个附件；物体区间**恰好划分**整个数组（无空洞/重叠）；
`RenderOnce` 单循环、零拓扑判断；包大小 ≤128KB（当前 106,688 B/包）。

**M6a（多 pass，P2）**：深度预通道（depth-only PSO，`color_count=0`，`LessEqual` + write）+
主通道（`Equal` + write off，2 条 PSO）。**前置小探针**：先验证两后端能建 depth-only PSO
（`RenderPipelineDesc::IsValid` 当前要求 `color_count>0`，`backend.cpp:299-311` 需放宽；
Vulkan 0 color attachment 是【推断】，先用 `--depth-only-pso` 探针证伪）。
指标：`passes=2 / draws=32 / depth_prepass_draws=16 / pso_created=3 / pso_distinct=3 /
switches=3 / transitions=5 / mismatched_before=0`；四组合像素**必须逐字节不变**；3 条注入。

**M7a/M7b（P3）**：同一份 `FramePass` 数据加 `PassResourceDecl{texture, access, state}`；
RDG-lite（纯 CPU，可 headless 测）做"状态归并 + 转换生成 + 屏障合并"；M7b 只剔"写了没人读且非根"的 pass。
**不做**重排/别名/瞬态/并行录制（写进范围围栏）。**开工前先做门槛测量**（每帧 pass/屏障数）——
若 M6a 后手写转换仍是个位数，M7 的价值是"可断言性"而非"防错"，由你决定是否继续。

**材质与 PSO（P2）**：`MaterialLibrary`（模板 = PSO + layout）+ `MaterialInstance`（set 2 参数 + 名字）；
无反射、无材质图、无热重载。**单一真源的安全网**：可选 Debug 反射校验探针
（`ID3D12ShaderReflection` / `spirv-reflect`）比对"C++ 手抄的 binding 与着色器实际声明"——
这是 `material-abstraction-layers.md:231-250` 的"最便宜形状"，只在 Debug 跑、失败即断言。
PSO KPI 四指标：`pso_created_total / pso_cache_hits / pso_distinct_in_frame / pso_used_never`；
场景做"16 材质实例 / 2–3 PSO / 8/8 分组"实验（兑现 material 文档 §6 的证伪实验），
**注意这是有意改像素基线**，需批准（§11 D6）。

**绑定与布局**：set 0 每帧 / set 1 每 pass / set 2 每材质 / set 3 bindless（暂不用）/ push constant 每 draw。
顶点布局收敛为具名工厂（`MakeStandardVertexLayout` / `MakeTexturedVertexLayout` / `MakeLitVertexLayout`），
`texture_probe` 的第二份布局删除（N7）。viewport/scissor：现在抽象层没有；后处理/多视口需要时
再按四件套加入（P3 之后，不急）。

### 6.4 Content / Asset

**目标定义**：世界是什么（物体/材质实例/相机/变换），资产怎么来；不碰设备、不碰窗口。

- **Scene 数据模型**：`SceneInstance{ mesh_asset, material_instance, TRS, persistent_id }`；
  **全序排序键** = `(sort_key, pipeline.index, persistent_id)`——用 `persistent_id` 补上 R2 稳定排序
  缺的可证伪判据（同键不同顺序的用例第一次可构造）。
- **glTF 最小子集（P4）**：只支持 `.glb`、单 mesh、`POSITION`+`COLOR_0`、u16/u32 索引、
  无纹理/法线/动画/skin/morph/sparse；复用现有 shader/layout；缺 COLOR_0 填白。
  **先行**：把 `nlohmann/json` 子模块接入构建（当前未接入，是 glTF 的前置）；资产放 `engine/assets/`，
  构建期拷到 `build/assets/`；只收绝对路径（`chdir` 是历史雷区）。
  验收：`--gltf-probe` 两后端统计逐字节相同；与硬编码立方体等价；坏 accessor/截断文件必须
  报可归因错误且 exit≠0。
- **D19 演进**：硬编码场景 → glTF 实例列表（不造自定义 JSON 格式）。默认仍走硬编码，`--scene --gltf`
  双路径；切换默认时用"像素等价"判据同步基线。

### 6.5 Host / Window / Input

**目标定义**：主循环、窗口、输入、viewport；内容只收 native handle + FrameContext。

- **D16 甲方案（P5）**：`Engine` 拥有 `WindowSystem`/`InputSystem`；`EngineRuntimeContext::window_system`
  从 public 成员移除；`Engine::Tick()` 驱动"输入快照 → 内容更新 → 生产帧包 → 渲染线程消费 → present"；
  内容侧（`SceneContext`）不再 include/new GLFW，只收 `WindowSystem&`/`native_window`。
- **输入**：每帧一个 `InputSnapshot{ down/pressed/released, mouse_delta, wheel }`；**帧快照**语义
  （不是事件流）；状态机 headless 可测（失焦清键、边沿检测）；第一个消费者 = 轨道相机。
  OS 事件注入不可自动化——这条局限写进文档（与仓库"测不出来就说测不出来"一致）。
- **resize 单一意图通道**：生产者（游戏线程）检测尺寸 → 写 `FramePacket.requested_*` → 消费者
  （设备线程）执行 `ResizeSwapChain`/重建 readback → 发布**实际尺寸**回 `FrameContext`；
  相机 aspect 用 `FrameContext` 实际尺寸更新（修 N1）；删除 `m_pending_*` 跨线程成员（修 N2）
  与零调用点的 `ApplyPendingResize`（N6）；`--scene-resize-at` 默认改 0（N3）。

### 6.6 Diagnostics / 可观测

- **结果行协议**：每个探针退出前打印**恰好一行**机器可读 ASCII（stderr）：
  `DAEDALUS_RESULT schema=1 check=scene ok=1 passes=2 draws=32 ... geometry=43699 ...`；
  `--test-all` 汇总行同理；人类输出不变，但**验收只解析结果行**（修"日志正则当契约"）。
- **计数**：passes/draws/switches/pso_created/pso_distinct/transitions/mismatched_before/
  culled_pass/barrier_count/published/consumed/frames_behind/max_frames_behind/invariance_violations/
  out_of_order/timeout_count。规则：**新增一个"可数性质"必须同时进结果行，否则不算被验证**。
- **注入**：全部做成 `--inject-<name>` CLI 开关（注册进 `kFlagDocs`，`is_check=false`），
  或编译期常量（时序敏感项）；每个注入只改一条路径、留一个唯一指纹（10–14 条首批清单见设计证据）。
- **baseline.json**：签名/计数期望值的**唯一**存储；`--scene`/acceptance/文档数字检查共用；
  有意变更在同一提交更新（R4c 先例）。

### 6.7 Verification / Docs

- **五层检查**：L0 headless 单测（<100ms）→ L1 契约+边界（<2s）→ L2 GPU 探针（1–5s/个）→
  L3 acceptance（≈1 分钟，拆分+超时）→ L4 CI（编译+边界+L0/L1；**不跑 GPU 项，并明确写"CI 绿 ≠ 全绿"**）。
  "每条不变量放在能抓住它的最便宜一层"，不允许"L0 能抓却只在 L3 像素间接覆盖"。
- **L0 载体**：不引入 gtest/catch2，在 `rhi_probe` 里加 `--unit-probe`（headless，沿用现有 probe 文化）。
  覆盖：数学/相机/输入状态机/ResourcePool 世代/FrameQueue 状态机（确定性交错）/RDG 屏障规划器
  （纯函数）/顶点打包/glTF loader（手写字节）。
- **acceptance**：按里程碑拆成小脚本 + CTest 用例；每个探针调用有超时（超时=FAIL）；
  threaded 块必须读 exit code 并扫 `FAILED/timed out/INVARIANT/STARVATION`（修 S08b）。
- **文档职责固定**（§12）：蓝图/roadmap/registry/refactor-plan/设计文档/README 各管一件事；
  "下一步"只在 roadmap §4.2；状态表只能是摘要 + 权威链接；数字由 `check_docs_numbers.ps1` 校验。

---

## 7. 问题 → UE 对齐解法映射（上一轮审查逐条）

> 列：审查编号 / 现状（代码事实）/ UE 参照 / 目标解法（UE 对齐 + 我们的改进）/ 阶段。
> 覆盖第一轮审查的 P0/P1 项与设计阶段的 N1–N8；完整证据见 `build/review-2026-10-17/`。

### 7.1 帧同步 / 线程（S 系列）

| # | 现状 | UE 参照 | 目标解法 | 阶段 |
|---|---|---|---|---|
| S01 | `wait_count` 被当作环验收判据；实测等待是设计内背压 | `FRenderCommandFence` 有 `IsFenceComplete`，"等没等"可查（`render-thread-design.md:130-159`） | 改用累计式 `MaxFramesBehind`（默认期望 1，MaxReady=2 时 2）；`wait_count` 只作诊断 | P0/P1 |
| S02 | 第 20 轮 `INV=1200` 被归因"双游标分叉"（未验证） | UE 的校验规则与实现同步演进（RDG 62 条规则） | 先改不变式为环版本再实现环；`INV` 归因用"判据未同步"复现实验 | P1 |
| S03 | 不变式返回值 4 个调用点全忽略、无计数、验收不 grep | UE `check()/ensure()` 使违约致命 | `InvariantViolationCount` + fatal + 探针 exit≠0 + `DAEDALUS_RESULT` 字段 | P0 |
| S04 | 信用机制已死（`Acquire` 删了、`Release` 只增；Available 2→601） | 无对应物（UE 不用信用信号量） | 整块删除（~120 行死代码 + 竞态面 + 假不变式/诊断） | P1 |
| S05 | 5 个重复状态字段（produce/ready/reading/has_ready/last_consumed）不受校验 | UE 单任务/completion 状态集中 | 单一 `m_slot_state[] + head`，其余全派生 | P1 |
| S06 | `Publish()` 无前置检查；stop 后仍可污染状态 | UE `check()` 前置断言 | `ProduceResult`/`Publish` 返回 bool + 拒绝计数；stop 后 fatal | P1 |
| S07 | `ReleaseSlot` 无 RAII；异常 → terminate + 槽位泄漏 | UE 作用域对象管理命令列表 | Consume scope guard（只保 Reading→Free）+ 线程入口 catch | P1 |
| S08a | `WaitForRenderedFrames` 返回 void，2×10s 超时不传播 | UE fence Wait 是逻辑依赖，可分开等 | `WaitResult` 返回 + `TimeoutCount` + 调用方必须处理 | P1 |
| S08b | acceptance 的 threaded 块不读 exit、不扫 FAILED | UE 自动化测试断言 | 结果行 + 读 exit + 专有 token + 超时 | P0 |
| S09 | `Suspend` 2s 超时后仍返回 void，调用方继续碰设备 | UE 排空/交接显式 | 返回 bool；false 时放弃回读并报错 | P1 |
| S10 | `Thread::IsRunning()==joinable()` 语义错 | UE `FRunnable` 生命周期状态 | 单 `ContextState` 状态机（不靠 joinable 推断） | P1 |
| S11 | `Daedalus_TRACE_TAKE` 环境变量留在每帧热路径 | UE cvar 是运行期开关但也用于诊断 | 编译期常量或删除（门控不得扰动时序） | P0 |
| S12 | `frame/` include 渲染类型 → 目录级双向依赖 | UE 模块分层（RenderCore/Renderer） | 通用队列模板 + 载荷移到 renderer/ + 层方向检查 | P1 |
| S13 | 包大小/块数打印过期（写 336KB/×3，实测 106,688B/4 块） | UE 内存统计 | `PacketBytes()` 计算 + 单一基线源 | P0 |
| S14 | 采样型判据（结尾单次采样）会误报 | UE stats 快照有明确语义 | 累计计数替代单次采样 | P0/P1 |
| S15–S20 | join 无超时、Suspend 无嵌套计数、bad_alloc 死分支、探针注释过期、诊断读无锁、持锁 notify | UE 各自有等价约束 | 按设计文档逐条：有界等待/状态机拒绝嵌套/nothrow 或删分支/文档清理/原子或契约/notify 移锁外 | P1/P2 |

### 7.2 RHI（R 系列）

| # | 现状 | UE 参照 | 目标解法 | 阶段 |
|---|---|---|---|---|
| R-01 | Vulkan `GetFrameIndex()` 恒 0，上层拿它索引 per-slot | UE RHI 有帧号/帧上下文概念 | 修 1 行 + 4 条契约断言 + `FrameContext` 取代上层用途 | P0/P1 |
| R-02 | 设备丢失/out-of-date 上层不可见；`EndFrame` 返回 void | UE `FRHIViewport`/present 结果与设备状态 | `GetStatus()` + `EndFrame()->FrameResult` + 两后端映射 | P1 |
| R-03 | 帧外一次性提交两后端各一套（≈1,000 行） | UE 的 RHIThread/翻译层把它藏起来 | `UploadBatch` 显式作用域（帧外、归属线程、一次提交一次等待） | P6 |
| R-04 | 适配器枚举不对称（D3D12 宏守卫 / Vulkan 仅私有） | UE 有统一设备枚举 | 静态 `EnumerateAdapters`（registry 函数指针） | P1 |
| R-05 | buffer 跨帧初始状态只能读不能写 | UE RHI state tracking | `SetResourceState(Buffer)`（两后端内部已实现，纯搬运） | P1 |
| R-06 | 回读 dst_offset 对齐缺失（512 vs 4） | UE 的 copy 描述含对齐 | `dst_offset_alignment` 字段 + Copy 拒绝非对齐 | P1 |
| R-07 | 上层按后端手填字节码格式 | UE 的 shader code format | `GetShaderBytecodeFormat()` + 校验 | P1 |
| R-08 | 虚胖：Fence/TextureView/Compute 词汇无实现/无消费者 | UE 这些都有实现 | B4 删除（未来按 B2 四件套一次引入） | P1 |
| R-09 | Vulkan `Destroy(texture)` 直接 WaitIdle 不对称 | UE 延迟删除队列（但我们不抄） | 统一退役契约：per-slot 退役 or 显式文档化例外 | P2 |
| R-10 | caps 7 个字段语义不对称 | UE 用全局能力开关（反例） | caps A/B/C 分层 + "上层不得假定" + caps-tier 检查 | P1 |
| R-11 | 审计文档 54 条缺陷被 README 写成 15 条 | — | 文档收口（§12 / registry 更新） | P0 |
| R-12 | `frames_in_flight` caps 与内部 `max(1,...)` 不一致 | UE 如实回报 | caps 回报实际生效值 + 断言 | P1 |
| R-13 | 边界检查盲区（engine/test、相对路径、层方向） | UE 构建期检查 | 边界 v2 八条补丁 | P1 |
| R-14 | 私有头膨胀（D3D12 1004 行 / Vulkan 876 行） | UE 私有头也大，但概念分层 | 诊断 POD 移出；契约表入公共头注释；不加公共面 | P1 |
| R-15 | 错误路径不一致（CreateBuffer(usage=None)、Destroy 语义） | UE 校验层 | 统一为"拒绝 + 命名诊断 + 计数"（不做结构化错误，D8） | P1/P2 |

### 7.3 渲染器 / 内容 / 宿主（N 与 D 系列）

| # | 现状 | UE 参照 | 目标解法 | 阶段 |
|---|---|---|---|---|
| M6a | 一帧 1 pass；pass 描述是 3 个标量；`EndRenderPass` 由宿主补发 | UE L3 的批评就是"没有 pass 列表数据结构"（`ue-critique:72`）；RDG 在 RHI 之上（`ue-rhi-critique:57-69`） | `FramePacket::passes[]`；`RenderOnce` 单循环；`EndPass` 收 `EndRenderPass`；深度预通道+主通道 | P2 |
| M6b | PSO KPI 无数字；场景 2 材质/2 PSO | UE PSO 预缓存/数量 KPI（`ue-rhi-critique:228`） | 16 材质实例/2–3 PSO/8-8 分组；四指标进结果行 | P2 |
| M6c | 无反射，C++ layout 手抄，单侧安全网 | UE 宏反射（不抄） | Debug 反射校验探针（最便宜形状） | P2 可选 |
| M6d | bindless 只有词汇（两后端都不消费，Vulkan feature 未开） | UE 5.x bindless（我们不做） | **明确不做**；写进不做清单；未来做只做 bounded array(16) | — |
| M7 | 手写 transition；无图 | UE RDG（19,600 行） | 线性 RDG-lite：声明读写→自动屏障→死 pass 剔除；不重排/别名/瞬态/并行 | P3 |
| N1 | resize 后相机 aspect 不更新（800x450 与 800x600 都 4.74%） | UE viewport 拥有 aspect | `FrameContext` 实际尺寸 → 内容更新 aspect；D15 矩阵加非 16:9 | P0/P1 |
| N2 | Threaded 下 resize 状态跨线程无同步 | UE 游戏线程处理 resize | resize 意图只走 `FramePacket`；删 `m_pending_*` | P0/P1 |
| N3 | 默认 `--scene` 在 frame 300 请求 0x0 resize | —— | 默认改 0（不请求） | P0 |
| N4 | `--scene` 第二条断言是 no-op | UE 自动化断言 | 删或改成真检查 | P0 |
| N5 | `--dump-psos` 被 4 处注释引用但不存在 | UE PSO 工具 | 实现（D3D12+Vulkan）或删注释；归入 PSO KPI | P2 |
| N6 | `ApplyPendingResize` 零调用点 | —— | 删函数 + 改注释 | P1 |
| N7 | `texture_probe` 手写第二份顶点布局 | UE vertex factory | 具名布局工厂统一 | P2 |
| N8 | 文档/计数漂移 | —— | 数字自动校验 + 文档收口 | P0 |
| D14/D21 | 材质句柄无活性查询 | UE 引用计数保证 | 不加公共查询；把"顺序即契约"写成 Debug 断言；`--dump-psos` 的 `used_never` 暂不做 | P2 |
| D16/D17 | 窗口创建/拥有/驱动倒置；scene 依赖 GLFW 具体实现 | UE `GameEngine`/`GameViewportClient` 拥有平台 | **甲方案**：Engine 拥有 WindowSystem/InputSystem；内容只收 native handle + FrameContext | P5 |
| D19 | `--scene` 全硬编码 | UE UWorld/关卡 | glTF 实例列表（不自造 JSON）；默认仍硬编码 | P4 |
| D22/D23 | resize 后备缓冲 format 漏填（已修）；像素阈值绝对数（已修） | — | 保持修复；纳入回归 | 已修 |

### 7.4 文档 / 验证（F 系列）

| # | 现状 | UE 参照 | 目标解法 | 阶段 |
|---|---|---|---|---|
| D-1 | registry 把已修的 D24② 冻在"第 8 轮未解决" | — | 结案 + 指向 refactor-plan §14–§17；批次表修平 | P0 |
| D-2/D-3 | 两份 known-issue 头尾矛盾/状态过期 | — | 标历史 + 当前一行状态 + 复跑命令 | P0 |
| D-4 | README 进度表落后一个时代；文档表漏 3 篇新文档 | — | 重建"当前进度"摘要；补文档表；只链接权威 | P0 |
| F11 | `roadmap` §4.2 与 `refactor-plan` §16 两处"下一步"；后者未进文档地图 | — | 蓝图/roadmap 职责固定（§12）；refactor-plan 降为技术债台账 | P0 |
| F34 | 新 `runtime/frame/` 层没有 README；边界规则未入档 | — | 新增 `frame/README.md` + 边界规则更新 | P1 |
| F05–F08 | 开关/selftest/边界/virtual/LOC 数字过期 | — | 删数字或标快照；`check_docs_numbers.ps1` 自动校验 | P0 |
| 空判据 | `rhi_clear lt<=3`、`--scene` no-op Step、Vulkan 校验层不可用时空断言 | UE 自动化测试 | 精确判据/删除；环境不可用时 SKIP 而非 PASS；结果行自检 | P0 |
| 无 CI/单测/超时 | 回归靠人记得跑；挂起=无限等待 | UE 自动化/CI | L0–L4 + CI + acceptance 拆分/超时 | P6 |

---

## 8. 演进阶段（P0–P6）：先让判据可信，再让机制正确，最后加厚

> **阶段编号只在本文定义依赖顺序**；"现在处于哪个阶段/下一步是什么"只在 `docs/roadmap.md` §4.2。
> M6/M7 仍是渲染里程碑，作为 P2/P3 内部的子里程碑（M6a/M6b/M7a/M7b）。
> 每阶段统一门禁（DoD）：① 四组合签名不变（有意变更例外，须同步 baseline）；② 全部既有探针/脚本绿；
> ③ 本阶段新增判据"注入必红、恢复必绿"；④ 文档中过期引用关闭；⑤ 失败尝试入档。

### 8.1 P0 —— 判据与文档收口（约 3 天，无产品行为变化）

**目标**：让"断言、基线、文档"先可信；这是后续所有阶段的安全网。

| 工作 | 内容 | 判据 |
|---|---|---|
| A1 帧同步观测 | `MaxFramesBehind`/`InvariantViolationCount`/`OutOfOrderCount`/`TimeoutCount` 累计计数；不变式补 `published-consumed==ReadyCount` 交叉式；4 个调用点消费返回值 → fatal | 正常 INV=0；`kInject=true` → exit≠0；threaded 验收读 exit |
| A2 Vulkan frame index | `GetFrameIndex()` 返回 `m_frame_index` + 4 条断言 | 两后端 slot 轮转相同；四组合签名不变 |
| A3 resize/aspect | aspect 随实际尺寸更新；resize 意图收敛进包；D15 矩阵加 800×600 | 覆盖率与 16:9 不同；无 `m_pending_*`；注入删 SetAspect → FAIL |
| A4 删调试遗留/空判据 | DIAG 打印、no-op Step、默认 0x0 resize、TRACE_TAKE getenv、`lt<=3`、Vulkan 前缀 | grep 零命中；输出干净 |
| A5 结果行 | 每探针一行 `DAEDALUS_RESULT`；acceptance 只解析它 | `--scene` 结果行字段齐全；改坏字段 → 验收 FAIL |
| A6 baseline.json | 签名/计数期望集中；脚本读取 | 改坏一个数字 → `check_docs_numbers` FAIL |
| A7 文档止血 | known-issue 两篇、README 进度、registry D24 结案、补第 21–22 轮、删 `rendering-pipeline-design` §7 | 文档审查 P0 项关闭；"下一步"只剩 roadmap §4.2 |
| A8 说明书 | 蓝图→roadmap 接线；refactor-plan 标注"技术债台账" | roadmap §5 收录蓝图；无第二真源 |

**风险**：低（纯观测+清理+文档）。**回退**：单提交回退，无跨线程契约/公共接口变更。

### 8.2 P1 —— 体系骨架：Frame 层 + RHI 最小加厚（约 2 周，可拆两组并行）

**目标**：把"帧身份/队列/fence/协议"与"RHI 公共契约"打稳；这是 P2 的地基。

| 子阶段 | 内容 | 判据 |
|---|---|---|
| P1a Frame 拆分 | 通用 `FrameQueue<Payload,MaxReady>`（默认 MaxReady=1）+ 载荷移到 renderer/；删信用机制；边界 v2（层方向/test 层/相对路径等） | 四组合不变；`git grep` 死代码零命中；层方向注入 FAIL |
| P1b 环 + 单一真值 | `m_slot_state[]+head` 全派生；I1–I9 不变式 + fatal；`--frame-queue-probe`（headless，确定性交错 + 7 注入）；`MaxFramesBehind` 语义 | `MaxFramesBehind==1`、INV=0、out_of_order=0、drain 600/600；7 注入全红/绿 |
| P1c RHI 最小包 | `diagnostics.hpp`；C1/C1b/C3/C4/C5/C6；删除 4 类虚胖；修 GetFrameIndex；API 预算行；caps 三层；边界 caps-tier | `--contract` 预算行正确；`--backend-probe` 新断言；grep 删除项零命中 |
| P1d FrameContext/fence/协议 | `FrameContext` 落地；`RenderFence`；`ContextState` 状态机；Suspend/停止/readback 显式失败；teardown 恰一次 | `frame n/slot/size/fif` 断言；`--suspend-shutdown-probe` 5/5；readback 超时注入 → exit≠0 |
| P1e 文档/边界入档 | `frame/README.md`；边界规则文档；RHI 契约表入注释 | 边界输出与文档一致；新层有阅读入口 |

**风险**：中（跨线程契约与公共接口变更）。**并行性**：P1a/P1b（frame/）与 P1c（rhi/）写范围不冲突，可并行；
P1d 依赖 P1b+P1c。**回退**：按子阶段单提交回退；P1c 接口变更原子提交。

### 8.3 P2 —— 渲染器成型：M6a + M6b（约 1.5 周）

**目标**：pass 列表成为一等数据；材质/PSO 有可失败 KPI。

| 子阶段 | 内容 | 判据 |
|---|---|---|
| P2a 前置探针 | `--depth-only-pso`（两后端 0 color PSO）；`RenderPipelineDesc::IsValid` 放宽；viewport/scissor 需求登记 | 探针绿；若某后端拒绝 → 记录并启用 color 回退方案 |
| P2b M6a 多 pass | `FramePacket::FramePass[4]` + 深度预通道/主通道；`EndPass` 收 `EndRenderPass`；深度态显式转换；`FrameStats` 新指标 | 四组合签名不变；`passes=2/draws=32/pso_created=3/distinct=3/switches=3/transitions=5/mismatched=0`；3 注入 |
| P2c M6b PSO KPI | `MaterialLibrary`+`MaterialInstance`；16 实例/2–3 PSO/8-8 分组；四指标进结果行；`--dump-psos`（或删悬空引用） | 签名**有意变更**并同步基线；`distinct_in_frame=3`；3 注入 |
| P2d 布局/材质契约（可选） | 具名布局工厂；Debug 反射校验探针（依赖 SDK，可 SKIP） | 第二份布局删除；注入错 binding → FAIL |

**风险**：`FramePacket` 跨线程契约（四组合全跑）；depth-only PSO 后端接受度【推断】；"把拓扑写成 if"。
**回退**：`pass_count=1` 是合法输入 → 生产方退回单 pass 即可；M6b 可只回退数据。

### 8.4 P3 —— RDG-lite：M7a + M7b（约 2–3 周）

**目标**：声明式读写 → 线性自动屏障 → 死 pass 剔除；不重排/别名/瞬态/并行。

| 子阶段 | 内容 | 判据 |
|---|---|---|
| P3a 门槛测量 | M6a 后量每帧 pass/屏障数，决定 M7 范围（全量/只 M7a/推迟） | 数据入档；决策记录 |
| P3b M7a | `PassResourceDecl{texture,access,state}`；`render_graph.{hpp,cpp}`（纯 CPU，headless 测）；状态归并+转换生成；GRD 统计 | 四组合像素不变；`graph.passes=[depth,main]` 静态可枚举；`barrier_count==5`；`mismatched_before==0`；3 注入 |
| P3c M7b | 根识别 + 死 pass 剔除 | 注入冗余 pass → `culled==1` 且像素不变；剔除错误 → 像素变化 + FAIL |

**风险**：为 2–4 个 pass 造图=过早抽象。**对策**：范围围栏写死；开工前 P3a 数据；新增字段必须回答
"哪个不变量需要它"。**回退**：`--render-graph off` 切回 M6a 手写 before 直通路径。

### 8.5 P4 —— 内容管线：glTF + D19（约 1.5 周，可与 P3 并行）

**目标**：第一次"数据驱动内容"，但不自造格式。

- P4a json 子模块接入构建（S）；P4b `gltf_loader`（.glb/POSITION+COLOR_0/单 mesh/无纹理动画）+
  `--gltf-probe` + `engine/assets/` + `build/assets/`；P4c `--scene --gltf` 双路径（可选默认不变）。
- 判据：`--gltf-probe` 两后端统计逐字节相同；与硬编码立方体等价；坏 accessor/截断文件报错 exit≠0；
  资产路径只用绝对路径。
- **风险**：scope creep（纹理/法线/动画）→ 头文件写死"不做清单"；chdir 雷区。
  **回退**：loader/探针独立，不进产品路径可整体删除；默认硬编码不变。

### 8.6 P5 —— 宿主 / 窗口 / 输入（约 1–2 周，可与 P3/P4 并行）

**目标**：宿主拥有平台；内容只收接缝；input 有第一个消费者。

- P5a Engine 拥有 WindowSystem + `Tick()`（此步只搬所有权，不改行为）；P5b `FrameHost` + 尺寸采样
  （把 resize 检测从内容搬进宿主）；P5c `InputSystem` + GLFW 回调 + L0 状态机用例；
  P5d 轨道相机接入（默认输入为空，保像素基线）；P5e 删 `EngineRuntimeContext::window_system`
  public 成员、删 `SceneContext` 的 GLFW include/创建。
- 判据：四组合签名不变（默认无输入）；input 状态机 L0 用例（含失焦清键）；resize/aspect 全绿；
  `glfwTest` 手工验证"右键拖拽/滚轮/WASD"。
- **风险**：公共接口一次改动；**必须与 input 一起做，不要停在中间态**（否则接口改两次）。
  **回退**：整个里程碑 git revert（不推荐保留过渡重载）。

### 8.7 P6 —— 工程化收口 + 可选加厚（与 P2 起并行；主收口约 1 周）

- **必做**：`--unit-probe`（L0）→ `DAEDALUS_RESULT` 全量接入 → acceptance 拆分 + 超时 + CTest →
  `check_docs_numbers.ps1` + `check_layering.ps1` → `.github/workflows/ci.yml`（编译+边界+L0/L1）。
- **可选（按决策）**：C2 上传批（高风险、去重 ≈600–800 行）；后端 target 拆分（链接级强制）；
  bindless bounded array(16)（默认不做）；视锥剔除（默认不做）。
- 判据：V1–V5（headless <1s；CI 故意改坏一条规则 → 红；acceptance 每探针有超时且超时=FAIL；
  `--test-all` 计入 unit-probe）；CI 日志明确"未覆盖 L2/L3"。

### 8.8 关键路径与并行

```
P0 ──► P1a/P1b（Frame）──► P1d（Context/fence/协议）──► P2 ──► P3
   ├──► P1c（RHI 最小包）──────────────────────────────►（P2 的 probe/契约依赖）
   ├──► P4（glTF，可在 P1 后与 P2 并行）
   ├──► P5（宿主/input，P1 后与 P2/P3/P4 并行）
   └──► P6（工程化，从 P0 起持续并行；可选加厚放最后）
```

**何时可以宣布"体系完整"**：P0–P5 全部完成 + P6 必做项完成 = 十个轴全部有权威定义与可复跑判据。
**不包含**：平台广度、编辑器、音频/物理/脚本、性能对标 UE。

---

## 9. 与 UE 的差异总表（"更完美"的证据）

| # | 维度 | UE（仓库文档事实） | 我们的目标 | 判定方式 |
|---|---|---|---|---|
| 1 | 资源生命周期 | 引用计数 + 全局收尸队列（每帧 >5ms） | 句柄+世代 + per-slot 退役 | 退役计数可查；无全局队列 |
| 2 | 命令列表 | Immediate/Deferred + RHIThread + 逃生舱 | 单一类型、无 Create*、无逃生舱 | 类型系统 + grep |
| 3 | 绑定模型 | 换 PSO 作废绑定 | PSO/layout 分离 + 频率分区 | 切换数 + 重绑数可测 |
| 4 | 跨线程契约 | lambda 队列（任意工作） | POD 帧包（每帧一次、可校验） | 可 headless 测；包不变量 |
| 5 | 帧同步观测 | `FRenderCommandFence`（Wait/IsComplete） | + `WaitResult`/超时传播/`MaxFramesBehind` 高水位 | 结果行字段；注入 |
| 6 | 公共接口 | ~60 个 RHI 命令 + 90 个模块纯虚；只增不减 | 61 纯虚 + 预算 66 + 删除纪律 + 四件套 | `api-budget` 行；grep |
| 7 | 能力分派 | 302 次能力开关/31 处平台 ifdef | `DeviceCaps` 三层 + 零平台宏 + caps-tier 检查 | 脚本 |
| 8 | pass 编排 | 2,220 行命令式 `Render`；RDG 19,600 行 | pass 列表数据化 + 线性 RDG-lite | 静态枚举 + barrier/cull 计数 |
| 9 | 后端一致性 | "两个后端都能跑"不等于一致 | 跨后端逐字节相等 + 分歧表入档 | acceptance 数字比较 |
| 10 | 验证文化 | 自动化测试成熟，但非"每判据可注入" | 注入矩阵 + exit code + 结果行 | 注入红/绿矩阵 |
| 11 | 文档 | 大量文档但无本仓库这种"单一真源/失败尝试入档"纪律 | 蓝图/roadmap/registry 职责固定 + 数字自动校验 | 文档审查脚本 |
| 12 | 学习价值 | 41 万行渲染代码，门槛高 | 每层可独立阅读、UE 对照入档 | 阅读路径 + 文档 |

---

## 10. 风险与反模式（写进评审清单）

| # | 反模式 | 表现 | 对策 |
|---|---|---|---|
| 1 | **判据与实现不同步** | 第 20 轮 `INV=1200` 被归因错 | 先改判据再加机制；失败尝试必须记录"是判据错还是产品错" |
| 2 | **改判据以适配实现** | 为了让新版本"绿"而放宽阈值 | P0 规则：只允许"注入即红"的严格化，不允许放宽（`all_zero==0` 教训） |
| 3 | **把演示选择当架构** | 16 物体/2 PSO 被写进断言后无法改 | 场景数据可配置；KPI 断言分"结构判据"与"演示判据" |
| 4 | **为新需求造抽象** | 为 2 个 pass 造完整 RDG/为 bindless 造半套 | 范围围栏；新增字段必须回答"哪个不变量需要它" |
| 5 | **超时改变稳态** | 第 22 轮"全等待加超时 + 丢帧"导致 64.9s 回归 | 超时只用于**报告/退出**，不用于改变数据流；门控用编译期常量 |
| 6 | **新真源** | 蓝图/阶段/编号各自生长 | §12 文档职责表 + `check_docs_numbers` |
| 7 | **行号引用漂移** | 文档写 `:525` 现已空行 | 引用符号（函数/小节名）；行号仅作"当时快照" |
| 8 | **手写数字** | 开关 15/17、边界 27+12 全过期 | 自动生成/单一基线源；`check_docs_numbers` |
| 9 | **单脚本巨石** | acceptance 1,700 行 UTF-16 无超时 | P6 拆分 + CTest + 超时 |
| 10 | **范围蔓延** | glTF 顺手做纹理/法线；RHI 顺手加 10 个接口 | 不做清单 + API 预算 + 阶段 DoD |
| 11 | **假绿** | Vulkan 校验层不可用 → `[VK][ERROR]=0` 空断言 | 环境不可用时 SKIP 而非 PASS；结果行标注 `verified_in` |
| 12 | **"看起来有保护"** | 空判据/no-op Step/未被消费的返回值 | 每条检查必须能失败；评审清单 |

---

## 11. 需要你拍板的决策（按影响面排序）

> 前 4 组决定"接口是否改两次/延迟预算/范围"，建议现在就拍；其余可在对应阶段开工前确认。

| # | 决策 | 选项 | 建议 | 不决定的后果 |
|---|---|---|---|---|
| **D1** | **体系范围** | 甲：渲染纵轴 + 完整骨架（本蓝图十个轴）／乙：只做渲染层深化，宿主/内容/输入不做 | **甲** | 若乙，P4/P5 删除，但"完整体系"名不副实；后续再补要重排依赖 |
| **D2** | **延迟预算** | 甲：`MaxReady=1`（0 延迟变化）＋ GPU `FIF=2`／乙：`MaxReady=2`（+1 帧延迟，吸收抖动） | **甲**（结构收益在 1 就全部拿到；乙只改一个常量，随时可切） | 决定"多线程是否有实际领先"；不决定则默认甲，后续切换成本极低 |
| **D3** | **RHI 加厚范围** | 甲：最小包（C1/C1b/C3/C4/C5/C6 + 删虚胖 + 修 GetFrameIndex）／乙：甲 + C2 上传批／丙：全量（含结构化错误） | **甲**，C2 放 P6，丙不做 | 接口改动范围/预算；不做结构化错误（D8）：错误用"命名诊断+计数" |
| **D4** | **后端 target 拆分** | 甲：现在拆／乙：先补边界盲区，拆分延后 | **乙** | 编译收益≈0；拆分价值是链接级强制，可推迟 |
| **D5** | **窗口归属 + input** | 甲：Engine 拥有 WindowSystem + 做 input（一次改到位）／乙：保持现状写契约、不做 input | **甲**（若确认要 input；否则乙，但不要停在中间态） | 决定 P5 是否存在；若先做 input 后改归属 = 接口改两次 |
| **D6** | **M6b 有意改基线** | 甲：批准"16 材质实例 / 2–3 PSO"实验并同步基线／乙：保持 2 材质/2 PSO | **甲**（PSO KPI 才有鉴别力；保留 8/8 分组让切换数有真值） | 不批准则 PSO KPI 继续偏弱，M6b 降级为纯统计 |
| **D7** | **bindless / M7 范围 / glTF** | bindless：甲不做（默认）／乙 bounded(16)；M7：甲 M7a+M7b／乙只 M7a／丙量后定；glTF：甲最小子集 | **bindless 不做；M7 量后定；glTF 最小子集** | 防止半套机制与 scope creep |
| **D8** | **文档接线** | 甲：蓝图=目标真源、roadmap=排期真源；refactor-plan 降为技术债台账／乙：保持现状 | **甲**（否则"下一步"继续两处） | 不决定则文档断裂带继续扩大 |

---

## 12. 文档与 roadmap 接线（把蓝图变成"下一步"）

### 12.1 文档职责（固定，不再漂移）

| 文档 | 管什么 | 不管什么 |
|---|---|---|
| **`docs/engine-architecture-blueprint.md`**（本文） | 目标体系、层职责、不变量、阶段依赖、UE 对照 | 不写"当前做到哪一步/下一步" |
| **`docs/roadmap.md`** | 当前阶段、**下一步**、状态摘要（只指向权威） | 不复述设计；不引入新编号 |
| `docs/architecture-defect-registry.md` | 缺陷清单 + 验证纪律 | 不记排期 |
| `docs/architecture-refactor-plan.md` | 技术债台账 + 历史轮次记录 | **不是排期**（加头注：历史/技术债，不声明"下一件该做的事"） |
| `docs/rendering-pipeline-design.md` / `render-thread-design.md` / `renderer-layer-proposal.md` / `material-abstraction-layers.md` | 各子系统设计与理由（证据） | 不再各自声称"下一步"；状态表加"摘要+权威链接" |
| `docs/ue-*.md` / `docs/research/**` | UE 对照与外部证据 | 不含本项目排期 |
| 各层 `README.md` | 阅读指南、文件速查、硬性规则 | 不写进度表（只写"哪些是活的"） |
| `README.md`（根） | 构建/验证入口 + 文档索引（摘要） | 不含"下一步" |

### 12.2 `roadmap.md` 建议补丁（需你批准后我再改）

1. **§2 编号约定**：追加一行——"**P0–P6**：体系阶段（定义在 `engine-architecture-blueprint.md` §8；
   只表示依赖顺序，当前阶段由 §4.2 记录）"。
2. **§3.1 已完成**：补第 21–22 轮（帧同步提层、注入开关、删调试遗留/死代码）与 D24② 结案。
3. **§3.2**：标题改为"历史（已全部完成）"；补 P0–P6 的当前状态表（指向蓝图 §8）。
4. **§4.2**：改写为"当前阶段：P0（判据与文档收口）→ 下一步：P0 的 A1–A8（见蓝图 §8.1）"；
   之后每完成一个阶段只改这里。
5. **§5 文档地图**：补 `engine-architecture-blueprint.md`；标注 `architecture-refactor-plan.md` 为技术债台账。

### 12.3 本文与上一轮审查/设计证据的关系

- 审查报告：`docs/engine-review-2026-10-17.md`（问题与实测基线）。
- 设计证据（会话内、未入库）：`build/architecture-2026-10-17/ue-reference-sheet.md`（UE 对照）、
  `frame-rhi-target.md`（Frame/RHI 详细设计）、`renderer-content-target.md`（Renderer/内容/宿主/验证详细设计）。
- 本文是可执行的汇总；三份设计证据里**未进本文的细节**（接口草案全文、注入矩阵、迁移清单）
  在实施对应阶段时作为工作底稿使用。

---

## 附录 A：关键接口草案速览

```cpp
// runtime/frame/frame_context.hpp —— 帧身份唯一真源（POD，不 include RHI）
struct FrameContext
{
    uint64_t frame_number{0};       // 单调 +1；唯一写者=生产侧
    uint32_t slot{0};               // 派生：frame_number % frames_in_flight
    uint32_t frames_in_flight{2};   // 来自 DeviceCaps 实测值
    uint32_t width{0}, height{0};   // 交换链实际尺寸（不是请求值）
};

// runtime/frame/frame_queue.hpp —— 通用原语（POD 载荷，不 include 渲染）
template <typename Payload, uint32_t MaxReady>
class FrameQueue
{
    static constexpr uint32_t kCapacity = MaxReady + 2;   // Producing 1 + Reading 1 + Ready MaxReady
    // 唯一存储：SlotState m_slot_state[kCapacity]; uint32_t m_ready_head;
    // 其余全部派生；不变式 I1–I9 在锁内检查，违约 → 计数 + fatal
};

// runtime/frame/frame_fence.hpp —— 对标 UE FRenderCommandFence
enum class WaitResult : uint8_t { Ok, Timeout, Stopped, NotInitialized };
class RenderFence
{
    void Begin();
    WaitResult Wait(uint32_t timeout_ms);   // 有界
    bool IsComplete() const;
    uint32_t FramesBehind() const;
    uint32_t MaxFramesBehind() const;       // 累计高水位（环验收判据）
};

// runtime/render/renderer/frame_packet.hpp —— 载荷 + pass 列表（POD、定长）
struct FramePass
{
    RHI::TextureHandle color[8]; bool color_is_swap_chain[8]; uint32_t color_count{0};
    RHI::LoadOp color_load[8]; float color_clear[8][4]; RHI::ResourceState color_before[8];
    RHI::TextureHandle depth; bool has_depth{false};
    RHI::LoadOp depth_load; float depth_clear{1.0f}; RHI::ResourceState depth_before;
    RHI::BindGroupHandle frame_bind_group;
    uint32_t object_begin{0}, object_count{0};
    PassResourceDecl resources[8]; uint32_t resource_count{0};   // M7a
    bool writes_swap_chain{false};                                // M7b 根
    const char* debug_name{nullptr};
};

// runtime/render/rhi/diagnostics.hpp —— 新增公共头（纯 POD）
enum class DeviceStatus : uint8_t { Ok, DeviceLost, SwapChainOutOfDate, Suspended };
struct FrameResult { DeviceStatus status; bool presented; uint64_t submitted_frame_count; uint64_t gpu_fence_value; };
struct AdapterInfo { uint32_t index; char name[128]; uint32_t vendor_id, device_id; uint64_t video_memory; bool is_software; };
struct SwapChainInfo { uint32_t width, height; TextureFormat format; uint32_t buffer_count; bool is_valid; };

// runtime/host/input.hpp —— 帧快照（headless 可测状态机）
struct InputSnapshot
{
    static constexpr uint32_t kMaxKeys = 256;
    bool down[kMaxKeys], pressed[kMaxKeys], released[kMaxKeys];
    float mouse_dx{0}, mouse_dy{0}, wheel{0};
};

// 结果行协议（每个探针退出前恰好一行）
// DAEDALUS_RESULT schema=1 check=scene ok=1 passes=2 draws=32 geometry=43699 clear=877901 all_zero=0 hues=6
```

## 附录 B：当前 → 目标迁移映射（按阶段增量做）

| 当前路径 | 目标 | 阶段 | 说明 |
|---|---|---|---|
| `runtime/frame/frame_packet.{hpp,cpp}` | 拆为 `frame/frame_types|context|progress|queue|fence`（通用）+ `renderer/frame_packet.{hpp,cpp}`（载荷） | P1 | 只移动+改 namespace；调用点名不变 |
| `runtime/render/rhi/device.hpp` 的诊断 POD | `rhi/diagnostics.hpp` | P1 | 纯机械移动；引用不变 |
| `runtime/render/rhi/d3d12|vulkan/*` | 保持（私有头只被自己 .cpp include） | P1 | 边界 v2 纳入 test 层与层方向 |
| `runtime/render/renderer/*` | + `render_graph.{hpp,cpp}`、`passes/` | P2/P3 | 新增文件，不搬旧文件 |
| `runtime/render/scene/*` + `runtime/render/resource/*` | 保留为渲染侧；glTF 放 `resource/gltf/`；P4 视需要拆 `content/` | P4 | 避免大爆炸；先加目录再迁 |
| `runtime/window/*`、`runtime/input/*`、`runtime/engine.*`、`runtime/context/*` | 目标 `runtime/platform/` + `runtime/host/` | P5 | 与 D16 甲同批搬家（方向检查先上） |
| `engine/test/*` | 加 `unit_probe.cpp`、拆分 acceptance、`baseline.json` | P0/P6 | 探针文化保留 |

## 附录 C：证据索引

| 主题 | 证据 |
|---|---|
| 审查总报告（问题/基线/实测） | `docs/engine-review-2026-10-17.md` |
| 帧同步证据（S01–S20） | `build/review-2026-10-17/sync-findings.md` |
| RHI 证据（R-01…R-15、C1–C11） | `build/review-2026-10-17/rhi-findings.md` |
| 渲染器/宿主/内容证据（N1–N8、M6/M7） | `build/review-2026-10-17/renderer-findings.md` |
| 基线实测（签名/压测/环境限制） | `build/review-2026-10-17/baseline.md` |
| UE 机制对照（57 行 + 反面教材 + 优势维度） | `build/architecture-2026-10-17/ue-reference-sheet.md` |
| Frame/RHI 详细设计（1380 行） | `build/architecture-2026-10-17/frame-rhi-target.md` |
| Renderer/内容/宿主/验证详细设计（1851 行） | `build/architecture-2026-10-17/renderer-content-target.md` |

---

*本文只做目标体系设计，未修改任何源码。落地顺序与验收以 §8 为准；当前阶段与"下一步"只以
`docs/roadmap.md` §4.2 为准。*
