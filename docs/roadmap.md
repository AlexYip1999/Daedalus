# 排期单一真源

> **这份文档只回答一个问题：下一步做什么。**
>
> 2026-09 建立。建立它的直接原因是：**四份文档各自声称自己是"下一步"，
> 而且其中两处的"第 2 步"指的是完全不同的东西。**

---

## 一、为什么需要它

### 1.1 四份文档，四种编号

| 文档 | 它的编号 | 它的"第 1 步" | 它的"第 2 步" |
|---|---|---|---|
| `rendering-pipeline-design.md` §4 | **M0 – M7** | M1 RHI 接口层 | M2 命令提交 + 交换链 |
| `renderer-layer-proposal.md` §6 | **第 1 – 4 步** | `Renderer` 骨架 | **`EndPass` 排序** |
| `render-thread-design.md` §5 | **第 0 – 5 步** | 线程归属断言 | **`RenderMode` + `RenderOnce`** |
| `ue-critique-and-our-roadmap.md` §4 | **第 0 – 2 步** | `Renderer` 骨架 | **声明式 pass 描述** |

**"第 2 步"有三次不同的含义**，而三份文档都只写"第 2 步"。
单独读任何一份都不歧义 —— 放在一起就无法引用。

### 1.2 三处"下一步"

| 文档 | 位置 | 原话 |
|---|---|---|
| `rendering-pipeline-design.md` | §4 的 `M6` 小节标题 | `### M6 — 渲染器成型（**下一步**）` |
| `renderer-layer-proposal.md` | §9.1 决策表第 4 行 | 顺序改为 `1 → 3 → 4 → 2` |
| `render-thread-design.md` | §5 的落地表 | 表里第 1 行是待办 |

三处互相不知道对方存在。**这不是笔误，是排期没有单一真源。**

> 本文**不写行号**。上面三个位置第一次是被行号（976 / 507 / 514）记录的，
> 而修改文档就会让它们漂 —— 引用小节名不会。

### 1.3 一份没被记下来的依赖

> **渲染线程的 T4（内容创建回调 + 初始化时序搬迁）依赖 R4（材质系统）。**

T4 要搬的三块是 `CreateShaders / CreatePipeline / CreateObjects` ——
而 R4 的材质系统**要重写这三块**（`renderer-layer-proposal.md:525` 明写
`SetPreRecordCallback` 与 `index_buffer_override` 都是 M6 的占位，
材质定下来就该删）。

先搬后改 = 白搬一次。**所以 T0–T5 不可能在 R4 之前走完。**

这条依赖此前**只存在于推理里**：`render-thread-design.md` 全文
0 次提到 M6 或"材质"。本文 §4 把它画出来。

---

## 二、编号约定

为了让"第 N 步"能跨文档引用，**每条工作线给一个前缀**：

| 前缀 | 线 | 定义在哪 |
|---|---|---|
| **M0–M7** | 里程碑（能做到什么） | `rendering-pipeline-design.md` §4 |
| **R1–R4** | `renderer/` 层的落地顺序 | `renderer-layer-proposal.md` §6 |
| **T0–T5** | 渲染线程的落地顺序 | `render-thread-design.md` §5 |
| **L1–L3** | 抽象层次（长期方向） | `ue-critique-and-our-roadmap.md` §4 |
| **P0–P6** | 体系阶段（依赖顺序；定义在 `engine-architecture-blueprint.md` §8） | `engine-architecture-blueprint.md` §8 |

**在本文里一律用前缀。** 各文档内部仍可写"第 2 步"（在它自己的上下文里
不歧义），但**跨文档引用必须带前缀** —— 否则就是 §1.1 那张表的重复。

---

## 三、当前位置

### 3.1 已完成

| 编号 | 内容 | 验收依据 | 提交 |
|---|---|---|---|
| M0 | 工程基线 | — | — |
| M1 | RHI 公共接口层 + D3D12 设备 | `--contract` 64/0 | — |
| M2 | 命令提交 + 交换链 + N-buffering | `--swapchain-probe` 6 条断言；`rhi_clear` 1000 帧干净退出 | — |
| M3 | 着色器 + PSO，出三角形 | `--triangle-probe` 两后端 `clear=173952 triangle=52004` | — |
| M4 | 资源系统 Buffer / Texture / 上传 | `--cube-probe` `173756/56644`；`--texture-probe` 两后端同一纹素 | — |
| M5 | 同步合并 + 第二个后端验证 | `--backend-probe` 34 步；四个探针两后端**逐字节相同** | — |
| R1 | `Renderer` 骨架 + `RenderObject` | `--scene` 两后端 `43699/877901/0/7`（改前改后一致） | — |
| R3 | `EndFrame` 的"未结束 pass"报告 | `--selftest` 用例 5：**注入后两条断言 FAIL** | `751a574` |
| T0 | `core/thread/` 最小线程原语 | `--thread-probe` 4/4；注入后第 4 条 FAIL | `94937cf` |
| T1 | 线程归属契约 + Debug 断言（**设备所有者**语义） | `--affinity-probe` 两后端各 `16 of 16 refused`；**四次注入全部命中**（见 `render-thread-design.md` §3.4c） | `e9e5d3e` |
| T2 | `RenderMode` 枚举 + 统一的 `RenderOnce()` | `--scene` **四种组合**（两后端 × 默认/显式）全部 `43699/877901/0/7`；注入"分派到空操作" → `all_zero=921600`、三条断言 FAIL | `81f7569` |
| T3 | `FramePacket` + 双缓冲队列（不真起线程） | 验收脚本新增 `[t3]` 块：两后端 **threaded 与 immediate 像素相同**（`43699,877901,0,7`）+ 每帧都经过队列；**四次注入全部命中**（见 `render-thread-design.md` §5.0f） | `b8c9b0c` |
| R4c | 两种材质 + 逐绘制切换 + `FrameStats::pipeline_switches` | 四组合（两后端 × 两模式）签名一致 `43699,877901,0,6`；**两后端各 13 次切换 / 16 次绘制**；验收脚本两条新检查；**两次有效注入全部命中** | `8047b35` |
| R2 | `EndPass` 排序（稳定，键 = `sort_key` 升 → 管线升） | `pipeline_switches` **13 → 2**（提交顺序 12 次材质转移 → 发出顺序 1 次）；像素签名**逐字节不变**；注入"排序不做事" → 两后端 exit 1、验收脚本 exit 1 | `2677323` |
| T4 | 内容创建回调 + 初始化时序搬迁 | 四组合签名**逐字节不变**；回调自报线程身份（`device owner 1, same`）；注入"回调失败" → `Initialize` 回滚、exit 1 | `a3b5ce5` |
| — | 双缓冲的背压（T5 的副产品，独立提交） | 四组合签名**逐字节不变**；**T3 下无法被证伪**（同线程天然交替）—— 但 T5 接上后去掉它会挂起，那时它才第一次真的工作 | `bbb7190` |
| T5 | 真起渲染线程，`Threaded` 模式生效 | 四组合（两后端 × 两模式）签名一致 `43699/877901/0/6`；验收脚本新增线程身份检查（`mine=2 != caller=1`），**注入"谎报 id" → 两后端各 2 条 FAIL、exit 1**；`--selftest` 等全部探针照常 | — |
| 第 21 轮 | 不变式可证伪注入（INV 0→2400）+ 帧同步提层 `runtime/frame/` + 边界检查纳入 `frame/` | 四组合签名不变；`--suspend-shutdown-probe` 5/5 | `ef2008d` |
| 第 22 轮 | 删调试遗留（HOLD_FOR_DEBUGGER / RESIZE_SLEEP）与死代码（`Consume` / `Acquire`）；一次"全等待加超时 + 丢帧"实验造成 64.9s 回归并回退 | 四组合签名不变；`--test-all` 22/22 | `92187f8` / `f71ac29` |
| **P0-A1** | 帧同步累计观测（`MaxFramesBehind`/`InvariantViolationCount`/`OutOfOrder`/`WaitTimeout`）+ 交叉不变式 `published-consumed==ReadyCount` + fatal 传播 + `--scene` 三条累计判据 | 注入打开 → `exit=1`；恢复后四组合签名 `43699/877901/0/6`；threaded `max_frames_behind=1`、INV=0、out_of_order=0 | 未提交（2026-10-17） |
| **P0-A2** | Vulkan `GetFrameIndex()` 恒 0 修复 + 双后端 4 条契约断言 | `--backend-probe` 两后端序列 `0 1 0 1 0 1`；四组合签名不变 | 未提交（2026-10-17） |
| **P0-A3** | resize 后相机 aspect 更新；resize 意图所有权收口（生产方独占）；删零调用 `ApplyPendingResize`；默认 resize 0x0 清理 | `800x600` 覆盖率 6.32%（修前 4.74%）；`aspect=w/h` 断言绿；四组合签名不变 | 未提交（2026-10-17） |
| **P0-A4** | 清理调试遗留/空判据/死分支：回读前 DIAG、0x0 resize、no-op Step、`TRACE_TAKE` getenv、`make_unique` 死分支、包大小 `x4` | `--scene` 输出无 DIAG/0x0；包打印 `106688×4=426752` 正确 | 未提交（2026-10-17） |
| **P0-A5** | `DAEDALUS_RESULT` 机器可读结果行（`--scene` / `--test-all`）+ `probe/result_line.hpp` | 两个入口各恰好一行，字段与基线一致；验收从此不依赖人类文本格式 | 未提交（2026-10-17） |
| **P0-A6** | `engine/test/baseline.json` 单一基线源 + `scripts/check_docs_numbers.ps1` | 脚本 exit 0；注入错误数字 → exit 1（已实测） | 未提交（2026-10-17） |
| **P0-A7** | 文档止血：known-issue ×2、registry（D24 结案/批次表）、根 README、render/cmake README、`frame/README.md`、渲染设计文档过期段 | 12 类过期字符串 0 命中；markdown 相对链接 0 失效 | 未提交（2026-10-17） |
| **P1c-1** | `TextureCopyRequirements.dst_offset_alignment` 由后端回报，两个后端用**同一字段**校验（R-06） | `--format-probe` 两后端各 3 条断言（D3D12=512 / Vulkan=4）；四组合签名不变 | 未提交（2026-10-17） |
| **P1a-部分** | 删除已死信用机制：`CountedSemaphore`、`ReturnAllCredits`、`AvailableSlotCredits`、`PRODUCER BLOCKING`、假不变式（S04；约 −200 行 + 一个竞态面） | 四组合签名不变；`--suspend-shutdown-probe` 5/5；`--test-all` 14/22；`git grep` 机制零命中（仅注释） | 未提交（2026-10-17） |
| **P1c-1b** | 新增 `rhi/diagnostics.hpp` + `Device::GetSwapChainInfo()`（C1b）：交换链**实际**尺寸/格式/缓冲数 | `--swapchain-probe` 两后端新增 3 条断言；Vulkan 实测请求 1024x576 而实际 640x360，被如实回报且与后备缓冲一致 | 未提交（2026-10-17） |
| **P1c-C4** | `Device::SetResourceState(BufferHandle)`（R-05）：buffer 跨帧初始状态终于有公共**写**入口 | `--backend-probe` 两后端各一条 set→get 往返断言；`--contract` 65/0（新增预算检查） | 未提交（2026-10-17） |
| **P1c-B2/B4** | 删除四类"虚胖"公共面：`FenceHandle/CreateFence/Destroy(Fence)`、`TextureViewHandle`、`QueueType`（`GetCommandList(QueueType)` → 无参）、`ShaderStage::Compute`/`ShaderVisibility::Compute`、`DeviceCaps.timeline_fence`；`--contract` 打印 `api-budget` | `api-budget: device=41 command_list=20 total=61/66`；`--affinity-probe` 两后端 5/5；`--backend-probe` 删掉假能力断言后仍 DONE；四组合签名不变 | 未提交（2026-10-17） |
| **P1c-C3** | 静态 `Device::EnumerateAdapters(api, out, capacity)`（registry 函数表；D3D12 临时 factory / Vulkan 临时 instance） | `--backend-probe` 两后端：cap=0 查询、填充返回总数、枚举列表包含 `Create()` 选中的那块（实测 D3D12 6 块 / Vulkan 5 块） | 未提交（2026-10-17） |
| **P1c-C6** | `Device::GetShaderBytecodeFormat()`；场景 setup 用它校验 `shader_extension`（设备为真源）；新增注入开关 `--scene-shader-extension` | 正常四组合绿；故意错配扩展名时两后端均 exit=1 + 明确报错；`--help-probe` 24 拼写（`api-budget` 62/66） | 未提交（2026-10-17） |
| **P1c-C1** | `DeviceStatus` + `FrameResult`：`EndFrame()` 返回帧结果（presented/status/提交帧号/fence 值）；`Renderer::EndFrame` 原样上交；`EngineRenderContext` 消费 DeviceLost → 停渲染线程、OutOfDate → 报告继续 | 注入 `kInjectDeviceLost=true`（编译期）→ threaded 场景 `exit=1` 且打印 "device lost ... stopping the render thread"；恢复后四组合全绿；`--backend-probe` 两后端帧结果连续性断言 ok | 未提交（2026-10-17） |
| **P1a-边界 v2** | `engine/test` 纳入边界检查（第 3 层）；三层文件计数基线（28/14/6）由 CMake 传入；新增 `scripts/check_layering.ps1` 层方向检查（蓝图 §4.2），两条带缺陷号的待迁移边（S12/P1a、D16/P5）且消失即失败 | 构建期四目标全绿；注入 core→renderer → 退出码 1；伪造豁免 → `no longer exists` + 退出码 1；计数传错 → 失败（实测 27 vs 28） | 未提交（2026-10-17） |
| **P1a-队列拆分** | `frame/frame_queue.hpp`：`FrameQueue<Payload, MaxReady>` 模板（槽位=MaxReady+2，当前 3）；载荷 `FramePacket` 移到 `render/renderer/frame_packet.hpp` + 一行别名；帧序判据改由队列维护发布序号 | 包大小 **106688 B ×4 = 426752**、槽位 3、四组合签名逐字节不变；`--scene --render-mode threaded` 注入不变式开关 → exit 1 + `SLOT INVARIANT VIOLATED`，恢复全绿；layering 待迁移边 2→1（`frame->renderer` 消失，脚本当场要求删除） | 未提交（2026-10-17） |
| **P1d-1** | `frame/render_fence.hpp`：`FrameProgress` / `WaitStatus` / `WaitResult` / `RenderFence`；`EngineRenderContext` 提供 `BeginFence / IsFenceComplete / WaitForFence / FramesBehind / MaxFramesBehind`，`WaitForRenderedFrames` 改为返回 `WaitResult`，`Suspend/Resume` 返回 bool；回读路径超时/未取得独占 → 放弃回读（`valid=false`） | 四组合签名不变；回读路径改用 fence（threaded 正常）；`fence_timeouts=0` 进入结果行；`--suspend-shutdown-probe` 3/3 | 未提交（2026-10-17） |
| **P1d-2** | `FrameContext` 帧身份单一真源：新增 `frame_number`/`frames_in_flight`；尺寸改用交换链**实际值**；G2 断言 `slot == frame_number % fif`；`ContextState` 单状态机（6 态）+ 非法转移计数；两处 `kInject*` 注入（帧身份 / 状态机） | 正常路径 `frame_violations=0 context_violations=0`、结果行新增字段；注入帧身份 → `--scene` exit=1 + `FRAME IDENTITY VIOLATED`；注入状态机 → exit=1 + `CONTEXT STATE VIOLATION`；恢复全绿 | 未提交（2026-10-17） |
| **P2-M6a-a** | `FramePacket::passes[]` 定长 pass 列表（kind / first_object / object_count / load 语义 / AddPass 溢出计数）；`RenderOnce` 按 packet 循环 pass；`Renderer::EndPass` 拥有 `EndRenderPass`；`FrameStats` 增 `passes / distinct_pipelines / barrier_count`；场景 KPI 断言 passes/distinct/barriers | 四组合签名不变；结果行新增 `passes=1 distinct=2 barriers=1`；注入"多一个空 pass" → `--scene` exit=1；全部探针/test-all 绿 | 未提交（2026-10-17） |
| **P2-M6a-b** | depth prepass 第二 pass：场景新增 depth-only PSO（写掩码 0 + 深度写开），主通道 PSO 深度 ReadOnly；`Renderer::PassDesc.depth_only` + pass 级 PSO override + 深度状态显式转换（DepthWrite/DepthRead）；Vulkan 后端修两处写死（depth-only pass 被拒、深度附着 imageLayout 不看实际状态） | 像素签名不变 `43699/877901`；KPI **passes=2 draws=32 distinct=3 switches=3 barriers=5**（有意基线变化，baseline/docs-numbers 同步）；注入跳过 prepass → `--scene` exit=1 且三条 KPI 断言全红、像素不变；两后端四组合绿 | 未提交（2026-10-17） |
| **P2c-M6b** | 16 材质实例 / 2 条材质 PSO（+depth prepass = 3 distinc）/ 8-8 分组：场景改为 16 个 `CreateMaterial`（0–7 管线 A 无 set2，8–15 管线 B 每实例独立 tint 常量）；`FrameStats.distinct_materials` + `GetEmittedPipelineOrder`；排序判据改按**管线**转移；PSO KPI 四指标进结果行（`pso_created/pso_cache_hits/pso_used_never/distinct`）；删掉源码里 4 处 `--dump-psos` 悬空注释 | 两后端结果行一致：`instances=16 pso_created=3 pso_cache_hits=0 pso_used_never=0 distinct=3`；像素**有意变更**（geometry 43699→43688，clear/hues 不变）并同步 baseline；注入"实例塌缩"→实例断言 exit=1；注入"PSO 去重少报一条"→distinct 断言 exit=1；恢复全绿 | 未提交（2026-10-17） |
| **P3-M7a** | `renderer/render_graph.{hpp,cpp}`：纯 CPU 线性 RDG 计划器（声明 Resource→自动屏障、无写声明剔除）；`Renderer::PassDesc.resources[]`；`BeginPass` 改由计划器给屏障/剔除，执行侧只照计划发命令；场景结果行新增 `culled/mismatched` | `--contract` 新增 4 条 headless 检查（剔除/自动屏障/已就位不发/注入可观）；四组合签名与 `barriers=5 mismatched=0 culled=0` 不变；注入只读 pass → `culled=1` + exit=1；注入错误 before → D3D12 `transition REJECTED` + exit=1；边界公共层 29→31、contract 65→69 同步 | 未提交（2026-10-17） |
| **P3-M7b** | 链式死输出剔除：`RenderGraph::ComputeLiveness`（倒序活跃性分析：写入被后续 pass 读，或为外部输出，否则死）；`RenderOnce` 在执行前对整帧求 live，跳过死 pass；`FrameStats.culled_dead_output_passes` + 结果行 `dead_output` 入 baseline | `--contract` +2 条 headless 检查（链式 live / 外部输出保活）→ **71**；正常帧 `dead_output=0`；注入"写深度但之后无人读"→ `dead_output=1` + exit=1、像素不变；M7a 只读注入仍 exit=1（改由 dead_output 断言捕获）；四组合与 acceptance 基线不变 | 未提交（2026-10-17） |
| **P4a** | glTF 最小子集**加载器**（纯 CPU）：接线已有的 nlohmann/json（3rdparty 里此前未接）；`resource/gltf_loader.{hpp,cpp}` 支持 POSITION/NORMAL/COLOR_0（float 或 u8 normalized）、u16/u32 索引、bufferView/accessor、base64 data URI 与外部 buffer、节点 TRS/单 scene；节点 matrix/children/skins/多 scene 显式报错；新增 headless `--content-probe`（正/反/可复现三组判据，19 条 Step） | `--content-probe` 两后端无关、exit 0；坏 JSON/缺失文件被拒绝且错误非空；注入 `kInjectDropIndices` → 索引断言 FAIL + exit=1；probe 层 14→15、长选项 23→24/拼写 24→25、test-all 14/22→15/23、公共层 31→33 全部 baseline/docs 同步 | 未提交（2026-10-17） |
| **P4b** | `--scene` 接入 glTF 实例列表：`SceneDesc.gltf_path`（nullptr = 默认硬编码）；`SceneObject` 增加 `index_count/persistent_id/TRS/use_static_transform`；`math.hpp` 新增 `MakeTRS`（四元数 TRS，行向量约定，旧路径逐位不变）；资产加载器错误显式传播；`--scene-gltf <path>` 手动入口 + `--scene-asset-probe` 独立 GPU 探针（资产模式断言：object 数=节点×primitive、draws=实例×passes、回读可见、aspect） | **抓到一个真实缺陷并修**：资产分支最初 `return CreateObjectsFromGltf` 提前返回，跳过了函数尾部"每帧常量 CB + set 0 bind group"创建 —— 统计全正常（draws=32/passes=2/distinct=3）但整屏只有清屏色（`view_proj` 是垃圾、几何被裁光）；改为两内容路径汇合到同一尾部初始化。修复后两后端 `scene-asset ok=1 objects=2 geometry=128272` 逐字节一致；默认 `--scene` 签名仍 `43688/877901/0/6`；注入 `kInjectSkipAssetNode` → 数量断言 FAIL + exit=1；缺文件 → `cannot open file` + exit=1；长选项 24→26/拼写 25→27、test-all 15/23→16/25 同步 | 未提交（2026-10-17） |
| **P5a** | 输入帧快照状态机（纯 CPU）：`frame/input_snapshot.hpp`（不可变快照：pressed/released 边沿、鼠标位移/滚轮、失焦标记）+ `input/input_system.{hpp,cpp}`（事件环 + 帧号严格 +1 + 失焦清 held + 队列溢出丢最旧并计数）；新增 headless `--input-probe`（30 条 Step） | 两注入必红：`kInjectStaleSnapshot`（快照不前进）→ 帧号/边沿断言 FAIL + exit=1；`kInjectFocusLostKeepsKeys`（失焦不清 held）→ 失焦断言 FAIL + exit=1；恢复 exit=0。计数：公共层 33→36（含新增 `input/` 边界扫描覆盖）、探针层 15→16、长选项 26→27/拼写 27→28、test-all 16/25→17/26 全部 baseline/docs 同步 | 未提交（2026-10-17） |
| **P5b** | 窗口/输入归属反转（D16 甲收尾）：`frame/engine_runtime_context.hpp` 取代 `context/engine_context.hpp`（内容只收 `void* native_window` + 实际尺寸 + 输入快照）；`Engine` 创建/拥有/销毁 `WindowSystem` + `InputSystem`，新增 `Tick()`/`ShouldClose()`/`RequestWindowResize()`；resize 收成**单一意图通道**（宿主比较实际尺寸 → `OnResizeIntent`，内容不再问窗口）；`SceneContext` 删除窗口创建/查询；探针循环改用 `Engine::Tick` | **layering 待迁移边 0 条**（`scene -> host` 消失，allowlist 清零且"消失必须失败"守卫保留）；默认签名不变 `43688/877901/0/6`；resize 800x450 两模式 `17065/342930` 不变；新增判据"resize 意图必须到达回读尺寸"；注入 `kInjectDropResizeIntent` → `the requested resize reached the readback buffer` FAILED + exit=1（geometry 仍 43688），恢复 exit=0；边界公共层 36→37、docs/registry 同步（D16/D17/D19 结案） | 未提交（2026-10-17） |
| **P6a** | 工程化入口：`--unit-probe`（单进程聚合 headless：契约 + 输入状态机 + glTF 内容，单退出码，`subchecks` 计数本身是判据）；`scripts/run_ci.ps1`（5 相位：docs/headless/build/gpu/acceptance；每个子进程有超时，超时=124；`-HeadlessOnly` 无 GPU 可跑；boundary 期望计数从 `baseline.json` 读取，不手写） | `--unit-probe` 两注入：`kInjectUnitProbeSkipCheck` → `subchecks=2` + exit=1，恢复 exit=0；`run_ci.ps1 -HeadlessOnly` PASS；长选项 27→28/拼写 28→29，baseline/docs 同步 | 未提交（2026-10-17） |
| **P6b** | acceptance 收口：脚本内注入 **22 条** `[acceptance-phase]` 机器可读标记（纯增量、不改控制流）；CI 在 acceptance 失败/结束时报告 `phases reached: N (last: ...)`，把巨石失败定位到段；`docs/p6-closure.md` 记录未做项（acceptance 物理拆分 / 后端 target 拆分按 D4=乙 / C2 可选）与理由；`docs/p0-p6-completion-audit.md` 做 P0–P6 逐阶段证据核对 + 注入矩阵 + 已知未做项 | acceptance 完整运行仍 97 OK / 2 已知环境 FAIL，22 相位标记齐全（last=`6_no_live_resources_leaked_at_shutdown`）；CI 相位报告生效；四组合/全探针/构建期检查不变；docs 收口文件入档 | 未提交（2026-10-17） |

> **T3 落地时发现两条设计文档没预料到的事**（都写进 `render-thread-design.md` §5.0f）：
>
> 1. 包里的 slot 相关句柄**必须是每 slot 一份的数组**。否则生产方要先知道
>    frame slot，而那只有消费方（调过 `BeginFrame` 之后）才知道 ——
>    生产会被逼回渲染线程，队列白建。
> 2. **双缓冲的"换块"性质像素验不出来**：生产者与消费者同线程时，
>    "永远用同一块"也能画出完全正确的画面（实测：一个字节都没变）。
>    所以它必须单独断言，而那条断言又**必须计入退出码**。

> **T1 落地时改掉了原设计的一处**：原本记的是"帧所有者"（`BeginFrame` 时记下
> 调用者），改成"**设备由谁创建就归谁**" —— 因为前者盖不住帧外的调用，
> 而资源创建恰恰是渲染线程化之后最需要搬的那部分。
> 完整推理与四个方案的对照见 `render-thread-design.md` §3.4b / §5.0d。

> **R3 此前是"写了但没被证明"**：`Renderer::EndFrame` 与
> `Renderer::Shutdown` 各有一条「pass 还开着」的检查，但全仓库没有一处
> 故意不调 `EndPass`。`751a574` 补上用例 5 + 两条断言，并做了注入验证
> （把 `m_in_pass` 改成恒 false → 两条断言 FAIL，其余 10 条全部照常 OK）。

### 3.2 历史（已全部完成，保留作为依赖记录）

> **本节标题原为"未开始"**；表内 T4/T5/R4/R2 实际已全部完成，M6 的材质部分也已完成。
> 保留这张表是因为它记录了"哪些步骤曾经互相挡着"。
> **M6 余下部分与 M7 不再按这里排期** —— 它们作为体系阶段 P2/P3 执行
> （见 `engine-architecture-blueprint.md` §8 与本文 §4.2）。

| 编号 | 内容 | 依赖 | 状态 |
|---|---|---|---|
| T4 | 内容创建回调 + 初始化时序搬迁 | T3（✅）**且 R4**（✅） | ✅ **完成**（落地记见 `render-thread-design.md` §5.0g） |
| T5 | 真起渲染线程 | T4（✅） | ✅ **完成**：渲染线程自己建设备（`mine == owner`），四组合像素一致；落地记见 `render-thread-design.md` §5.0h |
| R4 | 材质系统 | 无 | ✅ **完成**：`R4a` / `R4b` / `R4c` |
| R2 | `EndPass` 排序 + `FrameStats` | R4（✅） | ✅ **完成**：切换 13 → 2 |
| M6 | 渲染器成型（材质 / 多 pass / PSO KPI / bindless / glTF） | M5 | 材质部分已完成（= R4）；余下：多 pass / PSO KPI / bindless / glTF |
| M7 | 线性 Render Graph | M6 | — |
| L1–L3 | 抽象层次演进 | 长期 | 见 `ue-critique-and-our-roadmap.md` |

> **这条岔路已经关闭**（A 被选中，`R4a`–`R4c` + `R2` 已走完）：见 §4.3。

---

## 四、依赖图与唯一的"下一步"

### 4.1 关键路径

```
                    R4 ≡ M6（材质系统）
                       ✅ R4a–R4c + R2 已完成
                          │
          ┌───────────────┼───────────────┐
          ▼               ▼               ▼
         R2 ✅           T4 ✅           M7
      （排序 13→2） （初始化搬迁）  （Render Graph）
                          │
                          ▼
                         T5 ✅
                  （真起渲染线程）
                  = 模式开关真正生效

  两条链都走完了，**没有被挡住的编号**：
    T0 ✅ → T1 ✅ → T2 ✅ → T3 ✅ → T4 ✅ → T5 ✅
    R4a ✅ → R4b ✅ → R4c ✅ → R2 ✅
  剩下的是 M6 的余下部分（多 pass / PSO KPI / bindless / glTF）与 M7。
```

### 4.2 当前阶段：**P0「判据与文档收口」—— 已逐条完成（2026-10-17）**

> 体系阶段的定义与依赖顺序在 `engine-architecture-blueprint.md` §8；
> **本文只记录当前阶段与下一步**。M6/M7 不再单独排期 —— 它们是 P2/P3 内部的子里程碑。

**P0 完成清单**（每条都有可复跑判据；记录见 §3.1 的 P0 行）：

| 项 | 内容 | 判据 |
|---|---|---|
| A1 | 帧同步累计观测 + 交叉不变式 + fatal 传播 + 场景累计判据 | 注入 `kInjectSlotInvariantViolation=true` → `exit=1`；恢复后四组合签名不变、`max_frames_behind=1`、INV=0、out_of_order=0 |
| A2 | Vulkan `GetFrameIndex()` 修复 + 双后端契约断言 | `--backend-probe` 两后端序列 `0 1 0 1 0 1`；四组合签名不变 |
| A3 | resize/aspect 收口 + 意图所有权 + 删死代码 | `800x600` 覆盖率 6.32%（修前 4.74%）；`aspect=w/h` 断言绿；四组合签名不变 |
| A4 | 清理调试遗留/空判据/死分支 | `--scene` 无 `DIAG`/`0x0 resize`；包大小 `106688×4` |
| A5 | `DAEDALUS_RESULT` 结果行 | `--scene` / `--test-all` 各恰好一行且字段与基线一致 |
| A6 | `baseline.json` + `check_docs_numbers.ps1` | 正常 exit 0；注入错误数字 → exit 1 |
| A7 | 文档止血 | 过期字符串 12 类 0 命中、相对链接 0 失效 |
| A8 | 本文接线（蓝图进文档地图、P 前缀、本节） | 本节 + §2 + §3.1/§3.2 + §5 |

**下一步 = P1「体系骨架」**（定义见蓝图 §8.2；两组可并行）：

> **P1 进度（2026-10-17）**：`P1c-1`（dst_offset 对齐，R-06）✅；`P1a` 的
> **信用机制删除**（S04）✅；`P1c-1b`（`GetSwapChainInfo`，C1b）✅；
> `P1c-C4`（`SetResourceState(Buffer)`，R-05）✅；`P1c-B2/B4`（删四类虚胖 +
> `api-budget`）✅；`P1c-C3`（`EnumerateAdapters`）✅；`P1c-C6`
> （`GetShaderBytecodeFormat` + 场景格式校验 + 注入开关）✅；
> `P1c-C1`（`DeviceStatus`/`FrameResult` + 设备丢失停止渲染线程）✅；
> **边界 v2**（test 层 + 计数基线 + 层方向检查）✅；
> **P1a-队列拆分**（模板 `FrameQueue<Payload,MaxReady>` + 载荷移回 renderer）✅；
> **P1d**（`RenderFence`/`WaitResult`、FrameContext 帧身份单一真源、`ContextState`
> 单状态机、等待/暂停失败传播）✅。**P1 完成**。
> **P2**：M6a（pass 列表 + depth prepass，KPI 2/32/3/3/5）✅；
> **M6b**（16 材质实例 / 3 distinct PSO / PSO KPI 四指标进结果行，
> 像素有意变更并同步基线）✅。**P2 完成**。
> **P3**：M7a（`RenderGraph` 纯 CPU 计划器：声明式屏障 + 无写 pass 剔除 +
> headless contract 检查）✅；M7b（链式死输出剔除 + `dead_output` 计数）✅。
> **P3 完成**。
> **P4**：P4a（nlohmann/json 接线 + glTF 最小子集加载器 +
> headless `--content-probe`）✅；P4b（`--scene` 接入 glTF 实例列表 +
> `--scene-asset-probe`；默认仍硬编码）✅。**P4 完成**。
> **P5**：P5a（输入帧快照状态机 + headless `--input-probe`）✅；
> P5b（Engine 拥有窗口/输入 + resize 单一意图通道 + 待迁移边清零）✅。
> **P5 完成**。
> **P6**：P6a（`--unit-probe` headless 聚合 + `scripts/run_ci.ps1`）✅；
> P6b（acceptance 22 相位标记 + CI 失败定位 + 未做项取舍入档）✅。
> **P6 完成，P0–P6 全部完成**；完成度核对见 `docs/p0-p6-completion-audit.md`，
> P6 收口记录见 `docs/p6-closure.md`。

1. **P1a Frame 层拆分**（`runtime/frame/` 与 `renderer/` 解耦）：
   `FrameQueue<Payload, MaxReady>` 模板 + 载荷移到 `renderer/frame_packet.hpp`；
   边界检查 v2（层方向 / test 层 / 相对路径 / 计数基线）。
   *（信用机制删除已完成；剩余部分跨线程契约，改动面最大。）*
2. **P1c RHI 最小加厚包**：`rhi/diagnostics.hpp`；`GetStatus()` + `EndFrame()->FrameResult`、
   `GetSwapChainInfo()`、`EnumerateAdapters()`、`SetResourceState(Buffer)`、
   `TextureCopyRequirements.dst_offset_alignment`、`GetShaderBytecodeFormat()`；
   删除 `FenceHandle`/`TextureView`/Compute 词汇/`timeline_fence`；`--contract` 打印 `api-budget`。
3. **P1d（依赖 P1a+P1c）**：`FrameContext` 单一真源、`RenderFence`、`ContextState` 状态机、
   readback/suspend 的显式失败传播、teardown 恰一次。
4. **P1e**：`frame/README.md` 与边界规则入档（第 21 轮已建 README，P1 更新其依赖说明）。

**P1 门禁（不满足不算完成）**：
- 四组合签名 `43699/877901/0/6` + 全部探针/脚本绿；
- P1 新增判据全部"注入即红、恢复即绿"并影响退出码；
- `--contract` 的 `api-budget` 行与 §4.2.3 账本一致；
- `check_docs_numbers.ps1` 与 `check_layering.ps1`（新增）均 exit 0。

**P0 复跑命令（本机已验证）**：

```bat
build-vs\bin\rhi_probe.exe --scene
build-vs\bin\rhi_probe.exe --scene --render-mode threaded
build-vs\bin\rhi_probe.exe --scene --backend vulkan
build-vs\bin\rhi_probe.exe --scene --render-mode threaded --backend vulkan
build-vs\bin\rhi_probe.exe --backend-probe
build-vs\bin\rhi_probe.exe --test-all
powershell -File scripts\check_docs_numbers.ps1 -Probe build-vs\bin\rhi_probe.exe -CheckScene
```

### 4.2b 历史记录（2026-09–10-07 的 T5/R2 判断，保留）

`T0`–`T5` 全部完成，`Threaded` 模式现在**真的跑在第二条线程上**：

```
T0 ✅ 线程原语 → T1 ✅ 归属断言 → T2 ✅ 模式
   → T3 ✅ FramePacket+队列 → T4 ✅ 内容创建回调 → T5 ✅ 真起线程
```

**所以现在没有"被挡住的编号"了。** 剩下的是 `M6` 的余下部分
（多 pass / PSO KPI / bindless / glTF）与它下游的 `M7`（线性 Render Graph）。

> **`T3` 那条"两种模式像素相同"的判据，到此才第一次有鉴别力。**
> 在此之前它验的是队列的**数据通路** —— T3 的就地消费同样能通过它。
> T5 额外的**线程身份检查**（`mine != caller`）才是"真的有第二条线程"
> 的证据，而那一条**被注入证伪过**：谎报 id → 两后端各 2 条 FAIL、exit 1。
>
> **那一条判据第一版是恒真的**（拿 `owner` 与 `mine` 比，而两者来自
> 同一个表达式）。**是注入验证抓出来的，不是读代码读出来的。**

> **T4 留下的那个待办已经兑现**：T4 的整套意义是线程归属，而那时它
> 像素验不出来（内容创建被安排在主线程照样渲染相同图像）。T5 之后
> 这条判据**真的有鉴别力**了 —— 上面那个注入就是证据。

> **T4 留下的待办已兑现**（T5 完成）：T4 的整套意义是线程归属，而那时它
> 像素验不出来（内容创建被安排在主线程照样渲染相同图像）。T5 之后这条
> 判据**真的有鉴别力** —— "谎报渲染线程 id"这个注入会让两后端各 2 条 FAIL。
> 见 `render-thread-design.md` §5.0g / §5.0h。

> **`R2` 也有一个已知的覆盖空缺**：排序用 `std::stable_sort`，
> 而"稳定"是语义的一部分（同键物体的提交顺序有意义）。实测把它换成
> `std::sort`，**像素与切换次数全都不变**、两后端照常 exit 0 ——
> 因为 `--scene` 里没有任何两个物体 `(sort_key, pipeline)` 同时相同。
> 要证伪它，需要一个"同键但顺序有语义"的用例（例如两条 sort_key
> 相同的半透明面）。在它出现之前，这条不变量**只靠代码审查维持**。
> `renderer.cpp` 里写着同样的说明。

> **已完成但不在编号体系里的两件事（2026-09）：**
>
> 1. **相机** —— `renderer/camera.hpp`。它是 `renderer-layer-proposal.md` §5
>    "未定"表里划掉的第一项，也是 `T4` 之外唯一"没有前置"的东西。
>    判据：接入前后 `--scene` 回读**逐字节相同**（实测通过）。
> 2. **数学合并成一份 + 删掉两份死代码** —— 同一套矩阵曾在仓库里
>    有**三份**（逐字符相同），而 `core/math/GeoMath.hpp`（931 行）
>    与 `core/memory/`（399 行）**都零调用点**。现在：数学在
>    `renderer/math.hpp` 一份；那两个目录已删。
>    判据：`--scene` 四组合与 `--cube-probe` 两后端**签名逐字节不变**。
>
> **R4 拆成了三段**（2026-09）。原因是它一次做完会有三类 bug 同时暴露：
>
> | | 做了什么 | 判据 | 状态 |
> |---|---|---|---|
> | `R4a` | 绑定分区归位：set 0 真的是每帧，世界矩阵走 push constant | 六个签名逐字节不变（实测） | ✅ `c2f60f8` |
> | `R4b` | `Material` 类型；`RenderObject` 用材质取代 pipeline/layout；删 `index_buffer_override` | 同上 | ✅ |
> | `R4c` | `--scene` 用**两种材质**，`sort_key` 真的起作用 | 签名**变了**（`hues` 7→6，故意的）+ 切换次数可观测 | ✅ |
>
> `R4b` 顺带回答了那个悬了很久的问题：**一个网格该不该同时拥有 VB 与 IB**
> —— 该。而且当初的前提就是错的（每个 mesh 本来就自带 IB，共享那份是第 17 份）。
>
> **`R4c` 落地时撞出两条，都属于「检查在骗人」那一类**（都记在提交说明里）：
>
> 1. **一次搬迁就是一次顺序改动。** 把"设管线"从 `EndPass` 搬进
>    `BindMaterial` 之后，set 0 的绑定就跑到它前面了。Vulkan 的校验层
>    一句话点出根因（`VkPipelineLayout 0x0` —— 布局还没绑），
>    **D3D12 完全不报错**：描述符表落到哪个 root parameter 由布局的映射
>    决定，没有布局时那次 `SetBindGroup` 被**静默吞掉**。
>    症状是 set 0 从来没绑上、`view_proj` 全是垃圾、几何被裁光。
> 2. **一条宽松的阈值放过了 18404 个黑像素。** `--scene` 原本断言
>    `all_zero < 一半`。注入实验里把 set 2 的重绑去掉，画面烂掉一大块
>    （几何 43699→25295、色相 6→5），**三条断言全部照常通过、退出码 0**。
>    改成 `all_zero == 0` 之后同一次注入立刻 FAILED。
>    正确性来自路径语义：回读缓冲是拷贝的**目标**，拷贝会写满整张图。

**T3 落地时改掉的两处**（都写进了 `render-thread-design.md` §5.0f）：

| 问题 | 设计里写的 | **实际采用** |
|---|---|---|
| 包里的 slot 相关句柄 | 每个物体一组句柄 | **每 slot 一份的数组** —— 否则生产方要先知道 frame slot，生产被逼回渲染线程 |
| 双缓冲怎么验 | "队列必须与原路径逐字节等价" | 像素**验不出换块**（实测一个字节都没变），另加一条 `alternations` 断言 |

### 4.3 岔路已关闭（**A 被选中并走完**）

原本这里是一条 A/B 岔路：转 R4 还是硬做 T4。**A（转去 R4）被选中，`R4a`–`R4c` 已走完。**
事后看这个选择是对的，而且它兑现的方式比预想的更直接：

- `T4` 确实解除了阻塞 —— **没有白搬一次**；
- 顺带解锁了 `R2`，而 `R2` 的判据（`pipeline_switches`）正是 `R4c` 造出来的。

对照表留在这里，因为它记录了"为什么当时不能先做 T4"：

| 选择 | 收益 | 代价 |
|---|---|---|
| **A. 转去 R4（= M6）** ✅ | 材质系统一次到位；`T4` 之后不用返工；顺带解锁 `R2` 排序 | `T5`（模式开关**真正**生效）被推后 |
| B. 硬做 T4 | `T5` 更快到达 | 搬迁三块**马上要被材质系统重写**的代码 —— 白搬一次 |

~~C. 先做相机~~ ✅ **已完成**。它没有前置、挡着视锥剔除与 glTF ——
而落地时发现原来的判断说反了：**不是"相机等材质"，而是"材质等相机"**
（`camera_position` 迟早要被高光读，而它只有从位置推矩阵时才有单一答案）。
见 `renderer-layer-proposal.md` §5 的注。

**两条对判断有用的实测事实**：

1. `T1`–`T3` 走完之后，**"两种模式像素相同"已经在验收脚本里自动跑**
   （`[t3]` 块，两后端）。即使先转 R4，渲染线程这条数据通路**不会腐烂**。
2. 相机接入时验证了一件事：**`--scene` 的签名对相机是敏感的**
   （注入：eye 从 −2.6 挪到 −2.2 → `43699/877901` 变成 `60800/860800`）。
   所以"像素不变"这类判据**有鉴别力**，不是恒真。

---

## 五、文档地图

| 文档 | 管什么 |
|---|---|
| **`roadmap.md`**（本文） | **当前阶段与下一步、各编号是什么关系** |
| **`engine-architecture-blueprint.md`** | **目标体系的唯一真源**：七层架构、全局不变量、子系统设计、**P0–P6 阶段定义**、UE 对照、待决策项。**不含"下一步"**（下一步只在本文件 §4.2） |
| `rendering-pipeline-design.md` | RHI 与渲染管线的设计决策 + M0–M7 定义 |
| `renderer-layer-proposal.md` | `renderer/` 层接口 + R1–R4 |
| `material-abstraction-layers.md` | **材质上层封装的判据**：UE/Unity 那四层各在为谁解决什么、何时该加。**不含进度** —— 排期只在本文件 |
| `architecture-defect-registry.md` | **"引擎还有哪些已知缺陷"的唯一真源**（2026-10 四维审计的产出 + 验证纪律 + "查过确认干净"的清单）。**不含排期** |
| `architecture-refactor-plan.md` | **技术债台账 + 历史轮次记录**（第 1–22 轮）。**不是排期**：它不声明"下一步" |
| `render-thread-design.md` | 专职渲染线程的设计 + T0–T5 |
| `ue-critique-and-our-roadmap.md` | UE 的批评 → 我们的 L1–L3 长期方向 |
| `ue-and-modern-api-correspondence.md` | UE 概念与现代图形 API 的对照 |
| `rhi-backend-neutrality-audit.md` | 后端中立性审计（3,338 行 / 54 条编号缺陷） |
| `known-issue-*.md` | 已解决的坑（含根因与定位过程） |
| `M2-getting-started.md` | ⚠️ **历史文档**（M2 开工指南，已完成）。保留 §2–§3 的 D3D12 陷阱与 §5 黑屏决策树 |
| `research/` | 外部资料笔记（非本仓库的设计） |
| `../README.md`（仓库根） | 构建、可执行文件、验证命令、文档索引 |
| `../engine/source/runtime/render/README.md` | 渲染层阅读指南：分层、依赖方向、文件速查 |
| `../engine/source/runtime/frame/README.md` | 帧同步层阅读指南（FramePacket/队列/依赖方向） |
| `../engine/shader/README.md` | 着色器目录与**寄存器空间约定** |
| `../engine/cmake/README.md` | 边界检查的规则与"检查在骗人"清单 |
| `../theforge-research/` | ⚠️ **位置可疑** —— 它是外部调研笔记，却住在 `docs/` 之外。见 §6.2 |

---

## 六、本文自己也会过期

**它只记录"哪一步是下一步"和"步与步之间的依赖"。**
每一步的**设计与验证方式**在各自那份文档里 —— 本文不复述，
因为复述就是再造一份真相，而这份文档存在的全部理由就是消灭那种东西。

### 6.1 这一节的规矩**上一轮没有生效**，原因值得记

第一版写的是「改"下一步"只改 §4.2 这一处」。**下一轮就发现还有六处**：

| 漏掉的位置 | 它写着 |
|---|---|
| 仓库根 `README.md` | 「**M6 渲染器成型** \| **下一步**」 |
| `engine/source/runtime/render/README.md` | 一整套过期的进度表 |
| `engine/source/runtime/render/README.md` | 「接口草案……**等 review 之后再写代码**」（R1/R3 早已实现） |
| `engine/source/runtime/render/README.md` | 两个后端文件标着「**M2/M3/M4 待填**」 |
| `engine/source/runtime/render/README.md` | 「`set Daedalus_RESIZE=1` 开启**已知会崩的**交换链重建路径」 |
| `docs/M2-getting-started.md` | 开头列着两处「❌ 崩溃」 |

**根因是那条规矩的管辖范围写窄了**：它默认"文档 = `docs/`"，
而**误导性最强的恰恰不是 `docs/`** —— `engine/source/runtime/render/README.md`
是打开渲染目录第一眼看到的东西，它的进度表当时说"渲染器成型叫 M7"、
"两个后端文件待填"、"resize 会崩"。

**所以纪律改成按"缺陷类型"管，而不是按"目录"管：**

1. **完成一步 → 改 §3 的表**，同时在那一线的文档里把该步标记 ✅。
2. **发现新依赖 → 加进 §4.1 的图**。
3. **"下一步"只在 §4.2 出现。** 任何文档里出现这个词，只能是指向本文的链接。
   **体系阶段（P0–P6）只在 `engine-architecture-blueprint.md` §8 定义**；
   本文 §4.2 只记录"当前处于哪个阶段、下一步是什么"，**不复述阶段内容**。
4. **按里程碑的状态表只有两处是权威**：本文 §3 与
   `rendering-pipeline-design.md` §4。其余文件里的状态表必须
   (a) 明确标成**摘要**并链接到那两处，(b) **不含"下一步"**，
   (c) **不引入自己的编号**。
   本轮按这条处理了两个地方：仓库根 `README.md`（降为摘要，并删掉那一行的
   "下一步"）与 `engine/source/runtime/render/README.md`（**改成按"层"列**，
   回答"打开这个目录哪些东西是活的" —— 视角不同，于是不构成竞争的真源）。
5. **具体数字（文件数、断言条数、开关个数）要么不写，要么标"写这行时的快照"。**
   本轮修掉的三处全是这一类：边界检查的 `7 file(s)`（现在是 16 与 11）、
   自检的 `10 项断言`（现在 12）、"四步落地"（现在六步）。
   **能自动生成的就别手写** —— `--help` 现在由一张表生成，就是为了这个。
6. **改动 `docs/` 之外的文件时，同一条纪律照旧适用。** 这条是 6.1 的全部要点。

### 6.2 位置可疑的一份

`theforge-research/the-forge-rhi-report.md` 是一份外部调研笔记
（The-Forge 的 RHI 源码核实报告），**却住在仓库根下的独立目录里**，
而同类内容都在 `docs/research/`。

它没有被动过，因为**移动它属于目录结构调整，不是文档整理** ——
那件事需要单独决定，而且历史上每次目录调整都附带了引用更新的成本
（`65c3073` 那一次改了 78 个文件 / +233 −158 行）。
