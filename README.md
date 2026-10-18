# Daedalus Game Engine

一个以「理解游戏引擎架构」为目标的 C++17 小型引擎。当前重点：**渲染管线与 RHI 抽象层**。

## 构建

### 前置条件

| 依赖 | 本机实测 |
|---|---|
| Visual Studio 2022（含 C++ 桌面开发负载） | 17.14 + MSVC 19.44 ✅ |
| CMake ≥ 3.10 | 3.27.3 ✅ |
| Windows SDK（含 D3D12） | 10.0.26100.0 ✅ |
| Vulkan SDK | `G:\ToolChain\vulkan` ✅（**M5 之前非必需**） |

git 子模块（glfw / imgui / json）会由构建脚本自动拉取。

### 一键构建（Windows）

```bat
build_win.bat
```

Linux：`build_linux.sh`（D3D12 后端仅 Windows；Linux 上目前只能构建到窗口系统与 RHI 公共层）。

### 手动构建

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug
```

平台由 `CMAKE_SYSTEM_NAME` 自动判定，不需要传 `-DPLATFORM_WINDOWS=ON`。

### ⚠️ 已知环境问题：`VCTargetsPath` 被污染

本机用户级环境变量 `VCTargetsPath` 的值末尾多了一个引号和 ` /M`：

```
C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Microsoft\VC\v170" /M
```

这会让 **任何** CMake + Visual Studio 工程配置失败：

```
CMake Error at CMakeLists.txt:2 (project):
  Failed to run MSBuild command ...
  error MSB4102: The value "...\v170" /M \Microsoft.Cpp.Default.props"
                 of the "Project" attribute in element <Import> is invalid.
```

**临时规避**：`build_win.bat` 已在进程内清除它。

**根治**（推荐，它是 VS2019 时代的遗留物，VS2022 不需要手工设置）：

```
控制面板 → 系统 → 高级系统设置 → 环境变量 → 删除用户变量 VCTargetsPath
```

或者用一条命令（需要重开终端才生效）：

```powershell
[Environment]::SetEnvironmentVariable('VCTargetsPath', $null, 'User')
```

### 网络

GitHub 直连不通时，git 已配置了本地代理 `http://127.0.0.1:7890`。若代理未启动，
`git submodule update` 会失败。

## 可执行文件（构建后位于 `build\bin\`）

| 程序 | 用途 |
|---|---|
| `rhi_probe.exe` | **里程碑验收程序**。枚举适配器、创建 D3D12 设备、打印能力、跑空帧循环验证 frame slot 轮转与 fence、测试未注册后端的干净失败 |
| `glfwTest.exe` | 窗口系统 + 引擎主循环 |
| `Win32Test.exe` | 原生 Win32 窗口 |

## 文档

| 文档 | 内容 |
|---|---|
| [`rendering-pipeline-design.md`](rendering-pipeline-design.md) | **渲染管线架构设计与里程碑路线图**。先读这个。含 8 条关键设计决策、帧生命周期原则、接口草图、M0–M7 验收标准 |
| [`docs/M2-getting-started.md`](docs/M2-getting-started.md) | **M2 开工指南**（当前里程碑）：要实现的函数清单、6 个必撞的坑、黑屏调试决策树、验收标准 |
| [`ue-rhi-critique-and-mini-engine-design.md`](ue-rhi-critique-and-mini-engine-design.md) | UE RHI 的具体缺陷（含 Epic 官方文档一手引用）+ WebGPU / Diligent / Godot / Flax / The-Forge / bgfx 的设计经验 + 15 条可落地建议 |
| [`engine/source/runtime/function/render/README.md`](engine/source/runtime/function/render/README.md) | 渲染层阅读指南：分层、依赖方向、硬性规则、文件速查、进度 |
| [`engine/shader/README.md`](engine/shader/README.md) | 着色器：目录、构建、实测确认的三件事、**寄存器空间约定**（C++ 与 HLSL 唯一的契约） |
| [`engine/cmake/README.md`](engine/cmake/README.md) | RHI 抽象边界检查的规则与实现（含两个踩过的坑） |
| [`docs/research/`](docs/research/) | 调研原始证据清单，每条带 URL 与置信度标注。`ue-rhi-research-report.md` 里的 Epic 官方数据被设计文档多处引用 |

## 验证

```bat
build\bin\rhi_probe.exe                                       :: M1 验收 + M3 前置（着色器链路）
build\bin\rhi_probe.exe --shader-probe                        :: 只验证 HLSL -> DXIL 链路
build\bin\rhi_probe.exe --selftest                            :: 触发误用，人工看诊断
powershell -File engine\test\run_selftest.ps1 ^
    -Probe build\bin\rhi_probe.exe                             :: 自动校验 10 项断言
```

`build_win.bat` 会在构建后自动跑上面全部内容。构建期还会自动跑 RHI 抽象边界检查
（`DaedalusRHIBoundaryCheck` 目标）。

**改动帧生命周期后一定要跑 `run_selftest.ps1`** —— 它包含 3 条负向断言，
专门检测「错误处理路径把设备搞坏」这类只在误用后才暴露的问题。

### 着色器

`engine/shader/hlsl/*.hlsl` 由 CMake 在构建期调用 `dxc` 编译成 `build/shader/*.dxil`
（目标 `DaedalusShaders`）。加新着色器只需在 `runtime/CMakeLists.txt` 里加一行
`Daedalus_compile_shader(...)`。详见 [`engine/shader/README.md`](engine/shader/README.md)。

## 当前进度

| 里程碑 | 状态 | 验收依据 |
|---|---|---|
| M0 工程基线 | ✅ | `cmake --build build --config Debug` 成功；边界检查生效 |
| M1 RHI 公共接口 + D3D12 设备创建 | ✅ | `rhi_probe.exe` 选中 RTX 4080 SUPER、调试层开启、5 帧空循环无错、Vulkan 干净返回空 |
| M2 命令提交 + 交换链 + N-buffering | 骨架就位 | 目标：屏幕出现随时间变化的清屏颜色 |
| M3 着色器 + PSO + 三角形 | 待做 | 目标：屏幕出现三角形 |
| M4 Buffer / Texture / 上传 / 深度 | 待做 | 目标：3D 立方体正确遮挡 |
| M5 BarrierMerger + Vulkan 后端 | 待做 | 目标：同一份代码跑两个后端 |
| M6 渲染器成型 | 待做 | 材质、多 pass、bindless |
| M7 线性 Render Graph | 待做 | 自动屏障 |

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
