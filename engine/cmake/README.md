# RHI 抽象边界检查（engine/cmake/check_rhi_boundary.ps1）

脚本有**两层**，规则强度不同，因为职责不同。

## 第一层：公共层（`-Layer renderer`，默认）

### 规则

`function/render/rhi/` 下的公共文件（**不含** `d3d12/` 与 `vulkan/` 子目录）
以及 `function/render/renderer/` 下的任何文件，必须满足：

* 不出现 `ID3D12*` / `D3D12_*` / `IDXGI*` / `DXGI_*`
* 不出现 `Vk*` / `VK_*`
* 不 include `d3d12.h` / `dxgi.h` / `vulkan.h` / `d3d12sdklayers.h`

违规 → 构建失败。挂在 `DaedalusRHIBoundaryCheck` 目标上（`ALL` 目标，且是
`DaedalusRuntime` 的依赖）。

### 为什么要有这条检查

本项目的设计策略是「**抽象边界现在定死，抽象机制最后再定**」
（见 `rendering-pipeline-design.md` 第 0 节）。这个策略成立的前提是
边界真的守得住。靠自觉守不住 —— 写 D3D12 代码时顺手加一个
`ID3D12Resource*` 参数太自然了。

把它变成构建期失败，边界才从「约定」变成「事实」。这是整个设计里
唯一一条不依赖判断力、只依赖机械规则的约束。

## 第二层：探针层（`-Layer probe`）

### 规则

`function/render/probe/` 下的文件**可以**命名后端容器类型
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

## 验证记录

2026-09 实测：

| 检查 | 正常状态 | 注入违规后 |
|---|---|---|
| 公共层 | `[boundary] OK: 7 public-layer file(s) checked`，退出码 0 | 在 `rhi/rhi.cpp` 插入 `static ID3D12Device* g_x` → `FAILED` + 行号，退出码 1，构建中断 |
| 探针层 | `[boundary] OK (probe layer): 7 file(s) checked`，退出码 0 | 在 `probe/swapchain_probe.cpp` 插入 `ID3D12Device* raw; raw->CreateCommittedResource(...)` → `FAILED` + 指出变量声明行，退出码 1，构建中断 |
| load/store 语义 | `readback 9/9 samples match`，退出码 0 | 注释掉 `SetRenderTargets` 里的 `ClearRenderTargetView` → `readback 0/9 samples match` + 读到全零，退出码 1；**同时 triangle 与 cube 探针也一起失败** |
| pass 约束 | 3 条拒绝信息（清屏 / 清深度 / 拷贝） | 去掉任一守卫 → 该条拒绝信息消失，验收脚本计数检查失败 |
| `before` 状态校验 | `transition REJECTED ... caller says before=CopyDst` | 改回「警告后照样发屏障」→ 探针后续的 `current_state` 断言失败（状态被错误地改成了 `ShaderResource`） |
| staging 上传 | `staging control: real VB vs zero VB -- 92226 of 921600 bytes differ` | 跳过 `UploadBufferInitialData` 里的 memcpy → `0 of 921600 bytes differ` + FAILED |
| 纹理上传 + 采样 | `center pixel: A=(b=240 g=30 r=90 a=255) expected=(...)` 两两相等 | 上传时用紧凑行距代替对齐后的 `row_pitch` → 两张纹理都采样到 `(0,0,0,0)`，三条断言全 FAILED |
| 状态转换自检（两个后端） | `mismatched_before=0  first_use_after_acquire=3`(Vulkan) / `=0`(D3D12)，退出码 0 | 注入三次，每次只打掉一条断言：① 删掉「首次 acquire」排除 → Vulkan 变 `mismatched_before=3`，**第 1 条失败、退出码 1**；② `GetTransitionStats` 全返回 0 → **`total` 那条失败**；③ 只把 `mismatched_before` 归零 → **前两条都通过，只有"故意写错必须被发现"那条失败** |

**这几条「注入违规验证」不是走过场。** 探针层的第一次实现就是在这步被抓出无效的 ——
它当时会永远报 OK。**一条没被验证过会失败的检查，不能算检查。**

第 3 行那次注入还顺带证明了一件更有价值的事：把清屏从 `SetRenderTargets`
里去掉后，**原先依赖独立 `ClearRenderTarget` / `ClearDepth` 的 triangle 与
cube 探针也一起失败** —— 这说明这次接口重构与旧行为在语义上等价，
而不只是"新代码自己测试自己"。

## 相关的同类坑清单

这个项目里已经出现过十次「检查在骗人」，值得放在一起看：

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
