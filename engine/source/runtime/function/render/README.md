# 渲染层阅读指南

> 先读这个文件，再读代码。它回答的是「这一层负责什么、不负责什么、谁能依赖谁」。

## 分层与依赖方向

依赖只能**自上而下**，不允许反向，也不允许跨层：

```
app / test           rhi_probe · glfwTest · Win32Test
     |               唯一的 main 所在处
     v
scene/               一个真实的测试场景：有什么物体、每帧长什么样
     |               不知道 pass、不知道帧边界、不做断言
     v
renderer/            帧结构、pass 组织、材质、相机
     |               EngineRenderContext 拥有 Device/SwapChain/Renderer
     v
rhi/  (公共层)        types.hpp · descriptors.hpp · device.hpp · command_list.hpp · rhi.cpp
     |               只暴露 Handle / Desc / enum / DeviceCaps。多态止于 Device。
     v
rhi/d3d12/           D3D12Device · D3D12CommandList · D3D12SwapChain 等
rhi/vulkan/          这两个目录是唯一允许出现 ID3D12*/D3D12_*/Vk*/VK_*/IDXGI* 的地方
```

### 宿主与内容的接缝（2026-09 补上的一层）

框架层一直有 `Engine`（主循环、节流）与 `EngineRuntimeContext`（启动/关闭钩子），
但**渲染从未接上去**：`Engine::RenderTick()` 是空的，上下文只持有窗口。
当时的注释写明了原因 ——「渲染层的所有权归属需要更多信息」。

那些信息现在有了，于是接缝是：

| 谁 | 负责什么 |
|---|---|
| `Engine` | 帧循环、delta、按目标帧率节流、标题栏统计、启动/收尾顺序 |
| `EngineRuntimeContext` | 游戏内容：`StartSystems` / `Update` / `Render` / `ShutdownSystems` |
| `EngineRenderContext` | **渲染宿主**：Device、SwapChain、Renderer、深度缓冲、帧的开关顺序、resize |
| `SceneContext` | 一个具体场景：几何、管线、每物体常量、回读 |
| `probe/scene.cpp` | `--scene` 的驱动：建上下文、跑固定帧数、判定 |

依赖方向是**游戏 → 渲染**，不是反向：`EngineRuntimeContext` 不认识
`FrameContext`（那是渲染侧的类型），需要帧状态的游戏在自己的子类里
持有 `EngineRenderContext`。

**这条接缝解决的具体问题**：`probe/scene.cpp` 曾经有 933 行，因为它同时
是探针、是应用、是场景、还是 Device 与 SwapChain 的主人。现在它是
约 230 行的驱动，而"设备归谁"这个问题只有一个答案。

## 硬性规则（构建期强制，不是约定）

```bash
# 由 CMake 目标 DaedalusRHIBoundaryCheck 自动执行
powershell -File engine/cmake/check_rhi_boundary.ps1 -RenderDir <render 目录>
```

公共层（`rhi/*.hpp`、`rhi/*.cpp`、`renderer/**`）出现任何后端类型或后端头文件
→ **构建失败**。实现说明与踩过的坑见 `engine/cmake/README.md`。

这条规则的来源是设计文档的「第一刀」：**抽象边界现在定死，抽象机制最后再定。**
它不依赖判断力，只依赖机械检查 —— 所以它是整个设计里最不会腐烂的一条约束。

## 输出与日志的约定

这一层有 559 处诊断输出，其中 **527 处走 `stderr`、32 处走 `stdout`**。
这个比例不是巧合，而是被一次事故逼出来的，所以它值得写下来而不是靠模仿。

### 规则

| 规则 | 理由 |
|---|---|
| **默认走 `stderr`** | 它无缓冲，进程崩溃也不丢。`stdout` 是块缓冲的 |
| `stdout` 只用于**程序自己就是产品**的场合 | 探针的进度行、设备枚举表。这些在正常退出时会刷出去 |
| **结论与断言一律走 `stderr`** | 崩溃时"测试通过了但结论没打印出来"会被验收脚本误判成失败 —— 这个症状实际发生过 |

### 崩溃到底会丢什么（实测，不是推断）

D3D12 在退出时会撞上已知的拆除崩溃（`known-issue-dxgi-teardown`，退出码 2173）。
我一度以为 `stdout` 的内容会因此丢失，于是给 `stdout` 加了行缓冲 ——
然后用 `git stash` 做了改前改后的对照：

```
改前：stdout 26 行全部可见
改后：stdout 26 行全部可见      <- 没有任何差别
```

原因是算出来的：`--scene` 的 stdout 总共约 1.5 KB，**小于 4096 的默认缓冲区**，
所以它在缓冲区满或正常退出时都会刷出去，而崩溃发生在 flush 之后。
那条改动基于一个没有发生的问题，已删除。

> 通用规则：**一个"更安全"的改动，如果没有一条会因它而失败的对照，
> 就不知道它解决了任何事** —— 而它会让下一个读代码的人以为某个问题
> 已经被处理过了。

### 缓冲模式

`Daedalus::Log::ConfigureStdio()`（`core/log/`）在 `Engine::Initialize`
的第一件事里把 `stderr` 显式设成无缓冲，并在启动时把它打印出来：

```
[engine] started: target_fps=unlimited, live=stderr=unbuffered (configured)
```

【为什么连这个也要打印】"能不能看到日志"取决于一个**看不见的设置**。
把它写出来，于是"输出丢了"这类问题时，第一件可以排除的事就是它。

### 控制台

所有可执行文件都是 **CONSOLE 子系统**（PE 头 offset `0x5C` 为 3），
所以双击也会自带一个控制台窗口。

`Win32Test` 曾经是唯一的例外 —— CMake 里的 `WIN32` 标志让它走 GUI 子系统，
**没有控制台**，里面的 `printf` 没有地方可去。已改为 `main` + 控制台子系统。

将来真要发布游戏时再决定：那时应该走**日志重定向到文件**，
而不是靠"有没有控制台" —— 因为双击启动的程序，无论哪个子系统都看不到 `stdout`。

## 本层明确不做的事

| 不做 | 原因 |
| **RHIThread（前端/后端翻译分离）** | **仍然不做** —— 但**专职渲染线程现在要做**了，见下面那条与 `docs/render-thread-design.md` |
| 全局延迟删除队列 | 用 per-frame-slot 退役数组替代。判据来自 N-buffering 的 fence，不需要额外的全局结构（UE 那条路实测每帧 >5ms）。 |
| immediate / deferred 命令列表二分 | 那是 UE 为兼容旧代码背的包袱。只有一个 `CommandList`。 |
| 类型擦除的 render command lambda | 我们每帧一包、载荷是纯数据（`FramePacket`），没有"任意时刻 enqueue 任意工作"的需求 |
| Task Graph 依赖系统 | 只需要"等一帧处理完"，一个 atomic + condvar 就够 —— UE 用 `UE::Tasks::FTask` 是因为它有完整的任务图基建 |
| 并行录制（多 worker 线程） | 那是另一件事。触发条件见 `renderer-layer-proposal.md` §7.8 |
| 静态槽位 / 唯一槽位两套语义 | 只保留 `set + binding` 一套，由 `PipelineLayoutDesc` 做唯一真源。 |
| 宏反射（`SHADER_PARAMETER_STRUCT` 式） | 改用显式句柄绑定 `(set, binding, Handle)`。反射遍历是 UE 为跨平台 permutation 与热重载付的税。 |
| `Framebuffer` 对象 | 抽象层站在 D3D12 这一侧：直接描述目标集合。Vulkan 后端内部用 dynamic rendering 就不需要 framebuffer 对象。 |
| 现在写 Vulkan 后端 | 抽象边界由「零泄漏规则」保证，不靠第二个后端保证。Vulkan 在 M5 加入，作为**证伪点**。 |

### 渲染线程：从"不做"改成"要做"（2026-09）

这条**改过**，而改动的理由值得记下来 —— 原来的理由是"没需求"，
而那是**关于需求判断**的陈述，不是关于架构价值的。

| | |
|---|---|
| **原来** | 「RHIThread / 渲染线程 —— 单人学习项目无此需求」 |
| **现在** | 专职渲染线程**要做**；RHIThread（翻译分离）仍然不做 |
| **新理由** | 它是"理解现代引擎架构"这个目标的一部分，我们愿意付它的代价 |

**代价是一份明账**（不是"顺手就做了"）：

- 每个子系统都要说清线程归属（输入、资源、UI）
- 调试变难：断点跨线程、栈不再线性
- 帧延迟 +1：游戏线程投递、渲染线程消费
- 对象的生命周期不能在游戏线程随手处理
- **探针是渲染线程的第一批用户**，而它们现在是"同步跑 N 帧再回读"的形状

完整设计（UE 对照、`FramePacket`、线程归属断言、四步落地）见
**`docs/render-thread-design.md`**。

**注意这两件事的区别**（这一点最容易混）：

| | 需要它吗 |
|---|---|
| 有渲染线程 | ✅ 不需要命令列表层 —— UE 最初就是这样（官方文档：`r.rhicmdbypass=1` 让渲染器 *"behave like it originally did, directly calling the RHI commands on the Render Thread without a command list"*） |
| 有并行录制 | ✅ 需要，但用 API 自己的多命令缓冲即可，**不需要**结构体序列化 |
| 有 RHIThread | ✅ 那才需要 `FRHICommand` 那种类型擦除的命令 |


## 文件速查

### 探针 `probe/`

| 文件 | 用途 |
|---|---|
| `swapchain_probe.cpp` | M2 的可自动化验证：**隐藏窗口**上跑通「创建 → 转状态 → 清屏 → Present → resize → 销毁」，每步单独报告，失败时直接指出是哪一步 |

**探针为什么单独一层**：它需要使用后端类型（D3D12 的 `ID3D12Device` 等）来做
驱动能力验证，但又不是后端本身 —— 后端不能依赖测试代码。放在 `rhi/` 里会
破坏公共层的零泄漏规则，放在测试目录里又拿不到内部状态，所以单独一层。

它仍然受一条**更弱但仍有意义**的约束：不得直接调用原始后端 API
（`ID3D12Device::` 等），只能通过 RHI 接口。见 `engine/cmake/README.md`。

### 渲染器层 `renderer/`

M6 的产物，正在逐步填。**骨架、网格、宿主已就位**，材质与相机还是计划中的。

| 文件 | 内容 | 关键设计点 |
|---|---|---|
| `mesh.hpp/.cpp` | `Mesh` / `MeshDesc` / `MeshPool` / **`MakeStandardVertexLayout()`** | **顶点布局只有一处定义**；缓冲与布局是两件事 |
| `render_object.hpp` | `RenderObject` —— 一次绘制的完整描述 | **纯数据**；判据是"两个不同场景会不会给它不同的值" |
| `renderer.hpp/.cpp` | `Renderer` / `PassDesc` / `FrameStats` | **`Submit` 只记录，`EndPass` 才发命令** |
| `engine_render_context.hpp/.cpp` | **渲染宿主**：Device / SwapChain / Renderer / 深度缓冲 / resize | 帧与尺寸相关资源的**唯一**归属 |
| `scene_frame.hpp` | `Mat4` 与 `FrameConstants` | C++ 与 HLSL 的**布局契约**（`static_assert` 钉住 208 字节） |

### 场景层 `scene/`

| 文件 | 内容 |
|---|---|
| `scene_context.hpp/.cpp` | `SceneContext` —— 一个可配置的测试场景（N×N 个立方体）。只管"画什么"，不做断言、不管帧数 |

**为什么它单独一层而不在 `probe/`**：探针的判据是"验证 RHI 的某一个性质"，
场景是"引擎跑起来是什么样"。探针会被删掉，场景会被养大。

**它为什么不做断言**：一旦场景知道自己正在被验证，它就会为了通过而长得
不像一个真实场景。"跑 600 帧"与"计数必须 > 20000"是**验证**的事，
留在驱动它的程序里。


#### `Renderer` 收掉的是什么

`--scene` 的主循环原来约 40 行，其中与"这个场景是什么"有关的只有 6 行 ——
其余是帧边界、状态转换、附着点描述、pass 边界、回读，而它们会**在每个新场景里被重写一遍**。

`Renderer` 收掉的正是那 34 行。接口设计、四个已定决策、以及实现时撞到的
顺序约束都记在 `docs/renderer-layer-proposal.md`（§9 是决策记录）。

#### `Submit` / `EndPass` 分离为什么重要

它有两个理由，而第二个在提案阶段没被写下来：

1. **排序**必须在所有物体都知道之后才能做；
2. **它是唯一能被并行的阶段** —— 而它能被并行，正因为它是纯记录、不碰设备。
   如果 `Submit` 里直接发命令，多线程就退化成"多个线程往同一个命令列表写"。

所以这个形状**不用为多线程改动**。见 `docs/renderer-layer-proposal.md` §7。

#### 顶点布局：一处定义（这一块的实际内容）

顶点布局（"POSITION 在 location 0、COLOR 在 1、各是什么格式、偏移多少"）
原本散在三个探针里各写一遍。那是缺陷 15 的发生地：`cube_probe` 与 `scene`
都把两个属性的 `location` 写成 0 —— 在 D3D12 上零症状（它用
`SemanticName` + `SemanticIndex`，**根本不看 location**），
在 Vulkan 上 PSO 创建失败。修的时候要两处都改，而"两处"正是问题所在。

现在它是 `MakeStandardVertexLayout()` 里的**一份定义**，两个探针都从那里取。

**可证伪性已验证**：在这一处把 `location` 改回重复，
**两个探针、两个后端全部失败** —— 一处注入影响四个组合。

而且它们**失败在不同的阶段**，这一点验证了"两处检查都要留"：

| 探针 | 在哪一步被拦下 | 为什么 |
|---|---|---|
| `--cube-probe` | `CreateMesh` | 它走 `MeshPool`，建网格时就校验 |
| `--scene` | `CreateRenderPipeline` | 它**不用** `MeshPool`（见下），只把布局交给 PSO |

所以"只在 `CreateMesh` 里校验"是不够的 —— scene 那条路径绕过它。
两处检查不是重复，是覆盖两条不同的路径。

> **注（2026-09）**：`--scene` 现在**也走 `MeshPool`** 了 ——
> 它经 `Renderer::CreateMesh` 建网格。但上表那条结论仍然成立且更值得注意：
> 它之所以**现在**才走，是因为 `RenderObject` 多了一个
> `index_buffer_override` 字段（见下）。在那之前，"一个 IB 配 N 个 VB"
> 这个形状根本套不进 `Mesh`。

#### 为什么 `scene` 曾经没有用 `MeshPool`

因为它的形状**不一样**：`scene` 是"**一个索引缓冲配 16 个顶点缓冲**"
（每个物体把自己的颜色烘进顶点里），而 `Mesh` 假设 VB 与 IB 成对。

上一版把布局绑在 `Mesh` 上，结果装不下 scene。把布局单独提出来之后，
两种形状都能用同一份定义：

> **共享的应该是布局，不是缓冲。**

把 scene 硬套进 `Mesh` 需要它建 16 份重复的索引数据 —— 那是让抽象
反过来扭曲使用方。**抽象装不下第二种形状时，先问是不是抽象切错了地方。**

**这条判断在 2026-09 被顶到了缓冲那一层。** 布局提出来之后问题解决了一半，
而 VB 与 IB 仍然绑在 `Mesh` 里。第 1 步实现 `RenderObject` 时它再次浮现，
于是加了 `index_buffer_override` 作为显式的出口。

> 留给 M6 的问题：**"一个网格"到底该不该同时拥有 VB 与 IB。**
> 现在的答案是"暂时应该，但允许覆盖"—— 这不是一个漂亮的答案，
> 而它是一个**诚实的**答案：它没有为了让接口好看而逼使用方复制数据。

### 计划中的部分

材质系统（`Material` / `MaterialInstance`）、相机、多 pass、视锥剔除。
落地顺序见 `docs/renderer-layer-proposal.md` §6 —— 注意**排序被排到了
材质之后**，因为它的验证条件依赖材质存在。
接口草案在 `docs/renderer-layer-proposal.md` —— 那一份是提案，
等 review 之后再写代码。原因见该文档开头。

### 想先搞懂"为什么两个后端不一样"，看这一份

`docs/ue-and-modern-api-correspondence.md`。

本目录的注释解释的是"这一行为什么这么写"；那一份回答的是
"整体上谁对应谁"，而且第八节是**实测出来的跨后端分歧表**（12 条）——
每一条都有探针输出或注入实验作依据。

它与 `docs/research/` 的分工是刻意的：research 里是对 UE 的**外部核实**
（每条带 URL 与置信度），那一份写的是**本项目自己量出来的事实**。
两者证据等级不同，所以分开写，而且都明确列出"没核实的东西"。

### 要往上盖 `renderer/` 之前，先看这一份

`docs/ue-critique-and-our-roadmap.md`。

UE 的渲染框架**问题不在底层（RDG / RHI 都很好），而在 L3 场景渲染器层** ——
一个 2,220 行、197 个 `if` 的命令式 `Render`，而且"代码中不存在任何描述
本帧 pass 列表的数据结构"。那份文档把这条结论映射到我们的状态，给出
**L1 → L2 → L3** 的路线，并明确写出**不做什么**（跨帧缓存、合并、排序 ——
在拿到测量之前都不做）。

**它防的是"长出来"**：那个 2,220 行不是有人故意写坏的，是一次加一个 `if`
长出来的。我们还没有 L3，所以现在是唯一能不重蹈的时机。

### 公共层 `rhi/`

| 文件 | 内容 | 关键设计点 |
|---|---|---|
| `types.hpp` | `Handle<Tag>`、枚举、`DeviceCaps` | 句柄 = `{index, generation}`；能力查询走结构体不走 `#if`；**能力字段说"能用"不说"硬件有"** |
| `descriptors.hpp` | 全部 Desc 结构体 | `PipelineLayoutDesc` 是绑定的唯一真源；set 0/1/2/3 按更新频率分区 |
| `device.hpp` | `Device` 抽象 + 后端注册 | 资源创建只在这里；多态止于 `Device` |
| `command_list.hpp` | 录制接口 | **没有、也永远不会有 `Create*`** |
| `resource_pool.hpp` | 句柄池 | 公共层共享，两个后端一份实现；renderer 层也复用它 |
| `rhi.cpp` | `InitializeRHI()` | 后端注册用显式调用，不用静态初始化自注册（链接器会丢目标文件） |
| `backend.cpp` | 注册表实现 + 枚举转字符串 + 状态预设 | |

### 后端 `rhi/d3d12/`

| 文件 | 状态 |
|---|---|
| `d3d12_device.hpp/.cpp` | **已实现**：调试层、适配器选择、设备创建、能力探测、队列、帧 fence、命令分配器分槽、帧循环、退役队列 |
| `d3d12_command_list.hpp/.cpp` | **M2/M3/M4 待填**：屏障、绑定、绘制、渲染目标、事件标记。每个函数都标了 TODO 与要查的文档，并被实现成「明确报错」而不是静默空操作 |
| `d3d12_resources.cpp` | **M2/M3/M4 待填**：交换链、缓冲区/纹理创建、root signature、PSO（含缓存与统计）、描述符分配器 |

## 当前进度

| 里程碑 | 状态 |
|---|---|
| M0 工程基线 | ✅ 构建通过，边界检查生效 |
| M1 RHI 公共接口 + D3D12 设备创建 | ✅ `rhi_probe` 验收通过 |
| M2 命令提交 + 交换链 + N-buffering | ✅ 渲染路径验证通过（1000 帧 @120 FPS）；拆除路径有已知崩溃，见 `docs/known-issue-dxgi-teardown.md` |
| M3 着色器 + PSO + 三角形 | ✅ **已用像素回读验证**：三角形可见，三个顶点色落在预期角落 |
| M4 Buffer / 描述符 / 纹理 / 深度 | ✅ 顶点 + 索引 + 常量缓冲 + BindGroup（回读验证）<br>✅ 纹理创建与 DSV<br>✅ **深度测试已验证**（见下） |
| M5 多物体场景 + 帧循环缓冲 | ✅ **16 物体场景，每物体 VB + 每 frame slot 常量缓冲 + BindGroup** |
| M6 BarrierMerger + Vulkan 后端验证 | 待做（先做哪个见下） |
| M7 渲染器成型（材质、多 pass、bindless） | 待做 |

### 为什么先做了多物体场景，而不是 BarrierMerger

设计文档原计划 M5 是 `BarrierMerger`。但先量了一下数据：**当时一帧只有
4 次资源转换**（back buffer 两进两出），合并的收益接近零 ——
那会是典型的过早优化。

而「每物体一份常量缓冲 + 一个 BindGroup」这套绑定模型（决策 4）
此前只在 1 个物体上验证过。它是否在**负载下**成立，是更有价值的问题。
所以就做了 `--scene`：16 个物体、各自独立的 VAO/CB/BindGroup、600 帧。

结论：**绑定模型成立**，输出稳定，PSO 只编译 1 个。

### 帧循环缓冲（目标里的"同步与帧循环缓冲"）

场景一开始每帧调 `WaitIdle()` 压住常量缓冲的写读竞争 ——
代价是**把 CPU 和 GPU 完全串行化**，N-buffering 的意义被抵消干净。

现在按 frame slot 分槽：每个物体 `frames_in_flight` 份常量缓冲与
对应数量的 BindGroup，写第 N 帧用 slot `N % 2`。

正确性来自 `BeginFrame`：它已经等过本 slot 上一帧的 fence，
所以写这个 slot 时，两帧前那次使用早已在 GPU 上完成。

**代价**：常驻描述符区每物体多消耗 `(frames_in_flight - 1)` 格。
这是「任何每帧被写的资源都必须分槽」那条规则的直接成本。

### 验证命令（新增）

```bat
build\bin\rhi_probe.exe --scene          :: 16 物体场景（含回读验证）
build\bin\rhi_probe.exe --scene 8        :: 改成 8x8 = 64 物体
```

### 深度测试怎么验证的（这个实验本身值得记）

「深度能用」这件事**不能靠看画面**：一个没有深度缓冲、只靠绘制顺序的实现，
也能画出一个看起来完全正确的立方体。

有效判据要用**两个位置重叠、深度不同的立方体**：

```
帧 N-2：先画远（红）→ 再画近（绿）     <- 基准
帧 N-1：先画近（绿）→ 再画远（红）     <- 只有 Draw 顺序不同
判据：两帧回读逐像素相同
```

* 有深度测试 → 近的永远遮住远的 → 两张图一致
* 无深度测试 → 后画的赢 → 两张图不同

实测结果：

| 条件 | 差异 | 断言 |
|---|---|---|
| 深度测试**开** | 0 字节（0.000%） | ok |
| 深度测试**关**（注入验证）| 17610 字节（1.911%），max delta 191 | FAILED |

**第二行是这条断言有价值的原因。** 一个「看起来在验证 X」的实验，
如果在没有 X 的情况下也会通过，那它什么都没验证 ——
上一轮我就在这里踩过一次（拿单个立方体 + 反转索引顺序去做深度验证，
而单立方体场景根本没有深度冲突，那个实验在两种情况下都通过）。

### 验证命令

```bat
build\bin\rhi_probe.exe --triangle-probe       :: M3：含像素回读与逐通道颜色验证
build\bin\rhi_probe.exe --cube-probe           :: M4：顶点/索引/常量缓冲 + BindGroup
build\bin\rhi_probe.exe --swapchain-probe      :: M2：交换链创建/清屏/Present
build\bin\rhi_probe.exe --selftest             :: 帧生命周期误用检测
powershell -File engine\test\run_m2_acceptance.ps1 ^
    -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
```

`set Daedalus_VISIBLE=1` 让探针窗口显示出来（默认隐藏，便于自动化）。
`set Daedalus_RESIZE=1` 开启已知会崩的交换链重建路径。
`set Daedalus_NO_VALIDATION=1` 关掉调试层（用于区分"真 bug"与"验证层在报"，虽然目前两者结论一致）。

验收标准见 `docs/rendering-pipeline-design.md` 第 4 节。**每一步都必须能截到图或看到可观测量** ——
看不到东西就说明这一步切错了。
