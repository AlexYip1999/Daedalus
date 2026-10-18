# RHI 抽象边界检查（engine/cmake/check_rhi_boundary.ps1）

> **脚本放在哪，以及为什么不是"全放一个目录"**
>
> 仓库里有 5 个脚本，它们**不属于同一类**，所以没有统一收进一个 `scripts/`：
>
> | 脚本 | 位置 | 为什么在那里 |
> |---|---|---|
> | `check_rhi_boundary.ps1` | `engine/cmake/` | 它是**构建系统的一部分** —— 由 `runtime/CMakeLists.txt` 的自定义目标调用（公共层/探针层/验收代码层三个），另有 9 处引用来自 RHI 源码与文档。搬走等于把一个构建规则放到离它执行的地方最远处 |
> | `run_m2_acceptance.ps1` / `run_selftest.ps1` | `engine/test/` | 它们是**验收驱动**，驱动的是同目录的 `rhi_probe.cpp` / `rhi_clear.cpp`。测试与它的驱动住在一起 |
> | `build_win.bat` / `build_linux.sh` | **`scripts/`** | 这两个才是真正的"工具脚本"：从仓库根调用、与代码无结构关系。根目录原来因此多出两个文件，现在只剩 `CMakeLists.txt` 与 `README.md` |
>
> 两个构建脚本会先 `cd` 回仓库根（它们所有路径都相对根），
> 所以在任何目录下调用都能工作。

脚本有**两层**，规则强度不同，因为职责不同。

## 第一层：公共层（`-Layer renderer`，默认）

### 规则

`render/rhi/` 下的公共文件（**不含** `d3d12/` 与 `vulkan/` 子目录）、
`render/renderer/`、`render/scene/`、`render/resource/` 下的任何文件，
以及 `runtime/frame/`（第 21 轮从 `render/renderer/` 提层，脚本已纳入），必须满足：

* 不出现 `ID3D12*` / `D3D12_*` / `IDXGI*` / `DXGI_*`
* 不出现 `Vk*` / `VK_*`
* 不 include `d3d12.h` / `dxgi.h` / `vulkan.h` / `d3d12sdklayers.h`

**目录缺失必须报错，不能静默跳过。** 脚本在 `-RenderDir` 不存在时
`FAILED` 并退出 1；`frame/` 缺失时会打印
`WARNING: frame/ not found ... its files are NOT checked`。
理由：一次"扫了 0 个文件却报 OK"等于没有检查 —— 第 21 轮把 `frame_packet.*`
搬家时就撞到过这个形状（公共层受检数 27→25；"因为搬家掉出检查范围"
与"从未被检查过"后果完全相同）。

违规 → 构建失败。挂在 `DaedalusRHIBoundaryCheck` 目标上（`ALL` 目标，且是
`DaedalusRuntime` 的依赖）。

### 为什么要有这条检查

本项目的设计策略是「**抽象边界现在定死，抽象机制最后再定**」
（见 `docs/rendering-pipeline-design.md` 第 0 节）。这个策略成立的前提是
边界真的守得住。靠自觉守不住 —— 写 D3D12 代码时顺手加一个
`ID3D12Resource*` 参数太自然了。

把它变成构建期失败，边界才从「约定」变成「事实」。这是整个设计里
唯一一条不依赖判断力、只依赖机械规则的约束。

## 第二层：探针层（`-Layer probe`）

### 规则

`render/probe/` 下的文件**可以**命名后端容器类型
（`ID3D12Device`、`IDXGIAdapter`…），因为探针的职责就是直接询问驱动能力；
但**不得直接调用原始后端 API**。对资源的一切操作必须走 RHI。

违规 → 构建失败。挂在 `DaedalusProbeBoundaryCheck` 目标上。

### 为什么这条更弱的规则仍然值得强制

一个直接调 D3D12 的探针，测的是 D3D12 而不是 RHI。
它会在 **RHI 本身坏掉时依然通过** —— 一条无法有效失败的检查。

## 实现上的四个坑（都实际踩过）

### 1. 不要用 grep / rg

最初的实现用 `find_program` 找 `rg`/`grep`，本机两个都没有，
于是 `if(Daedalus_GREP)` 整段被跳过 —— 检查静默不生效。
**一条从未失败过的检查等于没有检查。** 现在用纯 PowerShell，Windows 必然可用。

### 2. 脚本必须是纯 ASCII

Windows PowerShell 5.1 **按 ANSI 读取无 BOM 的文件**。
如果脚本里有中文注释，PS5.1 会把 UTF-8 字节按 GBK 解释，产生乱码，
而乱码可能恰好吞掉后面的换行/字符 —— 实测中它把 `$patterns = @(` 吞进了注释，
导致括号不配平，报出 `Unexpected token ')'`，错误位置还指向无关的行。

**所以这个脚本只用 ASCII，中文解释写在本文档里。**
如果以后一定要在 PowerShell 脚本里写中文，保存时必须带 UTF-8 BOM。

### 3. `.bat` 有同一类问题，而且更凶

cmd.exe 按 **OEM 代码页**（本机 936 = GBK）读取 `.bat`。
`build_win.bat` 曾经混入 UTF-8 中文注释，GBK 解码器从多字节序列中间截断，
尾部垃圾被喂给命令解释器：

```
'ath' is not recognized as an internal or external command
'onfig' is not recognized as an internal or external command
```

`path` 和 `configure` 的头几个字符被吃掉了。`build_win.bat` 现在也是纯 ASCII。

### 4. 「同一行必须有类型名」的检测方式是错的

探针层检查的第一版规则是：「如果这一行同时含有 `ID3D12` 和方法调用，就报违规」。

**它跑通了，但拦不住真正的违规** —— 因为像

```cpp
raw->CreateCommittedResource(...)
```

这样的调用行里**根本没有类型名**，类型是在更早的一行声明的。
实测注入违规后检查仍报 OK —— 差一点就交出一条不会失败的检查。

现在改成两遍扫描：第一遍收集「用后端类型声明的局部变量名」，
第二遍报告在这些名字上调用的方法，并指出变量声明在哪一行：

```
swapchain_probe.cpp(101) [raw call on 'raw' (backend handle declared at line 100)]
```

## P1a 边界 v2：test 层、计数基线、层方向（2026-10-17）

三件事把"边界成立"从逐行规则补成结构断言：

1. **`engine/test` 纳入边界检查**。`rhi_clear` / `rhi_probe` 是最终验收的执行体，
   以前完全在检查之外：它们若直接调后端 API，"验收通过"能说明的东西就少一半。
   调用方式：`-Layer test -TestDir engine/test`，规则与探针层相同（可命名后端
   容器类型，不得调用原始后端 API）。实测 **6 个文件**通过。
2. **计数基线**。逐行规则有个先天缺口：删文件、或把文件移出扫描范围，检查会
   **通过但覆盖变少**。现在 `-ExpectedPublicFiles` / `-ExpectedProbeFiles` /
   `-ExpectedTestFiles` 由 CMake 传入（37 / 16 / 6），不一致即构建失败。
   验证：传 36（实际 37）→ `FAILED: public layer has 37 file(s); the baseline says 36`，
   退出码 1。
3. **层依赖方向**（新脚本 `scripts/check_layering.ps1`，构建目标
   `DaedalusLayeringCheck`）。它回答 RHI 边界检查回答不了的一半问题：
   一个层到底能不能依赖那个层。规则来自蓝图 §4.2：

   | 层 | 允许依赖 |
   |---|---|
   | core | （无） |
   | frame | core |
   | rhi 公共 | core |
   | backend | core、rhi、**自己那一半**（禁止 d3d12↔vulkan 互引） |
   | resource | core、rhi |
   | renderer | core、frame、rhi |
   | scene | core、frame、rhi、renderer、resource |
   | host | 下面各层 |
   | probe / test | 全部（验证代码必须能碰到任何东西） |

   **当前 0 条待迁移边**（P5b 清除了最后一条 `scene -> host`；allowlist 为空，且"待迁移边消失仍必须失败"的守卫保留）：
   - `scene -> host`：D16 / P5，窗口/上下文归 host 后删除。

   （`frame -> renderer` 那条在 P1a 的队列模板化之后已经删除；
   脚本的"待迁移边消失也必须失败"当场抓到了它 —— 修好了却忘记删豁免，
   构建会先失败。）

   脚本还有两条自防呆：① 文件相对路径的 `#include "../../render/rhi/vulkan/..."`
   也被检查（项目根相对路径的老扫描会漏掉它）；② **待迁移边消失时同样失败**
   —— 修好了却忘了删豁免，等于永久开了个洞。实测 86 个源文件、2 条待迁移边，
   注入 `core/thread/thread.cpp` 里一句 `#include "runtime/render/renderer/camera.hpp"`
   → `[core -> renderer]` + 退出码 1；伪造一条 `core -> frame` 豁免 →
   `no longer exists -- remove it` + 退出码 1。

## 验证记录

2026-09 实测：

| 检查 | 正常状态 | 注入违规后 |
|---|---|---|
| 公共层 | `[boundary] OK: N public-layer file(s) checked`，退出码 0（**N 是当时的快照**：写这行时 7；2026-10-17 实测 **37**（`diagnostics.hpp` 27→28、P1d `render_fence.hpp` 28→29、P3 `render_graph.{hpp,cpp}` 29→31、P4 `resource/gltf_loader.{hpp,cpp}` 31→33、P5a `frame/input_snapshot.hpp` + `input/input_system.{hpp,cpp}` 33→36、P5b `frame/engine_runtime_context.hpp` 36→37）） | 在 `rhi/rhi.cpp` 插入 `static ID3D12Device* g_x` → `FAILED` + 行号，退出码 1，构建中断 |
| 探针层 | `[boundary] OK (probe layer): N file(s) checked`，退出码 0（同上：写这行时 7；2026-10-17 实测 **16**（`probe/result_line.hpp` 13→14、P4 `content_probe.cpp` 14→15、P5a `input_probe.cpp` 15→16）） | 在 `probe/swapchain_probe.cpp` 插入 `ID3D12Device* raw; raw->CreateCommittedResource(...)` → `FAILED` + 指出变量声明行，退出码 1，构建中断 |
| load/store 语义 | `readback 9/9 samples match`，退出码 0 | 注释掉 `SetRenderTargets` 里的 `ClearRenderTargetView` → `readback 0/9 samples match` + 读到全零，退出码 1；**同时 triangle 与 cube 探针也一起失败** |
| pass 约束 | 3 条拒绝信息（清屏 / 清深度 / 拷贝） | 去掉任一守卫 → 该条拒绝信息消失，验收脚本计数检查失败 |
| `before` 状态校验 | `transition REJECTED ... caller says before=CopyDst` | 改回「警告后照样发屏障」→ 探针后续的 `current_state` 断言失败（状态被错误地改成了 `ShaderResource`） |
| staging 上传 | `staging control: real VB vs zero VB -- 92226 of 921600 bytes differ` | 跳过 `UploadBufferInitialData` 里的 memcpy → `0 of 921600 bytes differ` + FAILED |
| 纹理上传 + 采样 | `center pixel: A=(b=240 g=30 r=90 a=255) expected=(...)` 两两相等 | 上传时用紧凑行距代替对齐后的 `row_pitch` → 两张纹理都采样到 `(0,0,0,0)`，三条断言全 FAILED |
| 状态转换自检（两个后端） | `mismatched_before=0  first_use_after_acquire=3`(Vulkan) / `=0`(D3D12)，退出码 0 | 注入三次，每次只打掉一条断言：① 删掉「首次 acquire」排除 → Vulkan 变 `mismatched_before=3`，**第 1 条失败、退出码 1**；② `GetTransitionStats` 全返回 0 → **`total` 那条失败**；③ 只把 `mismatched_before` 归零 → **前两条都通过，只有"故意写错必须被发现"那条失败** |
| 调试命名往返（非 ASCII） | 无 `NAME_ROUNDTRIP_FAILED`，退出码 0 | 把 `WidenDebugName` 换回逐字节提升 → **2 条** `NAME_ROUNDTRIP_FAILED`，报出 `"回读缓冲"` → `"￥ﾛﾞ￨ﾯﾻ￧ﾼﾓ￥ﾆﾲ"`（buffer + texture 各一条） |
| 调试标记配对（两个后端） | 误用报错**恰好 1 条**、未关闭报错**恰好 1 条**，退出码 0 | 去掉 Vulkan `BeginEvent` 里的 `++m_debug_label_depth` → `expected exactly 1 stray-EndEvent report, saw 3` **且** `expected exactly 1 unclosed-label report, saw 0`。**同一个注入让两个方向各错一边，这正是"记账差一"的指纹** |
| 能力说明与代码一致 | `the capability NOTE agrees with the code (1 unimplemented entry point(s))` | 把 `1 item` 改成 `3 items` → `the capability NOTE claims 3 unimplemented item(s); the code has 1 NotImplemented call site(s)`，退出码 1 |
| 每像素字节数（非 4 字节格式） | `--format-probe` 三个格式全部 `mismatched=0`，两边退出码 0 | 把下面**五处**中任意一处改回 `bytes_per_pixel = 4`，全部 exit 1：`vulkan_command_list` → 三个格式全错位；`d3d12_device` → R8/R16 错位；`vulkan_upload` → RGBA32F `row 2 byte 0: got 0 want 77`；`d3d12_command_list` → **逐字节比较通过，只有行距上界抓到**；`vulkan_buffer` → 行距越界且 12240/16384 错位 |
| 录制状态守卫覆盖度 | 两个后端各 16 个 `RequireRecording("<操作名>")`，`grep` 出的集合完全相同 | 删掉任意一处 → 两边的操作名集合不再相同。**探针版本已经写了**：`--affinity-probe` 从非所有者线程对着同一批 16 个调用点各调一次，断言拒绝计数**恰好等于 16**。把某一处的归属检查改成 `Any` → `15 of 16` 且**只有那一条断言失败**（T1，见 `docs/render-thread-design.md` §3.4c） |
| 验收代码层（P1a v2） | `[boundary] OK (test layer): 6 file(s) checked` | 在 `engine/test/rhi_probe.cpp` 插入 `ID3D12Device* raw; raw->Release();` → `FAILED` + 行号，退出码 1 |
| 计数基线（P1a v2） | 公共 37 / 探针 16 / 验收 6，构建绿 | 任一处传错一个数字 → `FAILED: ... has N file(s); the baseline says M`，退出码 1（实测 36 vs 37） |
| 层依赖方向（P1a v2） | `[layering] OK: 94 file(s) scanned, dependency direction holds (0 deferred edge(s))` | 注入 `core/thread/thread.cpp` 一行 `#include "runtime/render/renderer/camera.hpp"` → `[core -> renderer]` + 退出码 1；伪造 `core -> frame` 豁免 → `deferred edge no longer exists` + 退出码 1 |

**这几条「注入违规验证」不是走过场。** 探针层的第一次实现就是在这步被抓出无效的 ——
它当时会永远报 OK。**一条没被验证过会失败的检查，不能算检查。**

第 3 行那次注入还顺带证明了一件更有价值的事：把清屏从 `SetRenderTargets`
里去掉后，**原先依赖独立 `ClearRenderTarget` / `ClearDepth` 的 triangle 与
cube 探针也一起失败** —— 这说明这次接口重构与旧行为在语义上等价，
而不只是"新代码自己测试自己"。

## 相关的同类坑清单

这个项目里已经出现过二十二次「检查在骗人」，值得放在一起看：

| # | 现象 | 根因 |
|---|---|---|
| 1 | 边界检查静默不跑 | 依赖 `rg`/`grep`，本机没有 |
| 2 | 边界检查报语法错误 | PowerShell 5.1 按 ANSI 读无 BOM 文件，中文乱码吞掉了下一行 |
| 3 | `build_win.bat` 命令被截断 | cmd.exe 按 OEM 代码页读 `.bat`，同上 |
| 4 | 验收打印 OK 但输出被丢弃 | `>nul` 之后再打印 OK，人看不到检查点 |
| 5 | M2 验收脚本报「通过」而 M2 未实现 | 探针没调用 API；匹配方式也不对 |
| 6 | 状态转换「校验」了却照样发屏障 | 打印警告后继续执行错误路径 —— 「检查了但不拦」同时保留了错误的后果与正确的错觉 |
| 7 | 缓冲区 Transition 完全不校验 | 纹理状态有公共查询路径、缓冲区没有；同一抽象层里两条对称路径校验强度不一致 |
| 8 | 换了堆类型而 cube 探针照样通过 | **判据不携带被测性质的信息**：`CreateCommittedResource` 会清零 DEFAULT 堆，于是"上传完全没做"得到全零顶点，而全零顶点仍渲染出合法几何 —— 像素数一模一样 |
| 9 | Vulkan 每次启动都报 3 行 `fix the call site` | **反向失效：检查每次必然触发。** 一类不可避免的"不符"（刚 acquire 的后备缓冲实际是 UNDEFINED，而契约承诺 Present）没被排除，于是每次运行、每张后备缓冲都会报警 —— 一条必然触发的警告会被训练成背景噪音，真正的不一致也跟着被忽略 |
| 10 | Vulkan 的立方体探针访问违例，花了一整轮才定位到一行 `fprintf` | **检查是对的，是我把它的输出过滤掉了。** 一行 `fprintf` 少写一个 `%s`（10 个参数、9 个转换），从缺失那格起全体错位，最后一个 `%s` 把整数当指针解引用。编译器早就精确报了四条（C4477×2 + C4313×2 + C4474），连"第 7 个实参是 `const char*`"都写明了 —— 但每条构建命令都是 `\| Select-String -Pattern "error"`，警告全被丢掉 |
| 11 | 调试名字的"往返校验"在转换完全错误时报 0 次失败 | **自洽的往返不是验证。** 校验写的是 `read_back != wide`，而 `wide` 由被测的 `WidenDebugName` 算出：转换错了，存进去的是错值，读回来还是那个错值，两边相等 → 通过。注入逐字节提升后失败数是 **0**。修法是让一端走独立路径（系统 `WideCharToMultiByte` 转回 UTF-8 再比），同一注入的失败数变成 2 |
| 12 | 验收脚本在转换完全正确时报"名字往返失败" | **按自然语言匹配的检查，迟早会匹配到"关于这句话的说明"。** 脚本匹配 `read-back mismatch`，而探针里那句说明写的是"后端会打印 read-back mismatch" —— 脚本吃到了这段说明自己。修法是失败路径给一个 token，且任何描述它的地方都不写这个 token |
| 13 | 注入实验"还原"后源码干净，跑出来却像是新代码有 bug | **`Copy-Item` 保留时间戳，于是还原后的源码比它的 `.obj` 旧，MSBuild 不重编译** —— 链接进去的还是注入版本。源码是干净的、二进制是脏的。修法是还原后显式更新时间戳再构建 |
| 14 | 纹理格式的字节数表抄了**五份**，而编译器为其中一份报了十几轮 C4065 | **一条每轮都出现的警告会自动变成背景。** `vulkan_command_list.cpp` 里那个 `switch` 只有 `default`（恒返回 4），C4065 精确指向它，却被 `Select-String "error"` 过滤掉了。修法不是"以后注意看"，而是把假 switch 删掉、五处统一到 `GetFormatByteSize`。**第 10 条的复发，但这次不是"少看一眼"，是"看习惯了"** |
| 15 | 行距判据 `row_pitch >= width*bpp` 对**所有**注入都通过 | **判据写对了还不够，喂给它的数据也得有鉴别力。** D3D12 的行距要向上对齐到 256，宽度取 32 时错误值(128)与正确值(64)**对齐到同一个数**。改成宽度 128 + 双边卡紧上界之后才分得开。实测：有一次注入**逐字节比较完全通过**，只有这条卡紧的判据抓到了它 —— 一版松散的下界会让它静默漏掉 |
| 16 | `Step(true, "ResizeSwapChain returned without crashing")` | **恒为真的断言。** `Step` 的第一个参数是字面量 `true`，所以即使 `ResizeSwapChain` 的函数体是空的也照样报 ok。而它守着的 resize 是**测试覆盖为零**的操作（同一段还有第二处 `Step(true, ...)`）。修法不是把它改写成一句废话，而是补两条真会失败的判据（resize 后还能用、旧后备缓冲不泄漏） |
| 17 | 注入实验还原源码后**没有重新构建**，接着跑的还是注入版本 | **注入实验有三个必做步骤：注入→构建→跑；还原→构建→再跑一遍确认变绿。** 少了第二步，症状是"新代码看起来有 bug"（实测：`ResizeBuffers failed (hr=0x887A0001)`，查了一轮才发现跑的是注入版本）。与第 13 条同族：那次是 `Copy-Item` 保留时间戳，这次是根本没构建 |
| 18 | 文档里引用的编译器警告码是**凭记忆写的**，实际编译一次发现根本不是那个码 | **引用工具输出时，代码/错误码/原文都必须从真实输出里抄，不能凭印象写。** 写 UE 对应文档时我写了 `warning GBA7F1ABB`，实测是 `triangle.vert.hlsl:46:3: warning: 'push_constant' attribute ignored [-Wignored-attributes]`。危害与第 9 条同型：**一个不存在的错误码，会让下一个人去找一个不存在的问题**，而且他找不到时会怀疑是自己的环境 |
| 19 | 探测"新加的对齐检查生效了吗"，两个后端都报 `refusals=0` —— 但日志里**确实有一条拒绝** | **两条检查的顺序会让前一条掩盖后一条。** `dst_offset=2` 先被"缓冲太小"拦下，对齐检查根本走不到；而日志里有一条拒绝，看起来像对齐检查生效了。修法是给缓冲多留 512 字节。判断"我的检查真的被走过了吗"，不能看**有没有**报错，要看报的是**不是那一条** —— 与第 9 条互为镜像（那条是"不该触发时触发了"） |
| 20 | Vulkan 侧少了"目标缓冲够不够大"这条检查，而 D3D12 侧一直有 | **同一个检查在两个后端上只写了一遍。** 写第二个后端时脑子里想的是"这个 API 的拷贝怎么写"，而不是"上一个后端还检查了什么"；后果是同一段调用代码在一个后端被拒绝、在另一个后端上**往缓冲外写**。查法：把两个后端的同名函数并排读，**逐个检查**对一遍，而不是只对形状 |
| 21 | 两处注释声称"这里已经校验过"，而那个检查**不存在**（一处骗了另一边，一处骗了自己） | **一句"这里已经校验过"，比没有注释更坏** —— 它不产生信息，只**终止怀疑**。实测两处：Vulkan 的 `CopyBuffer` 注释写"与 D3D12 侧同一个判断"，而 D3D12 侧没有那个判断；D3D12 的 `SetPushConstants` 注释写"这里再兜一次底"，而代码是 `size / 4` **静默截断**。与第 10 条同族（都是让本该发生的检查没有发生），区别是**注释不会失败** —— 所以凡"某处已检查"这类断言，要么给出位置，要么当它不存在 |
| 22 | 我往**明确要求 ASCII** 的验收脚本里加了一句中文注释，非 ASCII 字节 12 → 33 | **规矩就写在被违反的那个文件头部，而违反它的人当时正在改那个文件。** 该文件头写着"Windows PowerShell 5.1 会把无 BOM 的文件按 ANSI 读，非 ASCII 注释可能吞掉下一行"。这次侥幸解析通过、运行通过 —— 但"这次没炸"不是理由。自查手段：`([System.IO.File]::ReadAllBytes($p) \| ? { $_ -gt 127 }).Count`，改完必须回到 12 |

共同规律：**检查本身也需要被验证。** 具体做法就是「注入一次已知违规，确认它真的失败」。

第 9 条与前八条的**方向相反**，值得单独记一笔：前八条是"检查该失败时没失败"，
第 9 条是"检查不该触发时触发了"。两者都是检查失效，但因为第 9 条的表现
是**日志里多了一行**而不是少了一行，它不会让人产生"这里可能没在检查"的怀疑 ——
只会让人觉得"这个后端很吵"。它靠"每次运行都出现"这一点被发现。

> **一条必然触发的检查，和一条永远不触发的检查一样没有价值。**

第 10 条又是另一种形态，而且它的教训最难接受，因为它不是工具的错：
前九条都是**检查写得不对**，第 10 条是**检查完全正确，而调用它的人把输出扔了**。

它值得单独一条，因为它推翻了"有检查就安全"这个默认假设：

> **一条被过滤掉的警告，与一条不存在的警告，后果完全一样。**
> 判断方法是问：这条检查的结论，需要我**主动去看**才能得到吗？
> 如果需要，那它就不是检查，是日志。

对应的修法不是"以后记得看警告"（那是一条靠自觉的纪律，而自觉会失效），
而是把那几个警告在 CMake 里**升成错误**：

```cmake
target_compile_options(${TARGET_NAME} PRIVATE
    "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/we4473;/we4474;/we4477;/we4313>")
```

为什么只挑这一族、而不干脆开 `/WX`：这几个是**格式化字符串**的警告，
它们没有误报 —— 每一条都指向一个运行时会崩或会打印垃圾的真实 bug。
而 `/WX` 会在引入第三方头或换编译器版本时把整个项目卡住，代价大于收益。

**这条修改本身也做了可证伪性验证**：把那个错误的 `fprintf` 放回去，
构建立刻以 `error C4477` 失败。
> 判据是：问这条检查在**正确的代码**上会不会触发。会，它就还不是检查。

第 6、7 条值得单独说一句，因为它们的形态和前五条不同：前五条是
「检查根本没生效」，这两条是**检查生效了但选择继续走错误路径**。
后者更隐蔽 —— 日志里明明有那条警告，看起来"有保护"。判断标准很简单：

> **一条只打印、不改变控制流的检查，等于没检查。**

第 8 条是最隐蔽的一类，因为它**不是检查写错了，而是检查的性质不匹配**：

> **判据必须携带"被验证的性质"的信息。**
> 如果故障与正常两种情况产生同一个可观测量，那个可观测量就不是判据。

具体到这一例：`geometry=56644 px` 这个数字无法区分"顶点数据来自 CPU"
与"顶点全是零"，所以它对上传路径**完全没有鉴别力**。
补上的对照实验是「同样上传一段全零顶点，渲染结果必须与真立方体不同」——
它把"数据内容"变成了可观测量。

一个自检方法：**问这条判据在故障存在时会不会取到不同的值。**
答不上来就说明它不是判据，只是一个人数。

第 11 条是第 8 条的近亲，但更隐蔽：第 8 条是**判据没有鉴别力**，
第 11 条是**判据看起来有鉴别力，实际上在拿一个值和自己比**。

这层的区别值得说清楚。第 8 条的判据（像素数）与故障无关，
一眼能看出"它凭什么能区分"这个问题。第 11 条长得很像一次正经的
往返校验 —— 写进去、读回来、比一比 —— 而问题在于**读回来的那个值
就是写进去的那个值本身**，中间没有经过任何独立的东西。
所以它对"转换函数写错了"这一类故障的鉴别力恰好是零。

> **只有往返回到了一个不由被测函数产生的值时，它才携带信息。**

自检方法：**问这个往返的两端，是不是由同一条代码路径产生的。**
是，那它只能证明"这条路径是确定的"，不能证明"它对"。

第 12 条和第 8 条那族（第八批的"按断言原文匹配"）同源，但方向相反：
那次是"改写措辞导致检查**失效**"，这次是"检查**吃到了自己的影子**"。
共同点是两者都在**匹配自然语言** —— 而自然语言会被改写，也会被复述。

> **检查要匹配 token，不要匹配句子。**
> 而 token 只能出现在失败路径上，任何说明它的地方都不许写它。

第 13 条是唯一一条**不属于"检查写得不对"**的，
它属于"我不知道自己跑的是哪份代码"：

> **一次实验的可信度，取决于跑的是不是我以为的那份代码。**

它对注入实验尤其致命，因为注入实验的**全部价值**就在于"改动确实生效了"。
`Copy-Item` 默认保留时间戳，于是"还原源码"这一步在文件系统上成功了、
在构建系统上却没发生。表现是：源码里 `grep` 不到任何注入痕迹，
而跑出来的失败像是新代码的 bug —— 会让人去查一段根本没在运行的代码。

修法很小（还原后 `touch` 再构建），但要记住的是那条一般化的规则。
