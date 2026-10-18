# 渲染层阅读指南

> 先读这个文件，再读代码。它回答的是「这一层负责什么、不负责什么、谁能依赖谁」。

## 这一层在哪（2026-09 目录整理后的位置）

```
engine/source/runtime/
├── core/            基础设施：log · thread · timer
├── frame/           帧包与帧同步队列（第 21 轮从 render/renderer/ 提成独立层；不碰 RHI）
├── render/          ← 本指南讲的就是它
│   ├── rhi/             RHI 抽象层（公共头 + d3d12/ + vulkan/）
│   ├── renderer/        帧结构、pass 组织、材质
│   ├── resource/        CPU 侧资源加载（现在只有 shader_loader）
│   ├── scene/           一个具体场景
│   └── probe/           探针
├── window/          窗口系统
├── context/         引擎上下文
└── input/           空壳
```

> **`frame/` 不在 `render/` 下**（它比 `renderer/` 低一层，目标只依赖 `core/`），
> 所以从本目录引用是 `../frame/`。它的职责、依赖与阅读顺序见
> `engine/source/runtime/frame/README.md`。

**原来这些都在 `runtime/function/` 下。** 那个中间层被去掉了，理由写在
`engine/cmake/README.md` 顶部的表里 —— 简言之：`function` 不表意，
而且它让一个 3 万行的 `render/` 与一个 1 行的 `input/` 在树里显得同级。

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
rhi/d3d12/           D3D12Device · D3D12CommandList · D3D12SwapChain · create_shader_test
rhi/vulkan/          这两个目录是唯一允许出现 ID3D12*/D3D12_*/Vk*/VK_*/IDXGI* 的地方
```

**`resource/` 在哪一层**：它是 CPU 侧的加载（读文件、识别格式），
产出的是字节与格式标记，**不是句柄**。所以它比 `rhi/` 高一层 ——
它与 UE 的 `FRenderResource`（CPU 侧）对应，而不是 `FRHIResource`（GPU 侧）。
`shader_loader` 被 `probe/` 与 `scene/` 引用，方向正确。

**`rhi/d3d12/create_shader_test.cpp` 为什么在后端目录里**：它建 D3D12 设备、
序列化 root signature、创建 PSO，是一个**驱动能力测试** —— 满屏裸 D3D12 调用。
它原来在 `runtime/function/shader/`，而那个位置**不在任何边界检查的覆盖范围内**，
所以一个违反"探针不得直接调后端 API"的文件从来没被检查过。
现在它住在允许裸调用的目录里，归属与权限一致。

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

**五个可执行文件里四个是 CONSOLE 子系统**（PE 头 offset `0x5C` 为 3），
所以双击也会自带一个控制台窗口。实测：

```
glfwTest.exe  hwnd_probe.exe  rhi_clear.exe  rhi_probe.exe    subsystem=3 (CONSOLE)
Win32Test.exe                                                  subsystem=2 (GUI)
```

> **这一节此前把 `Win32Test` 说反了两次。** 它写过"所有可执行文件都是
> CONSOLE"，也写过"`Win32Test` 已改为 `main` + 控制台子系统"。
> 实测是 **GUI + `wWinMain`** —— 而且那是**故意恢复的**，不是漏改。

**为什么 `Win32Test` 必须留在 GUI 子系统**：Rider（以及任何从 `.sln` 打开
工程的 IDE）按目标的 `WIN32_EXECUTABLE` 属性挑运行配置。那个属性从 ON 翻成
OFF 会让它原有的配置失效，点运行时报 `No suitable project found for %s`。

**根因是把两件不相干的事绑在一起改了**：子系统是"它就是个窗口程序"的诚实
描述，而"看不见日志"该由程序自己解决 —— `win32.cpp` 用 `AllocConsole()` +
**条件性** `freopen_s`（只在标准句柄无效时才接，所以父进程的重定向不会被抢走）。

完整记录在 `engine/test/CMakeLists.txt` 的 `WIN32` 标志注释里。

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

> **这张表删掉过一行："现在写 Vulkan 后端"。**
> 它当年的理由是「抽象边界由『零泄漏规则』保证，不靠第二个后端保证」——
> 那条理由现在仍然对，但这一行作为"不做"已经过期：**Vulkan 后端在 M5 完成**，
> 并且成了整套抽象设计的证伪点（`--backend-probe` 34 步、四个探针在两后端上
> 逐字节相同）。理由留着，条目删掉。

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

完整设计（UE 对照、`FramePacket`、线程归属断言、`T0`–`T5` 六步落地）见
**`docs/render-thread-design.md`**。

**注意这两件事的区别**（这一点最容易混）：

| | 需要它吗 |
|---|---|
| 有渲染线程 | ✅ 不需要命令列表层 —— UE 最初就是这样（官方文档：`r.rhicmdbypass=1` 让渲染器 *"behave like it originally did, directly calling the RHI commands on the Render Thread without a command list"*） |
| 有并行录制 | ✅ 需要，但用 API 自己的多命令缓冲即可，**不需要**结构体序列化 |
| 有 RHIThread | ✅ 那才需要 `FRHICommand` 那种类型擦除的命令 |


## 文件速查

### 探针 `probe/`

**11 个探针 + 1 个公共头。** 这张表此前只列了 `swapchain_probe.cpp` 一个 ——
而其余十个已经写了很久，其中四个是 M4/M5 的**验收依据**。

| 文件 | 验什么 | 对应 |
|---|---|---|
| `contract_test.cpp` | RHI 抽象接口的性质（**不需要 GPU**） | `--contract` 71/0 + `api-budget` |
| `thread_probe.cpp` | `ThisThreadId()` 同线程稳定、跨线程唯一 | `--thread-probe` 4/4 |
| `affinity_probe.cpp` | **线程归属**：16 个录制操作从非所有者线程调用**全部被拒**，而所有者线程不被误伤 | `--affinity-probe`（两个后端） |
| `swapchain_probe.cpp` | **隐藏窗口**上跑通「创建 → 转状态 → 清屏 → Present → resize → 销毁」 | M2 |
| `triangle_probe.cpp` | 完整图形管线 + 像素回读与逐通道颜色验证 | M3 |
| `cube_probe.cpp` | 顶点 + 索引 + 常量缓冲 + BindGroup + 深度 | M4 |
| `texture_probe.cpp` | 纹理上传与采样：数据真的从 CPU 走到了着色器里吗 | M4 |
| `render_pass_probe.cpp` | load/store 语义**不是一句空话**、pass 边界约束真的被拦 | M5 |
| `format_probe.cpp` | 三个**非 4 字节**格式的每像素字节数往返 | M4/M5 |
| `backend_probe.cpp` | 同一段上层代码只换 `BackendApi` —— **整份设计的证伪点** | M5 |
| `scene.cpp` | `--scene` 的驱动：16 物体真实负载，**不做断言** | 人看的 |
| `probe_common.hpp` | 共享的窗口/回读/报告小工具 | — |

**探针为什么单独一层**：它需要使用后端类型（D3D12 的 `ID3D12Device` 等）来做
驱动能力验证，但又不是后端本身 —— 后端不能依赖测试代码。放在 `rhi/` 里会
破坏公共层的零泄漏规则，放在测试目录里又拿不到内部状态，所以单独一层。

它仍然受一条**更弱但仍有意义**的约束：不得直接调用原始后端 API
（`ID3D12Device::` 等），只能通过 RHI 接口。见 `engine/cmake/README.md`。

### 渲染器层 `renderer/`

**R1–R4 已全部完成。** 骨架、网格、宿主、帧结构、材质与排序都已就位；
**相机**在 2026-09 完成（`renderer/camera.hpp`，look-at + 透视参数）。
两个探针仍在自己手搓矩阵，见下。

> 这里此前写着「M6 的产物，正在逐步填」。两个问题：一是**编号** ——
> 本层的落地顺序是 `R1`–`R4`，与里程碑 `M0`–`M7` 是两条线（`M6` 的材质部分
> 就是 `R4`，但 `R2`/`R3` 在 M 编号里没有对应物）；二是**"逐步填"掩盖了
> 已验证的部分** —— `R1` 有跨后端像素一致的证据，`R3` 有注入验证。
> 全局排期见 `docs/roadmap.md`。

| 文件 | 内容 | 关键设计点 |
|---|---|---|
| `mesh.hpp/.cpp` | `Mesh` / `MeshDesc` / `MeshPool` / **`MakeStandardVertexLayout()`** | **顶点布局只有一处定义**；一个网格 = 一份完整几何（VB + IB） |
| `material.hpp/.cpp` | `Material` / `MaterialDesc` / `MaterialPool` | 把 **PSO + 布局 + set 2 的绑定**绑成一个身份。**池不创建也不销毁 GPU 对象**（"只收自己开的"）—— 与 `MeshPool` 相反，见文件头 |
| `render_object.hpp` | `RenderObject` —— 一次绘制的完整描述 | **纯数据**；判据是"两个不同场景会不会给它不同的值" |
| `renderer.hpp/.cpp` | `Renderer` / `PassDesc` / `FrameStats` | **`Submit` 只记录，`EndPass` 先排序再发命令**（`stable_sort`，键 = `sort_key` → 管线）。`BindMaterial` 把 layout→PSO→set 2 **一起切或一起不切**，并数 `pipeline_switches`。**顺序是硬性的**：set 0 必须排在 `SetPipelineLayout` 之后 |
| `render_mode.hpp` | `RenderMode { Immediate, Threaded }` + `ToString` | **执行策略**：这一帧的渲染代码在哪条线程上跑。`Threaded` 下渲染线程**自己建设备** —— 设备的 owner 在构造时就定了（T1），所以"谁来用"必须等于"谁来建" |
| `camera.hpp` | `Camera`：look-at + 透视参数 | **位置是真源**，矩阵按需算（缓存会有"忘了重算"的窗口）。方向约定是从现有投影矩阵**反推**的，写在文件头 |
| `math.hpp` | `Mat4` + 6 个 Make* 函数 | 渲染层**唯一**的一份矩阵数学。约定：行主序、行向量、左手系、z∈[0,1]。见下面那条"三份合并成一份" |
| `scene_frame.hpp` | `FrameConstants`(80B) + `DrawConstants`(80B) + `MaterialConstants`(32B) + 三个 static_assert | **C++ 与 HLSL 的结构体契约**。set 0 每帧 + push constant 每 draw + set 2 每材质 |
| `engine_render_context.hpp/.cpp` | **渲染宿主**：Device / SwapChain / Renderer / 深度缓冲 / resize / **渲染线程** | 帧与尺寸相关资源的**唯一**归属。`RenderFrame()` 只是**分派器**；`BuildPacket` 生产、`RenderOnce(packet)` 消费。`SetupCallbacks`（T4）与 `WaitForRenderedFrames`（T5）也在这里 |

> **`frame_packet.hpp/.cpp` 已不在本层**：第 21 轮把它从 `render/renderer/`
> 提成 `engine/source/runtime/frame/`（帧包 + 队列原语，不碰 RHI）。
> 见 `../frame/README.md`。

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

> **✅ 已答（2026-09，R4b）：该。而且当初的前提就是错的。**
>
> 实测发现 `--scene` 的 `mesh_desc.indices = kCubeIndices` 让每个 mesh
> **本来就自带一份 IB**，而 `index_buffer_override` 指向的那份共享 IB
> 是**第 17 份** —— 那个口子避免的重复根本不存在。
>
> 两处都已删除。代价是 16 × 36 × 4 = 2304 字节的重复索引数据，
> 换来的是"一个网格 = 一份完整几何"这条定义不再有例外。

> 现在的答案是"暂时应该，但允许覆盖"—— 这不是一个漂亮的答案，
> 而它是一个**诚实的**答案：它没有为了让接口好看而逼使用方复制数据。

### 计划中的部分

材质**实例/参数集**（R4 已给出 `Material` 身份与逐绘制切换；实例化参数集仍未做）、多 pass、视锥剔除。
~~相机~~ ✅ **2026-09 完成**：`renderer/camera.hpp`。
~~材质（`Material` 身份 + 两种材质 + 逐绘制切换）~~ ✅ **2026-09 完成**：`R4a`–`R4c`。

**落地顺序见 `docs/roadmap.md`，不在本文件里重复** —— 这里曾经写着
"接口草案在 `docs/renderer-layer-proposal.md`，等 review 之后再写代码"，
而 review 早就过了：`R1`–`R4` 都已实现并有验证记录。那一行是
**本仓库最误导人的一句话**，因为它会让人以为这一层还是纸面设计。

各条的依赖关系：

| 待做 | 被谁挡着 |
|---|---|
| ~~相机~~ | ✅ **已完成**。判据：接入前后 `--scene` 回读逐字节相同 |
| ~~材质（R4）~~ | ✅ **已完成**（R4a–R4c；`R2` 排序与 `T4` 搬迁已解锁）。它原先挡着 glTF 的形状 |
| 多 pass | 建议与材质一起 —— `PassDesc` 的 `load_color` 默认值在多 pass 下会变成陷阱 |
| 视锥剔除 | ~~相机~~ → **相机已经有了**，剔除本身仍未做 |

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

> **P2 进展（2026-10-17）**：**M6a 完成** —— `FramePacket::passes[]` 是定长
> pass 列表（kind / first_object / object_count / load 语义），
> `EngineRenderContext::RenderOnce` 按数据循环，`Renderer::EndPass` 拥有
> `EndRenderPass`；depth prepass 作为**第二个 pass** 落地：
> 场景多一条 depth-only PSO（颜色写掩码 0 + 深度写开），主通道深度改
> ReadOnly + `DepthRead`。KPI 从 1/16/2/1（passes/draws/distinct/barriers）
> 变成 **2/32/3/5**，而像素签名不变。
>
> **M6a-b 抓到的一个真缺陷（两个后端行为不对称）**：Vulkan 的
> `SetRenderTargets` 以前有两处写死 —— ① `color_count == 0` 直接拒绝，
> ② 深度附着的 `imageLayout` 写死 `DEPTH_ATTACHMENT_OPTIMAL`。prepass
> （无颜色）因此完全不执行，主通道（深度只读）又被按可写附件绑定 →
> **Vulkan 只剩清屏色（geometry=0），而 D3D12 看起来完全正常**。
> 修法是：允许 depth-only pass；深度附着布局取自 `ResolveImage` 的
> **实际追踪 layout**，并对深度转换状态做校验。教训与 RHI 边界那几条同型：
> 后端里"写死一个状态"在另一个后端上不会暴露，只会在缺校验的那个
> 后端上表现为静默少画。
>
> **P2c / M6b（16 材质实例 / 2–3 PSO）**：场景现在创建 16 个材质实例
> —— 0–7 走管线 A（set 2 为空），8–15 走管线 B（每实例一份自己的 tint
> 常量缓冲，亮度系数 0.85–1.20，色相比例不变）。于是：
> `instances=16 / distinct_pipelines=3（含 prepass）/ pso_created=3 /
> pso_cache_hits=0 / pso_used_never=0`。
> 排序判据改成按**管线**序列而不是材质序列 —— 16 个实例共享 2 条管线时，
> 材质转移 15 次而管线转移只有 1 次；用材质序列会把"实例多"误判成
> "排序没生效"（这是本次改动抓到的第二个判据形状错误）。
> 像素基线**有意变更**：geometry 43699→43688（tint 亮度微调），
> clear/hues/all_zero 不变；`baseline.json` 与 `check_docs_numbers` 已同步。
>
> **P3 / M7a（线性 RDG-lite）**：`renderer/render_graph.{hpp,cpp}` 是**纯 CPU**
> 的 pass 计划器 —— 输入"每个 pass 声明了哪些资源、期望什么状态"与
> "这些纹理当前状态"快照，输出"要发哪些屏障、哪个 pass 是死的"。
> `Renderer::BeginPass` 只负责把计划变成命令。三个关键性质：
> ① 自动屏障的 `before` 必须来自 `GetTextureInfo`（实际状态），
> 于是 `TransitionStats::mismatched_before` 成了判据；
> ② 无写声明的 pass 直接剔除，`culled_passes` 进结果行；
> ③ 判定逻辑可 headless 测 —— `--contract` 里有 4 条不依赖 GPU 的检查
> （剔除/自动屏障/已就位不发/注入可观）。
> 注入验证：只读 pass → `culled=1` + exit 1；错误 before →
> D3D12 `transition REJECTED` + exit 1。明确不做：重排/别名/瞬态/并行。
>
> **P3 / M7b（链式死输出剔除）**：M7a 只抓"完全没有写声明"的 pass；
> M7b 抓"写了但之后没人读、也不是外部输出"的 pass。
> `RenderGraph::ComputeLiveness` 是纯 CPU 的倒序活跃性分析（线性 + 无别名
> ⇒ 一遍扫描），`RenderOnce` 在执行前对整帧求 live 并跳过死 pass。
> 判据进结果行：`dead_output=0`；注入"写深度但之后无人读"→
> `dead_output=1` + exit 1，像素不变。`--contract` 另有 2 条 headless
> liveness 检查（链式保活 / 外部输出保活），总数 **71**。
>
> **P4a（glTF 最小子集加载器）**：3rdparty 里的 nlohmann/json 此前**未接线**
> （蓝图的 D19 记着这一点）；现在 `runtime/CMakeLists.txt` 只加它的头文件
> 路径。`resource/gltf_loader.{hpp,cpp}` 是纯 CPU 加载器：POSITION/NORMAL/
> COLOR_0、u16/u32 索引、bufferView/accessor、base64 data URI 与外部 buffer、
> 节点 TRS + 单 scene。**不支持的东西显式报错**（matrix / children / skins /
> 多 scene），因为静默忽略一层节点会让"模型少一半"看起来像渲染 bug。
> 判据是新的 headless `--content-probe`（19 条 Step）：正向解析、坏 JSON 与
> 缺失文件的反向拒绝、同文件重复加载的一致性；注入 `kInjectDropIndices`
> 让"索引数"断言必红。
>
> **P4b（`--scene` 接入 glTF 实例列表，默认仍硬编码）**：
> `SceneDesc.gltf_path` 非空时 `CreateObjectsFromGltf` 用节点 TRS +
> primitive 生成物体；`SceneObject` 增加 `index_count`（每个 primitive
> 可不同）、`persistent_id`（节点×32+primitive，跨帧稳定）、
> `use_static_transform`（glTF 走 `MakeTRS`，旧路径一个浮点都不多）。
> **抓到一个真实缺陷**：资产分支最初 `return` 提前退出，跳过了尾部
> "每帧常量 CB + set 0 bind group"初始化 —— 统计全正常但整屏清屏色。
> 修复方式不是补一句 `CreateBindGroup`，而是让**两条内容路径汇合**到
> 同一段尾部初始化。判据：`--scene-asset-probe`（两后端
> `objects=2 geometry=128272` 一致）；`--scene-gltf <path>` 手动入口；
> 注入 `kInjectSkipAssetNode` → 数量断言红。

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

**14 个文件。** 这张表此前只列了 3 个，并把其中两个标成"**M2/M3/M4 待填**" ——
而它们早就实现了（`d3d12_command_list.cpp` 已经 8 万字节）。
它当时也确实是对的：那时后端是两个巨型 `.cpp`。之后按职责拆开了。

| 文件 | 内容 |
|---|---|
| `d3d12_device.hpp/.cpp` | 调试层、适配器选择、设备创建、能力探测、队列、帧 fence、命令分配器分槽、帧循环、退役队列 |
| `d3d12_command_list.hpp/.cpp` | 录制接口：屏障、绑定、绘制、渲染目标、事件标记、拷贝。**误用检测（`RequireRecording`）也在这里** |
| `d3d12_buffer.cpp` | 缓冲区创建与上传 |
| `d3d12_texture.cpp` | 纹理创建与上传 |
| `d3d12_pipeline.cpp` | root signature、PSO（含缓存与统计）、BindGroup |
| `d3d12_swapchain.cpp` | 交换链创建、Present、**resize**、后备缓冲引用的释放 |
| `d3d12_resources.cpp` | 采样器、fence、`Destroy(Handle)` 各重载、`GetCommandList`、`SetObjectName` |
| `d3d12_descriptor_allocator.hpp/.cpp` | 描述符分配（CBV/SRV/UAV 与 Sampler 分堆，按 frame slot 分槽） |
| `d3d12_translate.hpp/.cpp` | 枚举与格式的翻译表 |
| `create_shader_test.cpp` | `--shader-probe` 的驱动能力测试（满屏裸 D3D12，本目录是允许它的地方） |

## 这一层的状态

> **这里不按里程碑列。** 里程碑状态与验收依据只有两处：
> `docs/rendering-pipeline-design.md` §4 与 `docs/roadmap.md` §3；
> "下一步"只有一处：`docs/roadmap.md` §4.2。
>
> 本节回答的是**另一个问题** —— **打开这个目录，哪些东西是活的。**

| 部分 | 状态 |
|---|---|
| `rhi/` 公共层 | ✅ 完整（边界检查 **33 个公共层文件 + 15 个探针文件 + 6 个验收代码文件**，后端类型零泄漏；层方向检查覆盖 92 个文件；含 `frame/`、`scene/`、`resource/` 与 `diagnostics.hpp`） |
| `rhi/d3d12/` | ✅ 完整（14 个文件） |
| `rhi/vulkan/` | ✅ 完整 —— **整套抽象设计的证伪点** |
| `renderer/` 骨架 | ✅ `R1`：`Renderer` / `RenderObject` / `MeshPool` / `EngineRenderContext` |
| `renderer/` 误用报告 | ✅ `R3`：未结束的 pass 会在 `EndFrame` 与 `Shutdown` 各报一次 |
| **线程归属契约** | ✅ `T1`：`core/thread/thread_affinity.hpp`。**设备由谁创建就归谁**，两个后端的 16 个录制操作全部受保护 |
| **帧的执行策略** | ✅ `T2`+`T3`+`T5`：两种模式都走 `FramePacket`。`Immediate` 就地消费、`Threaded` **真的跑在第二条线程上** —— 渲染线程自己建设备（`mine == owner`）、经双缓冲队列消费。**四组合（两后端 × 两模式）像素逐字节相同**，验收脚本自动跑这一条**并另外检查线程身份** |
| **内容创建时序** | ✅ `T4`：`EngineRenderContext::SetupCallbacks` 在设备与交换链就绪之后、帧循环之前**调一次**，`SceneContext` 的四个 `Create*` 整个搬进去。于是"内容创建"与"谁拥有设备"是同一条线程 —— T1 的契约在启动路径上也成立 |
| **跨线程等待** | ✅ `WaitForRenderedFrames(N)`：`Threaded` 下 `RenderFrame()` 返回时这一帧**并没有画完**，任何"帧之后"的动作（回读/截图/销毁）都要显式等它。`Immediate` 下是空操作 |
| `renderer/` **材质** | ✅ `R4a`+`R4b`+`R4c`+`R2`：`--scene` **真的用两种材质**（两 PSO + 一条共享布局 + 各自的 set 2），`EndPass` 按 `sort_key` **稳定排序**后逐绘制切换。`pipeline_switches`：排序前 13、排序后 **2**，像素逐字节不变 |
| **相机** | ✅ `renderer/camera.hpp`：look-at + 透视参数，**位置是真源**、三个矩阵按需算。场景已接入 |
| 多 pass | ❌ 当前形状假设"一帧一个 pass" |
| `scene/` | ✅ `SceneContext` 能跑 16 物体、每物体独立 VB/CB/BindGroup |
| `probe/` | ✅ **12 个探针 + 1 个公共头**（含 D24 的 `suspend_shutdown_probe.cpp`） |
| **计算管线** | ❌ `CommandList` 的 **22 个虚函数（含析构）**里**没有 `Dispatch`** —— 词汇（`ShaderStage::Compute`、`StorageBuffer`）有，命令没有 |

> **这张表此前是一张按里程碑列的进度表，用的是 `M4.5` 之前的老编号** ——
> 于是 M5/M6 与设计文档指的不是同一件事，而且"渲染器成型"在这里叫 M7、
> 在设计文档里叫 M6。它还写着两处"待填"（其中两个后端文件早已实现）、
> 一处"已知崩溃"（已修）和一句"等 review 之后再写代码"（R1/R3 早已实现）。
>
> **教训不是"那张表填错了"，是"同一件事有两张表"。**
> 现在里程碑表只有一处，这里只留**按层**看的状态 —— 两者信息不同，
> 不构成竞争的真源。

### 为什么先做了多物体场景，而不是 BarrierMerger（历史记录）

> **注意：这一节里的 M 编号是老计划。** 它写的时候 M5 是"多物体场景"、
> M6 是 `BarrierMerger`；后来重排成 M4.5 的接口修正 + M5 的同步与第二后端。
> 保留原文是因为其中的**判断过程**仍然成立，不是因为编号还对。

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

**完整列表以 `--help` 为准**（它由 `kFlagDocs` 一张表生成，不可能漏；
`--help-probe` 会自检那张表与解析器一致）。这里是常用的几条：

```bat
build\bin\rhi_probe.exe --help                 :: 全部开关（2026-10-17 快照 26 个长选项 / 27 拼写，以 --help-probe 为准）
build\bin\rhi_probe.exe --contract             :: 抽象契约，不需要 GPU
build\bin\rhi_probe.exe --thread-probe         :: core/thread，不需要 GPU
build\bin\rhi_probe.exe --help-probe           :: 开关表自检，不需要 GPU

build\bin\rhi_probe.exe --triangle-probe       :: M3：像素回读与逐通道颜色验证
build\bin\rhi_probe.exe --cube-probe           :: M4：顶点/索引/常量缓冲 + BindGroup + 深度
build\bin\rhi_probe.exe --texture-probe        :: M4：纹理上传与采样
build\bin\rhi_probe.exe --scene                :: 16 物体场景（人看的）
build\bin\rhi_probe.exe --swapchain-probe      :: M2：交换链创建/清屏/Present/resize
build\bin\rhi_probe.exe --backend-probe        :: M5：两个后端对照
build\bin\rhi_probe.exe --selftest             :: 误用检测（含 Renderer 的 pass 未关闭）

powershell -File engine\test\run_selftest.ps1 -Probe build\bin\rhi_probe.exe
powershell -File engine\test\run_m2_acceptance.ps1 ^
    -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
```

**加 `--backend vulkan` 就在另一个后端上跑同一个探针**（默认 D3D12）。
`--texture-probe` / `--scene` / `--triangle-probe` / `--cube-probe` 等
八个探针都接受它。

### 探针的环境变量（**逐个核对过**）

| 变量 | 作用 |
|---|---|
| `Daedalus_VISIBLE=1` | 让探针窗口显示出来（默认隐藏，便于自动化） |
| `Daedalus_NO_VALIDATION=1` | 关掉调试层 / 校验层 |
| `Daedalus_NO_RESIZE=1` | **关掉** `--swapchain-probe` 的 resize 那一段（它**默认是开的**；只作用于该探针） |
| `Daedalus_RESIZE=1` | **已失效**。名字保留为"文档化的历史名"，代码里显式读一次并丢弃 —— 见 `swapchain_probe.cpp` |

> 这一节此前写着「`set Daedalus_RESIZE=1` 开启**已知会崩的**交换链重建路径」——
> 两处都过期了：崩溃已修，而 resize **现在默认就跑**，不再是开关后面的东西。
> 那是 `8859fad` 改的：让默认路径覆盖它，因为"躲在开关后面的路径"
> 等于没有覆盖。

验收标准见 `docs/rendering-pipeline-design.md` 第 4 节。**每一步都必须能截到图或看到可观测量** ——
看不到东西就说明这一步切错了。
