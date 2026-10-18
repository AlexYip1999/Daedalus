# Daedalus Game Engine

一个以「理解游戏引擎架构」为目标的 C++17 小型引擎。当前重点：**渲染管线与 RHI 抽象层**。

## 构建

### 前置条件

| 依赖 | 本机实测 |
|---|---|
| Visual Studio 2022（含 C++ 桌面开发负载） | 17.14 + MSVC 19.44 ✅ |
| CMake ≥ 3.10 | 3.27.3 ✅ |
| Windows SDK（含 D3D12） | 10.0.26100.0 ✅ |
| Vulkan SDK | `G:\ToolChain\vulkan` ✅（**可选** —— 只有跑 `--backend vulkan` 或构建 Vulkan 着色器时才需要） |

git 子模块（glfw / imgui / json）会由构建脚本自动拉取。

### 一键构建（Windows）

```bat
scripts\build_win.bat
```

Linux：`scripts/build_linux.sh`（D3D12 后端仅 Windows；Linux 上目前只能构建到窗口系统与 RHI 公共层）。

两个脚本都会**先回到仓库根目录**再干活（它们住在 `scripts/`，而所有路径都是相对根的），
所以在任何目录下调用都可以。

### 手动构建

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug
```

平台由 `CMAKE_SYSTEM_NAME` 自动判定，不需要传 `-DPLATFORM_WINDOWS=ON`。

### `VCTargetsPath` 污染：**已于 2026-09 根除**

> **如果你在这台机器上重新遇到 `MSB4102: Illegal characters in path`，
> 先跑这一条确认变量真的没了：**
>
> ```powershell
> [Environment]::GetEnvironmentVariable('VCTargetsPath','User')
> ```
>
> 返回空 = 已根除；返回带 `" /M` 的值 = 它又回来了，见下面的历史。

**曾经的症状。** 本机用户级环境变量 `VCTargetsPath` 的值末尾多了一个引号和 ` /M`：

```
C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Microsoft\VC\v170" /M
```

这会让**任何**直接调用 MSBuild 的工具构建失败：

```
error MSB4102: The value "...\v170" /M \Microsoft.Cpp.Default.props"
               of the "Project" attribute in element <Import> is invalid.
```

**为什么它特别难缠 —— 值得记下来。** 它不是"构建失败"，而是
**"只有真正去构建的时候才失败"**：CMake 配置可能成功（CMake 自己的
探测走的是另一条路），`.sln`/`.vcxproj` 也照常生成，于是仓库看起来
一切正常。直到某个工具拿着这些工程文件去调 MSBuild ——
Rider 的构建、Visual Studio 的构建、手敲 `MSBuild.exe` —— 才会炸。

所以它的表现是**"Rider 报了一堆 MSB4102"**，而根因在一个与 Rider
毫无关系的环境变量上。本项目为此走的弯路：先怀疑 CMake 生成物，
再怀疑 `WIN32_EXECUTABLE`，最后才去看环境变量。**报错出现的层
不等于原因所在的层。**

**根除方式**（2026-09 已执行）：

```powershell
[Environment]::SetEnvironmentVariable('VCTargetsPath', $null, 'User')
```

它是 VS2019 时代的遗留物，VS2022 不需要手工设置这个变量。
机器级（Machine）从来是空的，用户级（User）才是来源。

**注意：已运行的进程不会感知这次修改。** 环境变量在进程启动时被复制，
所以当时已经开着的 Rider / 终端**仍然带着旧值**，必须重启它们。
验证方式：在**新开的**终端里跑上面那条查询命令。

**`build_win.bat` 仍然清它**（进程内），所以即使变量再次出现，
命令行构建也不会受影响 —— 但依赖 MSBuild 的 IDE 会。

### 网络

GitHub 直连不通时，git 已配置了本地代理 `http://127.0.0.1:7890`。若代理未启动，
`git submodule update` 会失败。

## 可执行文件（构建后位于 `build\bin\`）

| 程序 | 用途 |
|---|---|
| `rhi_probe.exe` | **验收总入口**。开关见 `--help`（2026-10-17 快照：**29 个长选项 / 30 个拼写**，以 `--help-probe` 输出为准）：抽象契约、线程原语、渲染探针、误用自检。前三个不需要 GPU |
| `rhi_clear.exe` | **M2 的交付物**：真实交换链上跑 1000 帧、清屏色随时间变化、干净退出 |
| `glfwTest.exe` | 窗口系统 + 引擎主循环 |
| `hwnd_probe.exe` | 窗口句柄验证（交换链接不上时第一个该排除的事） |
| `Win32Test.exe` | 原生 Win32 窗口。**唯一一个 GUI 子系统**的程序，故意的 —— 见 `engine/test/CMakeLists.txt` |

## 文档

> **先看 [`docs/roadmap.md`](docs/roadmap.md)** —— 它只回答一个问题：
> **下一步做什么**。下面每份文档都有自己的一套步号（`M0–M7` / `R1–R4` /
> `T0–T5` / `L1–L3`），`roadmap.md` 是唯一说清它们之间关系的地方。

| 文档 | 内容 |
|---|---|
| [`docs/roadmap.md`](docs/roadmap.md) | ⭐ **排期与依赖的单一真源**。四条工作线的前缀约定、当前位置、依赖图、唯一的"下一步" |
| [`docs/rendering-pipeline-design.md`](docs/rendering-pipeline-design.md) | **渲染管线架构设计与里程碑定义**。8 条关键设计决策、帧生命周期原则、接口草图、`M0–M7` 验收标准 |
| [`docs/render-thread-design.md`](docs/render-thread-design.md) | **渲染线程设计**：UE 源码对照（含出处行号）+ 我们的形态（`FramePacket`、线程归属断言、fence）+ `T0–T5` 落地。**它写明了我们与 UE 哪里不一样、为什么** |
| [`docs/renderer-layer-proposal.md`](docs/renderer-layer-proposal.md) | `renderer/` 层接口与决策记录（§7 是预留的多线程设计，§9 是已定决策）。`R1`–`R4` 已实现 |
| [`docs/architecture-defect-registry.md`](docs/architecture-defect-registry.md) | **"引擎还有哪些已知缺陷"的唯一真源**：D01–D24 与验证纪律；含"查过确认干净"清单。**不含排期** |
| [`docs/architecture-refactor-plan.md`](docs/architecture-refactor-plan.md) | **技术债台账 + 历史轮次记录**（第 10–22 轮实测与教训）。**不是排期**；"下一步"只在 `roadmap.md` §4.2 |
| [`docs/engine-architecture-blueprint.md`](docs/engine-architecture-blueprint.md) | **目标体系蓝图**（2026-10-17）：七层体系、全局不变量 G1–G12、P0–P6 演进阶段、UE 对齐与"比 UE 更好"的判据。不写"当前做到哪一步" |
| [`docs/material-abstraction-layers.md`](docs/material-abstraction-layers.md) | **材质上层封装的判据**：UE/Unity 那四层各在解决什么、何时该加。不含进度 |
| [`docs/ue-critique-and-our-roadmap.md`](docs/ue-critique-and-our-roadmap.md) | UE 渲染框架的批评清单 → 我们的长期路线（`L1–L3`） |
| [`docs/ue-and-modern-api-correspondence.md`](docs/ue-and-modern-api-correspondence.md) | UE 概念与现代图形 API 的对照。第八节是**实测出来的跨后端分歧表**（12 条） |
| [`docs/ue-rhi-critique-and-mini-engine-design.md`](docs/ue-rhi-critique-and-mini-engine-design.md) | UE RHI 的具体缺陷（含 Epic 官方文档一手引用）+ WebGPU / Diligent / Godot / Flax / The-Forge / bgfx 的设计经验 + 15 条可落地建议 |
| [`docs/rhi-backend-neutrality-audit.md`](docs/rhi-backend-neutrality-audit.md) | 后端中立性审计（2026-10-17 实测 3,338 行）。**54 条编号缺陷、26 批**，每条带注入验证；仍未关闭项（缺陷 5、54 等）见文档末批结论 |
| [`docs/known-issue-*.md`](docs/) | 已解决的坑：DXGI 拆除崩溃、D3D12 resize、M4 回读为零。**含定位过程与元教训** |
| [`docs/M2-getting-started.md`](docs/M2-getting-started.md) | ⚠️ **历史文档**。M2 开工指南，已完成；保留 §2–§3 的 D3D12 陷阱与 §5 黑屏决策树 |
| [`engine/source/runtime/render/README.md`](engine/source/runtime/render/README.md) | 渲染层阅读指南：分层、依赖方向、硬性规则、文件速查、进度 |
| [`engine/shader/README.md`](engine/shader/README.md) | 着色器：目录、构建、实测确认的三件事、**寄存器空间约定**（C++ 与 HLSL 唯一的契约） |
| [`engine/cmake/README.md`](engine/cmake/README.md) | RHI 抽象边界检查的规则与实现（含踩过的坑） |
| [`docs/research/`](docs/research/) | 调研原始证据清单，每条带 URL 与置信度标注 |

## 验证

```bat
:: 不需要 GPU 的五条
build\bin\rhi_probe.exe --contract             :: RHI 抽象契约（71 条 + api-budget）
build\bin\rhi_probe.exe --thread-probe         :: core/thread 线程 id 原语
build\bin\rhi_probe.exe --input-probe          :: P5a/D16：输入帧快照状态机（headless）
build\bin\rhi_probe.exe --unit-probe           :: P6a：headless 聚合（契约+输入+内容，单进程单退出码）
build\bin\rhi_probe.exe --content-probe        :: P4/D19：glTF 最小子集解析（正/反向判据）
build\bin\rhi_probe.exe --help-probe           :: 开关表与解析器一致性自检

:: 渲染探针（默认 D3D12；加 --backend vulkan 就在另一个后端上跑同一个探针）
build\bin\rhi_probe.exe --affinity-probe       :: T1：16 个录制操作从非所有者线程全部被拒
build\bin\rhi_probe.exe --triangle-probe       :: M3：像素回读与逐通道颜色
build\bin\rhi_probe.exe --cube-probe           :: M4：顶点/索引/常量缓冲/BindGroup/深度
build\bin\rhi_probe.exe --texture-probe        :: M4：纹理上传与采样
build\bin\rhi_probe.exe --scene                :: 16 物体真实负载（人看的）
build\bin\rhi_probe.exe --scene --render-mode immediate   :: T2/T3：帧的执行策略
build\bin\rhi_probe.exe --scene --render-mode threaded    :: 经双缓冲队列，像素必须相同
build\bin\rhi_probe.exe --scene-asset-probe    :: P4b：glTF 实例列表场景（节点 TRS + primitive）
build\bin\rhi_probe.exe --scene --scene-gltf <path>       :: 手动入口：用指定 .gltf 当场景内容
build\bin\rhi_probe.exe --swapchain-probe      :: M2：交换链 + Present + resize
build\bin\rhi_probe.exe --backend-probe        :: M5：两个后端逐字段对照
build\bin\rhi_probe.exe --format-probe         :: 非 4 字节格式的字节数往返

build\bin\rhi_probe.exe --selftest             :: 误用检测（含 Renderer 的 pass 未关闭）
build\bin\rhi_probe.exe --help                 :: 全部开关（2026-10-17 快照 29 个长选项 / 30 拼写；由一张表生成，以 --help-probe 为准）
```

**自动化的两个脚本：**

```bat
powershell -File engine\test\run_selftest.ps1 -Probe build\bin\rhi_probe.exe
powershell -File engine\test\run_m2_acceptance.ps1 ^
    -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe

:: P6: one CI entry point with three tiers (measured on this machine):
::   -Tier fast     ~7 s   headless + probes + one short scene smoke (no baseline change)
::   -Tier standard ~18 s  + build-time boundary/layering + test-all D3D12 (default)
::   -Tier full     ~107 s + Vulkan test-all + acceptance (nightly / before merge)
powershell -File scripts\run_ci.ps1 -Tier fast
powershell -File scripts\run_ci.ps1 -Tier standard -SkipBuild
powershell -File scripts\run_ci.ps1 -Tier full

:: P6: --scene-frames shortens the scene smoke without moving the stored baseline
:: (default is still 600 frames; only fast-tier invocations pass 120).
```

`build_win.bat` 会在构建后自动跑**第一条**（外加默认探针路径）。第二条是
**opt-in** 的，因为它要跑 1000 帧 × 两个后端 —— 省略 `-ProbeExe` 会**静默
跳过 11 处探针检查**，所以务必带上。构建期还会自动跑 RHI 抽象边界检查
（`DaedalusRHIBoundaryCheck` 目标）。

> **acceptance 的 OK/FAIL 计数是运行时快照**（受 Vulkan 校验层与环境负载影响）：
> 以 `run_m2_acceptance.ps1` 的实测输出为准 —— 仓库文档里出现的 "99 OK" 一类数字是
> 历史快照，不代表当前必须一致。2026-10-17 基线实测为 97 OK / 2 FAIL（Vulkan 校验层相关），
> 记录见 `build/review-2026-10-17/baseline.md`。

> 收口记录：[`docs/p6-closure.md`](docs/p6-closure.md)；P0–P6 完成度核对：[`docs/p0-p6-completion-audit.md`](docs/p0-p6-completion-audit.md)。

**改动帧生命周期后一定要跑 `run_selftest.ps1`** —— 它的负向断言专门检测
「错误处理路径把设备搞坏」这类只在误用后才暴露的问题（现在共 16 条断言，
其中 4 条是负向的；以 `run_selftest.ps1` 的输出为准）。

### 着色器

`engine/shader/hlsl/*.hlsl` 由 CMake 在构建期调用 `dxc` 编译成 `build/shader/*.dxil`
（目标 `DaedalusShaders`）。加新着色器只需在 `runtime/CMakeLists.txt` 里加一行
`Daedalus_compile_shader(...)`。详见 [`engine/shader/README.md`](engine/shader/README.md)。

## 当前进度

> **这是一份摘要。** 权威只有两处：
> **[`docs/roadmap.md`](docs/roadmap.md) §3**（排期与依赖）与
> **[`docs/rendering-pipeline-design.md`](docs/rendering-pipeline-design.md) §4**（里程碑验收）。
> 本表不含"下一步"—— 那只有 [`docs/roadmap.md`](docs/roadmap.md) §4.2 一处。

| 里程碑（摘要；权威见 roadmap §3） | 状态 | 验收依据（可复跑） |
|---|---|---|
| M0 工程基线 | ✅ | `cmake --build build --config Debug` 成功；边界检查生效 |
| M1 RHI 公共接口 + D3D12 设备创建 | ✅ | `--contract` 64/0；选中 RTX 4080 SUPER、调试层开启、5 帧空循环无错 |
| M2 命令提交 + 交换链 + N-buffering | ✅ | `--swapchain-probe` 6 条断言 ok（含 resize 不泄漏）；`rhi_clear` 1000 帧清屏色随时间变化、**干净退出** |
| M3 着色器 + PSO + 三角形 | ✅ | `--triangle-probe` 两后端 `clear=173952 triangle=52004` |
| M4 资源系统：Buffer / Texture / 上传 | ✅ | `--cube-probe` 两后端 `clear=173756 geometry=56644`；`--texture-probe` 两后端采样同一纹素 |
| M5 同步合并 + 第二个后端验证 | ✅ | `--backend-probe` 34 步 ok；**四个探针在两后端上逐字节相同** |
| M6 渲染器成型 | 部分完成 | 材质部分已完成（= `R4`）；余：多 pass / PSO 数量 KPI / bindless / glTF |
| M7 线性 Render Graph | 待做 | 自动屏障、死代码剔除。前置是 M6 的多 pass |

> **这张表里没有"下一步"。** 它此前在 M6 那一行写着「**下一步**」——
> 而同一个仓库里另外还有六处文档各自那么写。"下一步"只有一处：
> **[`docs/roadmap.md`](docs/roadmap.md) §4.2**。
>
> 那张图里还有本表看不到的两条工作线：**`R1–R4`**（`renderer/` 层落地，
> **已全部完成**）与 **`T0–T5`**（渲染线程，**已全部完成**）。它们与
> M 编号不是同一套，对应关系见 `roadmap.md` §2。

> **这张表以实测为准，不是"代码写完了"。** 每一条的验收依据都是可以直接
> 复跑的命令，而"跑出来的数字"才算依据 —— 例如 M2 那条里"干净退出"曾经
> 不可能（DXGI 拆除崩溃），修好之后才敢写上去。

## 设计要点速览

* **资源用 `Handle{index, generation}`，不用引用计数指针。** 引用计数回答「谁还持有」，
  而真正要回答的是「GPU 还在用吗」—— 后者只有帧 fence 能回答。
* **删除走 per-frame-slot 退役数组。** 第 N 帧请求销毁的资源，在第 `N + frames_in_flight`
  帧的 fence 通过后释放。不需要 UE 那种全局收尸队列（实测每帧 >5ms）。
* **只有一个 `CommandList` 类型，且它没有 `Create*`。** 用类型系统强制「创建与录制分离」。
* **PSO 与 PipelineLayout 是两个独立对象。** 换 PSO 不作废已绑定的 set 0/1/2 ——
  这正是 UE 做不到的事（RDG 文档原文：*"Binding a pipeline state invalidates all shader bindings"*）。
* **绑定按更新频率分区**：set 0 每帧 / set 1 每 pass / set 2 每材质 / set 3 bindless / push constant 每 draw。
* **能力查询走 `DeviceCaps` 结构体，不走 `#if PLATFORM_`。**
* **后端类型零泄漏，构建期强制检查。**
