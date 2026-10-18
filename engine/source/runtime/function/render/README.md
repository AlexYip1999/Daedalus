# 渲染层阅读指南

> 先读这个文件，再读代码。它回答的是「这一层负责什么、不负责什么、谁能依赖谁」。

## 分层与依赖方向

依赖只能**自上而下**，不允许反向，也不允许跨层：

```
app / test           rhi_probe · glfwTest · Win32Test · 以后的 rhi_triangle 等
     |               唯一的 main 所在处
     v
renderer             帧结构、pass 组织、材质、相机
     |               只依赖 rhi/ 公共头。永远不知道后端是谁。
     v
rhi/  (公共层)        types.hpp · descriptors.hpp · device.hpp · command_list.hpp · rhi.cpp
     |               只暴露 Handle / Desc / enum / DeviceCaps。多态止于 Device。
     v
rhi/d3d12/           D3D12Device · D3D12CommandList · 以后的 D3D12SwapChain 等
rhi/vulkan/          （M5 之后新增）
                     这两个目录是唯一允许出现 ID3D12*/D3D12_*/Vk*/VK_*/IDXGI* 的地方
```

## 硬性规则（构建期强制，不是约定）

```bash
# 由 CMake 目标 DaedalusRHIBoundaryCheck 自动执行
powershell -File engine/cmake/check_rhi_boundary.ps1 -RenderDir <render 目录>
```

公共层（`rhi/*.hpp`、`rhi/*.cpp`、`renderer/**`）出现任何后端类型或后端头文件
→ **构建失败**。实现说明与踩过的坑见 `engine/cmake/README.md`。

这条规则的来源是设计文档的「第一刀」：**抽象边界现在定死，抽象机制最后再定。**
它不依赖判断力，只依赖机械检查 —— 所以它是整个设计里最不会腐烂的一条约束。

## 本层明确不做的事

| 不做 | 原因 |
|---|---|
| RHIThread / 渲染线程 | 单人学习项目无此需求。UE 为它付出的代价是「资源创建必须回 render thread」+ 一整套降级开关。 |
| 全局延迟删除队列 | 用 per-frame-slot 退役数组替代。判据来自 N-buffering 的 fence，不需要额外的全局结构（UE 那条路实测每帧 >5ms）。 |
| immediate / deferred 命令列表二分 | 那是 UE 为兼容旧代码背的包袱。只有一个 `CommandList`。 |
| 静态槽位 / 唯一槽位两套语义 | 只保留 `set + binding` 一套，由 `PipelineLayoutDesc` 做唯一真源。 |
| 宏反射（`SHADER_PARAMETER_STRUCT` 式） | 改用显式句柄绑定 `(set, binding, Handle)`。反射遍历是 UE 为跨平台 permutation 与热重载付的税。 |
| `Framebuffer` 对象 | 抽象层站在 D3D12 这一侧：直接描述目标集合。Vulkan 后端内部用 dynamic rendering 就不需要 framebuffer 对象。 |
| 现在写 Vulkan 后端 | 抽象边界由「零泄漏规则」保证，不靠第二个后端保证。Vulkan 在 M5 加入，作为**证伪点**。 |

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

M6 开始填。**目前只有网格这一块**，其余（帧结构、pass 组织、材质、相机）
还是计划中的。

| 文件 | 内容 | 关键设计点 |
|---|---|---|
| `mesh.hpp/.cpp` | `Mesh` / `MeshDesc` / `MeshPool` / **`MakeStandardVertexLayout()`** | **顶点布局只有一处定义**；缓冲与布局是两件事 |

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

#### 为什么 `scene` 没有用 `MeshPool`

因为它的形状**不一样**：`scene` 是"**一个索引缓冲配 16 个顶点缓冲**"
（每个物体把自己的颜色烘进顶点里），而 `Mesh` 假设 VB 与 IB 成对。

上一版把布局绑在 `Mesh` 上，结果装不下 scene。把布局单独提出来之后，
两种形状都能用同一份定义：

> **共享的应该是布局，不是缓冲。**

把 scene 硬套进 `Mesh` 需要它建 16 份重复的索引数据 —— 那是让抽象
反过来扭曲使用方。**抽象装不下第二种形状时，先问是不是抽象切错了地方。**

### 计划中的部分

`RenderObject` 与 `Renderer`（帧结构、pass 组织）**还没有实现**。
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

验收标准见 `rendering-pipeline-design.md` 第 4 节。**每一步都必须能截到图或看到可观测量** ——
看不到东西就说明这一步切错了。
