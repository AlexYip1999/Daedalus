# 着色器

## 目录结构

```
engine/shader/
└── hlsl/                      当前使用的着色器（D3D12 先行）
    ├── common.hlsli           ★ 寄存器空间约定 —— C++ 与 HLSL 之间唯一的契约
    ├── triangle.vert.hlsl     M3：用 SV_VertexID 生成三角形，不依赖任何 Buffer
    ├── triangle.frag.hlsl
    ├── cube.vert.hlsl         M4：读顶点缓冲 + 常量缓冲
    ├── cube.frag.hlsl         顶点色直接输出（材质 0 用它，set 2 为空）
    ├── cube_tint.frag.hlsl    R4c：读 set 2 的 `MaterialConstants::tint`
    ├── texture.vert.hlsl      M4 末：全屏四边形 + Texture2D.Sample
    └── texture.frag.hlsl
```

> **`cube_tint.frag.hlsl` 存在的理由是"让 set 2 的失效看得见"。**
> `cube.frag.hlsl` 没有任何输入参数，所以两个材质共用它时，
> "切了 PSO / 重绑了 set 2"与"什么都没做"画出的东西**完全一样** ——
> 于是切换逻辑写错了也验不出来。从 set 2 读一个颜色乘上去之后，
> 漏绑 set 2 会直接体现在像素上（实测：几何 43699→25295、色相 6→5）。

> **`glsl/` 已于 2026-09 删除。** 它是 M3 之前的学习代码，含一个 4.65 MB 的
> `glslc.exe`。删除依据：**没有任何 CMake 目标引用它**（唯一调用者是它自带的
> `compile.bat`），而 SPIR-V 现在由 `dxc -spirv` 从 HLSL 直接生成 ——
> 一份源码两个后端，GLSL 那条路已经不需要了。
> 内容在 git 历史里：`git show a477163:engine/shader/glsl/simple_shader.vert`。

产物编译到 `build/shader/*.dxil` 与 `build/shader_spv/*.spv`（均不入库，`.gitignore` 已排除）。

## 构建

`dxc.exe` 由 Vulkan SDK 提供（本机在 `G:\ToolChain\vulkan\Bin\dxc.exe`）。
CMake 用 `find_program` 自动查找，也可以显式指定：

```bat
cmake -S . -B build -DDaedalus_DXC="C:/path/to/dxc.exe"
```

查找失败时**只发警告、不让构建失败** —— 因为渲染层的 C++ 代码不需要着色器也能编译，
让整个工程因为缺 dxc 而无法构建会掩盖真正的问题。但那样 `rhi_probe` 的着色器探针会失败。

编译目标：`DaedalusShaders`（是 `ALL` 目标，并且是 `DaedalusRuntime` 的依赖，会自动跑）。

## 加一个着色器要改哪里

`engine/source/runtime/CMakeLists.txt` 里加一行：

```cmake
Daedalus_compile_shader("${Daedalus_SHADER_DIR}/mything.vert.hlsl" vs_6_0 VSMain)
```

然后**重新 configure**（CMakeLists 变了）。只改 `.hlsl` 内容不需要重配置，
`add_custom_command` 的 `DEPENDS` 会让它重新编译。

## 实测确认的三件事

这三条都曾经是「看起来合理」的猜测，写了个探针实测之后才确定
（`build\bin\rhi_probe.exe --shader-probe`）：

| 问题 | 实测结论 |
|---|---|
| 缺 `dxil.dll`（DXIL 签名库）会导致编译失败吗？ | **不会**。dxc 只打印一条警告，编译成功 |
| 加 `-Vd` 会影响产物吗？ | **不会**。产物字节数完全相同（3124）。签名与验证是独立的两件事 |
| 未签名的 DXIL 驱动会拒绝吗？ | **不会**。成功创建了 `ID3D12GraphicsPipelineState` |

**结论：不需要 `dxil.dll`，也不需要 `-Vd`。** 保留默认的 DXIL 验证（它在编译期
多一层保护）。那条签名警告准确描述了事实（发行版需要签名），不影响开发。

要消除警告：从 [DirectXShaderCompiler releases](https://github.com/microsoft/DirectXShaderCompiler/releases)
取 `dxil.dll` 放到 `dxc.exe` 同目录。

## 产物格式

`build/shader/*.dxil` 是 **DXC 容器**格式：magic 为 `DXBC`（不是 `DXIL`），
偏移 24 处是 4 字节容器长度。不加调试信息时可能产出裸 DXIL（magic `DXIL`）。
探针两种都识别 —— 依赖单一格式是没必要的脆弱性。

> 探针的实现是 `rhi/d3d12/create_shader_test.cpp`（函数名仍是 `RunShaderProbe`，
> 开关仍是 `--shader-probe`）。**它此前叫 `shader_probe.cpp`** ——
> 那份文件本来在 `runtime/function/shader/` 下，而那个位置**不在任何边界
> 检查的覆盖范围内**，于是一个违反"探针不得直接调后端 API"的文件从来没被
> 检查过。2026-09 的目录整理把它移到了允许裸调用的目录里。

## 寄存器空间约定（最重要的一节）

`common.hlsli` 顶部的注释是 C++ 与 HLSL 之间**唯一的契约**，必须与
`rhi/descriptors.hpp` 的 `BindingSetSlot` 严格一致：

| HLSL | RHI | 更新频率 |
|---|---|---|
| `space0` | set 0 | 每帧（相机、时间、光照） |
| `space1` | set 1 | 每 pass |
| `space2` | set 2 | 每材质 |
| `space3` | set 3 | bindless 数组 |
| `register(bN)` | push constant | 每 draw |

**为什么必须写下来而不是靠记忆**：D3D12 的 root signature 是扁平的，
只有 register + register space，**没有 "set" 这个概念** —— set 是被映射到 space 上的。
一旦 C++ 侧改了分区而 HLSL 没跟着改，症状是「着色器能编译、PSO 能创建、
但运行时读到的常量全是垃圾」，而调试层不会报错，因为从 API 角度看一切合法。

## 为什么 M3 的三角形着色器不用任何 Buffer

`triangle.vert.hlsl` 用 `SV_VertexID` 直接算三角形，不读顶点缓冲、不绑常量缓冲。
这是刻意的：把「管线能不能通」与「资源/绑定模型对不对」分开验证。
如果三角形是错的，问题一定在 PSO / viewport / 光栅化状态。

顶点缓冲与常量缓冲都留到 M4（两者都需要 Buffer 才能验证）。
**一次只引入一个变量** —— 这是排查渲染问题的通用策略。
