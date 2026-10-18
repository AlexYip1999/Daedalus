---
name: Daedalus-code-style
description: Daedalus/Daedalus 引擎的代码风格与注释规范。写这个仓库里任何 C++/CMake/PowerShell/HLSL 代码前先加载。涵盖文件头形态、分节线宽度、命名、注释该写什么（及不该写什么）、诊断输出前缀、探针与验收脚本的固定结构。Use when writing or reviewing any code in the Daedalus (Daedalus) engine repo.
whenToUse: 在 Daedalus/Daedalus 仓库里新增或修改 C++、CMake、PowerShell、HLSL 文件时；review 他人改动是否符合本仓库风格时。
---

# Daedalus 代码风格

这份规范来自工作区里 49 个源文件的**实际形态统计**，不是设计意图。
统计口径写在每条规则后面，便于核对。

## 0. 最重要的一条：注释写"为什么"，不写"是什么"

这是本仓库与其他 C++ 项目最大的差别，也是最容易写错的一条。

**要写的**（按价值排序）：

1. **为什么这样设计** —— 取舍、被放弃的替代方案、代价。
2. **踩过的坑，完整记录** —— 现象 → 根因 → 教训。写全，不要压缩成一句"注意这里"。
3. **通用规则** —— 从具体问题提炼出的、可复用的判断准则。
4. **报错信息会把人引向哪里** —— 如果报错与根因方向相反，明确写出来。
5. **与 UE / 其他引擎的对照** —— 本仓库是教学项目，对照本身就是内容。

**不要写的**：

- `// 设置 viewport` 这种把代码翻译一遍的注释 —— 零信息量。
- `// TODO: 以后优化` —— 没有"为什么现在不优化"。要写就写清是什么挡住了。
- **"防御性代码"式的检查** —— 每个检查都要能说出"哪个真实场景会触发它"。
  说不出来就是噪音。本仓库里大量检查都附了触发场景，照那个标准写。

**为什么值得花这个成本**：这个引擎的产出物是**理解**，不只是可运行的代码。
一段没有"为什么"的实现，三个月后连作者自己都要重新推导一遍。

**形态**（实测：`【】` 出现 376 次 / 49 个文件，平均每文件 7.7 处）：

```cpp
// 【为什么 X 不在这里做】
// 直接原因……
//
// 【为什么会踩这个坑】
// 现象：……
// 根因：……
// 教训：**一句可复用的话。**
```

`【】` 用来标记**小标题**，让长注释可扫读。`**加粗**` 用在最该被记住的那句上 ——
用得太频繁等于没用。

## 1. 文件头

**`.hpp` 的顺序：`#pragma once` 在最前，然后才是注释头。**
实测 11:1 —— 唯一的例外是 `shader_loader.hpp`，那是历史遗留，不要跟着学。

```cpp
#pragma once
//
// 探针共用工具（数学 + 步骤报告）
//
// 【为什么放在 probe/ 而不是公共层】
// 这里的数学是"够用就好"的临时实现 —— 引擎里已经有 GeoMath.hpp，
// 但它没有矩阵求逆之外的相机构造，而且探针刻意只用最小依赖。
//
#include "runtime/function/render/rhi/types.hpp"
```

**`.cpp` 的顺序：注释头 → 平台宏 → include。**

```cpp
//
// D3D12 后端：缓冲与 CPU 回读 —— M4 的第一块
//
// 【为什么这块先在 M3 之后立刻做】
// M3 的探针能报告"shader -> root signature -> PSO -> bind -> draw 全部 ok"，
// 但那**只证明 API 调用成功**，不证明三角形真的出现在屏幕上。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/function/render/rhi/d3d12/d3d12_device.hpp"

#include <cstdio>
```

`WIN32_LEAN_AND_MEAN` / `NOMINMAX` **必须在所有 include 之前**，连自己的头也要让路 ——
`d3d12.h` 会拉进 `windows.h` 的 min/max 宏，报错形态是
`'(': illegal token on right side of '::'`，完全看不出与 windows.h 有关。
这条已经写进 `d3d12_device.cpp` 的注释，照抄那个写法。

## 2. 分节线：两种形态，不要混用

实测 170 条分隔线 + 182 条行内小节标记。两者是**不同的东西**。

### 形态 A —— 分隔线：整行 69 个破折号

实测 170 条里有 **168 条恰好 69**（另 2 条 65，是历史手误）。
连前缀算一整行 72 字符。前后各一行 `//`：

```cpp
// ─────────────────────────────────────────────────────────────────────
// 渲染目标 / render pass
//
// 【为什么清屏是 pass 的初始化，而不是一条独立命令】
// Vulkan 的 loadOp 只能在 pass 开始时确定，pass 一旦开始就不能改。
// ─────────────────────────────────────────────────────────────────────
```

函数级实现里同样用形态 A，不写小标题：

```cpp
// ─────────────────────────────────────────────────────────────────────
// 屏障
// ─────────────────────────────────────────────────────────────────────
```

### 形态 B —— 行内小节标记：`── 标题 ──…`

**这是声明列表内部的小节标签**（`class` / `struct` 成员之间），
不是分隔线：

```cpp
    // ── 录制边界 ────────────────────────────────────────────────
    virtual void Begin() = 0;
    virtual void End()   = 0;

    // ── 屏障（显式，粒度 = 整个资源）────────────────────────────
    virtual void Transition(TextureHandle texture, ResourceState before, ResourceState after) = 0;

    // ── 绑定 ────────────────────────────────────────────────────
    virtual void SetPipelineLayout(PipelineLayoutHandle layout) = 0;
```

要点：**开头 `// ── `（两破折号 + 空格），标题后接空格，再用破折号补到行宽**。
补几条破折号不重要（实测宽度 55–69 都有），**但开头必须是 `── ` 两破折号** ——
那才是它与形态 A 的区分标志。

> **我在这份规范的第一版里把两种形态混在一起统计，得出的
> "全部 69 宽"是错的**（真实分布是双峰：69 与随标题长度浮动的 55–65）。
> 记这个错误本身有用：**统计口径错了，结论就会错，而且错得很像真的。**
> 按形态分类重新统计才看出真正的规则。

## 3. 命名

| 对象 | 规则 | 实例 |
|---|---|---|
| 类型 / 函数 / 方法 | `PascalCase` | `D3D12CommandList`、`CreateBuffer`、`SetRenderTargets` |
| 成员变量 | `m_` + camelCase（实测 730 处） | `m_device`、`m_descriptor_allocator` |
| 局部变量 / 参数 | `camelCase` | `heap_type`、`row_pitch` |
| 编译期常量 | `k` + PascalCase | `kWidth`、`kVertexStride`、`kUnboundedArray` |
| 枚举**值** | `PascalCase` | `ResourceState::RenderTarget`、`LoadOp::DontCare` |

**枚举值不要用 `UPPER_SNAKE_CASE`** —— 那是 D3D12/Vulkan 头文件的风格，
本仓库的抽象层枚举一律 PascalCase。后端翻译函数负责转换。

**翻译函数的固定命名**：`ToDXGIFormat`、`ToD3D12ResourceState`、`ToD3D12Filter`。
每一个抽象层枚举 → 后端的翻译都写成 `ToXxx` 自由函数，放在匿名 namespace 里。

## 4. 代码格式

**这一节的权威来源是仓库根目录的 `.clang-format`，不是本文档。**
下面的文字是它的说明与理由；两者冲突时以 `.clang-format` 为准
（因为它能被工具执行，而文字不能）。

```powershell
# 就地格式化（需要 clang-format，VS2022 自带）
& "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-format.exe" -i <files>

# 只检查不改（有差异则退出码非 0）
& "...\clang-format.exe" --dry-run --Werror <files>
```

**路径里的 `x64` 不能省，而且必须写全。** 同一个 VS 安装下还有一个
`VC\Tools\Llvm\ARM64\bin\clang-format.exe`，它会先被
`Get-ChildItem -Recurse -Filter clang-format.exe | Select -First 1` 找到。
在 x64 机器上它**根本跑不起来**，报
`The specified executable is not a valid application for this OS platform`。

危险的地方在于这个失败**看起来像成功**：

```powershell
foreach ($f in $files) { & $exe --dry-run --Werror $f; if ($LASTEXITCODE -ne 0) { $bad++ } }
```

`&` 抛的是**非终止性**错误，`$LASTEXITCODE` 会保留上一次外部命令的值
（通常是 0），于是循环跑完报 `needing format: 0` —— 而 clang-format
一次都没执行。实测踩到过：那一轮它先说"0 个文件需要格式化"，
换成 x64 路径之后真实结果是 **6 个**。

> 又是本仓库那条老规律：**一个没运行的检查，和一个通过的检查，
> 在输出里长得一模一样。** 判断方法：这个检查在**已知不合规**的输入上
> 会不会报错？答不上来，就先拿一个故意写坏的文件试一次。

### 4.1 大括号一律另起一行 —— 包括 lambda

```cpp
void DoThing()          // 函数
{
    if (ready)          // 控制语句
    {
        submit([&]       // lambda 的 { 也另起一行
        {
            draw();
        });
    }
}
```

**唯一的例外是空体** `void Clear() {}` —— 空花括号里没有内容，
拆成两行只是噪音（`.clang-format` 里的 `SplitEmptyFunction: false`）。

**短语句也不允许挤在一行**：`if (x) { return; }` 违反这条规则，
因为它的大括号没有换行。留一个例外，规则就变成"大多数情况下换行"，
而那与"换行"是两条不同的规则。

**但 `case` 标签不受影响**：`case Filter::Linear: return VK_FILTER_LINEAR;`
里没有大括号。那正是翻译表能一眼核对完的原因 —— 把它拆成两行，
表格就变成流水账了。

### 4.2 格式化**只准挪空白**

这是验收任何格式化配置的不变量：

> **格式化前后，把文件里的空白与续行反斜杠全部去掉，剩下的文本必须逐字符相同。**

一旦不相等，说明工具改的不只是格式。实测就是这么抓到
`FixNamespaceComments: true`（LLVM 默认）在每个 `}` 后补
`// namespace Daedalus` —— 22 个文件因此各多了 19 个非空白字符。
`.clang-format` 里已经把它、`SortUsingDeclarations`、`ReflowComments`
一起关掉了：它们都是好习惯，但都不属于"格式"。

### 4.3 两个已知的、无法避免的偏差

| 现象 | 原因 |
|---|---|
| `{ }` → `{}`（317 处） | **clang-format 没有保留空花括号内空格的选项**（没有 `SpaceInEmptyBraces` 这个键，实测报 unknown key）。想保留就只能弃用 clang-format 改写检查脚本 |
| 多行的 `#define` 被拆开并补上 `\` | 合法且必要（续行符），但它确实增加了非空白字符 —— 上面那条不变量因此要额外去掉 `\` 再比 |

### 4.4 其余约定

- **4 空格缩进**，不用 tab；列宽 100。
- **默认成员初始化紧贴**：`uint32_t count{0};`、`bool is_valid{false};`
  （格式化之前仓库里写的是 `{ 0 }`，clang-format 会把空格去掉）。
- **指针/引用靠左**：`const char* name`、`VkBuffer& out`（实测 323 : 0）。
- **连续赋值/声明不做列对齐**。对齐会让"改一个名字"变成"改一整段"的
  diff，review 就再也看不出哪一行真的变了。
- **include 不排序**（`SortIncludes: Never`）。include 顺序有时是语义的
  （谁依赖谁、谁先声明前置宏），排序器只看字符串。
  例：`d3d12_device.hpp` 的每条 include 都有注释说明它为什么在那个位置。
- 参数列表过长时**按语义换行**，不按列对齐：
  ```cpp
  const HRESULT hr = m_device->CreateCommittedResource(
      &heap_props, D3D12_HEAP_FLAG_NONE, &resource_desc, creation_state,
      nullptr, IID_PPV_ARGS(&entry.resource));
  ```
- `switch` 覆盖枚举时**每个值都列出来**，不写 `default:` ——
  这样新增枚举值会得到编译警告而不是静默走 default。

### 4.5 还没有自动强制

`.clang-format` 本身**不会**在构建时拦截未格式化的代码。
目前靠手动跑 `clang-format -i`。要变成强制的，需要像
`engine/cmake/check_rhi_boundary.ps1` 那样加一个构建期检查目标 ——
那是一个独立的取舍（多一个构建步骤 vs 规则靠自觉），还没有做。

## 5. 诊断输出

**必须走 stderr，且带前缀。** stdout 是块缓冲的，这个引擎在 teardown 时会崩
（`docs/known-issue-dxgi-teardown.md`），stdout 缓冲区内容会整段丢失 ——
表现是"什么都没输出就崩了"。

| 前缀 | 用在哪 |
|---|---|
| `[RHI][D3D12]` / `[RHI][Vulkan]` | 后端内部（实测 `[RHI]` 155 处） |
| `[contract]` | 抽象契约测试 |
| `[boundary]` | 边界检查脚本 |
| `[triangle-probe]` / `[cube-probe]` / … | 各探针用**自己的文件名**做前缀 |

**报错必须带调用点**。D3D12 侧用现成的宏：

```cpp
ReportMisuse(Daedalus_CMD_WHERE(), "SetRenderTargets without Begin()");
```

**枚举值在报错信息里必须打印成名字，不能打数字。**
`LoadOp=2` 对排查毫无用处。所以每个抽象层枚举都配一个 `ToString`，
放在 `backend.cpp` 里。实测 `ToString` 一族覆盖了全部公共枚举。

**报错要说明"你可能做错了什么"，而不只是"哪里错了"**：

```cpp
std::fprintf(stderr,
             "[RHI][D3D12] %s: color target %u is in state %s, not RenderTarget. "
             "Did you forget Transition(..., RenderTarget) before SetRenderTargets?\n",
             Daedalus_CMD_WHERE(), i, ToString(state));
```

## 6. 探针（`probe/*.cpp`）

每个探针文件**自带一个局部 `Step`**（放在匿名 namespace 里），
不用 `probe_common.hpp` 的那个 —— 因为输出前缀要带自己的名字：

```cpp
bool Step(bool ok, const char* what)
{
    // stderr 无缓冲：崩溃时不会丢进度
    std::fprintf(stderr, "[cube-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}
```

用法固定为**累加式**：`ok = ok && Step(条件, "描述")`。实测 41 处，
全部是这一个形态。不要 `if (!Step(...)) return;`，也不要把参数顺序倒过来。

```cpp
// 条件在前、描述在后 —— 这是 Step(bool ok, const char* what) 的签名决定的
ok = ok && Step(vertex_buffer.IsValid(), "CreateBuffer(vertex, DEFAULT heap, via staging)");
ok = ok && Step(req.row_pitch > 0 && req.total_bytes > 0, "QueryTextureCopyRequirements");

// 没有累加变量时，直接接 bool（backend_probe.cpp 的写法）
const bool d3d12_ok = Step(d3d12 != nullptr, "Device::Create(D3D12)");
```

**`FAILED` 这个字符串是验收脚本的匹配目标**，不要改它的拼写。

探针里**不要 `using namespace Daedalus::RHI`**。本目录现有 3 个文件用了
（`render_pass_probe.cpp`、`scene.cpp`、`texture_probe.cpp`），
但那是要被纠正的做法 —— 用 `RHI::` 限定（在 `Daedalus::Render` 里就能用），
`backend_probe.cpp` 就是这么写的。显式限定让"这个探针用了哪些 RHI 类型"
一眼可见，也让"它有没有偷偷用后端类型"便于核对。

## 7. 验证纪律（属于风格的一部分）

**每个断言都必须能失败。** 写完一个检查，必须注入一次已知故障确认它会红。
不能失败的支持等于没有支持。仓库里已记录 8 次"检查在骗人"，
清单在 `engine/cmake/README.md` —— 新增检查时对照那个清单。

**判据必须携带被验证性质的信息。** 如果故障与正常两种情况产生同一个
可观测量，那个量就不是判据。典型反例：用 `geometry=56644 px` 去验证
"顶点数据来自 CPU"，而全零顶点同样产生那个数字。

**注入实验要打中真正执行的路径。** 曾经注入到一条死分支上，
结果"注入后依然通过"，看起来反而更像验证有效。

## 8. 从 D3D12 移植到第二个后端时容易犯的错

这几条都是"只有一个后端时不可能发现"的类别，新增后端时优先自查：

- **同一个 `DeviceCaps` 字段在两个后端上必须问同一个问题。** 实测踩过：
  D3D12 用 `HighestShaderModel >= 6.6` 判断 mesh shader（那是**编译器**的能力），
  Vulkan 用扩展是否存在（**设备**的能力），同一块 GPU 上给出相反答案。
- **一个后端查询、另一个假设，也是不对称。** `enhanced_barriers` 在 D3D12 上
  是 `CheckFeatureSupport` 查的，Vulkan 侧写死 `= true` 就是错的 ——
  即使推理正确（设备创建时已强制启用 synchronization2）。
- **未实现的方法要有函数体，且函数体要报错**，不能留空。
  留空的后果是"调用后什么都没发生"，而"什么都没发生"与"调用了但没效果"
  在上层看来完全一样。
- **CMake 里未定义变量展开成空串而不报错。** 凡是要用的变量，先问它
  "在哪一行被 `set`"。实测踩过：SPIR-V 编译调用依赖的 `Daedalus_SHADER_DIR`
  在后面才 `set`，路径变成 `/cube.frag.hlsl`，错误要到构建时才出现。

## 9. 语言与编码

- **注释一律中文**（实测 36/49 个文件含中文；另外 13 个是纯接口文件）。
  英文只用于：代码标识符、API 名称、以及既有英文注释的延续。
- **文件一律 UTF-8 无 BOM**。MSVC 用 `/utf-8` 编译。
- **`engine/cmake/*.ps1` 与 `build_win.bat` 必须是纯 ASCII**（实测
  `check_rhi_boundary.ps1` 非 ASCII 字节数 = 0）。PowerShell 5.1 按 ANSI 读
  无 BOM 文件，中文注释会乱码并吞掉下一行 —— 这正是那个边界检查曾经
  静默失效的原因，见 `engine/cmake/README.md`。
- **`engine/test/*.ps1` 可以含中文**（`run_m2_acceptance.ps1` 现有 12 个
  非 ASCII 字节，是首行的「验收」二字，解析正常）。但这是**历史既成事实，
  不是许可** —— 新增非 ASCII 前先确认脚本仍能被 PS 5.1 解析并运行，
  而不是假设它没问题。两个目录的差别来自它们的历史，不来自设计。

## 10. 容易被 Windows 头文件咬到的名字

**下面这份名单是实测出来的**（`#ifdef` 探测 + 在 Windows SDK 10.0.26100.0
头文件里查定义），不是凭记忆写的。第一版我凭记忆写错了两个
（以为 `small`、`interface` 是宏，实际不是），还漏了一个（`pascal`）——
**记错的规则比没有规则更糟，用户会照着做却仍然撞宏。**

实测为宏（`#define WIN32_LEAN_AND_MEAN` + `#define NOMINMAX` + `<windows.h>` 之后）：

| 名字 | 定义在哪 | 展开成 | 危害 |
|---|---|---|---|
| `near` | `minwindef.h` | **空** | 标识符直接消失 |
| `far` | `minwindef.h` | **空** | 同上 |
| `pascal` | `minwindef.h` | `__stdcall`（或空） | 类型/变量名被改写 |
| `CreateWindow` | `winuser.h` | `CreateWindowW` | 自己的函数名被改名 |
| `GetObject` | `wingdi.h` | `GetObjectW` | 同上 |
| `LoadImage` | `winuser.h` | `LoadImageW` | 同上 |
| `DrawText` | `winuser.h` | `DrawTextW` | 同上 |
| `GetMessage` | `winuser.h` | `GetMessageW` | 同上 |
| `ERROR` | `wingdi.h` | `0` | 枚举值变成 0 |
| `DELETE` | `winnt.h` | `0x00010000L` | 枚举值变成常量 |
| `GetCurrentTime` | `WinBase.h` | `GetTickCount()` | 自己的函数被改写成系统调用 |
| `Yield` | `WinBase.h` | 空 | 标识符消失 |

**实测为自由名字**（不是宏，可以放心用）：`small`、`interface`、`min`、`max`
（后两个靠 `NOMINMAX` 保住）。

本仓库踩过两次：
- `near` 被展开成空 → 报错 `'const auto': no variable declared before '='`，
  完全看不出与 windows.h 有关（见 `texture_probe.cpp` 里 `within_tolerance` 的注释）。
- `CreateWindow` 撞宏 → 探针里的窗口函数改名为 `MakeProbeWindow`
  （见 `rhi_probe.cpp`）。

**注意 `NOMINMAX` 只保住 `min`/`max`，其余全靠改名。**
不确定某个名字时，查 `<Windows Kits>\Include\<ver>\shared\minwindef.h`
（`near`/`far`/`pascal` 在那里，无条件定义）或 `um\winuser.h`。

**项目用 `/utf-8` 编译**（`CMakeLists.txt` 的 `add_compile_options("/utf-8")`），
所以中文注释不会触发 C4819 —— 但那是**项目级**选项，脱离 CMake
手动 `cl` 编译单个文件时会丢，届时中文会报 C4819 并可能损坏。
