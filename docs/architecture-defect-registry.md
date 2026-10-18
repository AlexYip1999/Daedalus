# 架构缺陷登记表（2026-10 审计）

> **这份文档是"引擎还有哪些已知缺陷"的唯一真源。**
>
> 起因：`--scene` 四组合像素签名逐字节相同、12 个探针全绿，但
> **Vulkan + Threaded 观察到一次间歇性失败**。为了判断"是引擎的问题
> 还是测试台的问题"，做了一轮**四维独立审计**：
>
> | 维度 | 负责人 | 方法 |
> |---|---|---|
> | A 分层与依赖方向 | `audit-layering`（独立） | 全量 include 边 + 实跑边界检查 |
> | B 所有权与生命周期 | `audit-ownership`（独立） | 池的两侧、句柄窗口、关停顺序 |
> | C 线程模型 vs 设计文档 | `audit-threading`（独立） | 逐条对照 §3.4/§3.5/§3.6 + 机器取证 |
> | D RHI 公共接口一致性 | Lead（本人） | 接口面 + 字段是否被两个后端读 |
>
> **每条结论都要求"文件:行号 + 症状"**，并**必须同时列出查过确认干净的项**
> —— 因为"没发现"与"没查"是两件事。三份完整报告在各自的最终回复里；
> 本文只保留**可执行的部分**（缺陷）与**可信度标签**。

---

## 0. 验证纪律（本文所有条目都按这套走）

这套纪律不是本文发明的，是本项目已经用过的，这里只是把它写成清单：

| 规则 | 出处／理由 |
|---|---|
| **每条修复必须有可证伪的判据** | "一条从不失败的检查不是检查"。修完要能**注入**回去并看到它失败 |
| **判据优先"精确值"** | 别用 `< half`，用 `== 0`。弱断言放过了 18404 个黑像素 |
| **注入必须只有一个指纹** | 一次注入触发两条不相干的报错，就无法归因 |
| **确定性地错比随机地错更危险** | 随机错会被发现；恒定错会被当成"正常" |
| **不得改变既有基线** | `--scene` 四组合 `43699/877901/0/6`、acceptance、selftest **16 条**、边界检查 `28+14`（2026-10-17：探针层 13→14 因 `probe/result_line.hpp`；公共层 27→28 因 `rhi/diagnostics.hpp`） |
| **注释不是证据** | 本文有 15 条"注释与代码不符"。看代码，不看注释声称什么 |
| **测不出来就说测不出来** | 有的修复（如 D01）**无法**用探针证伪 —— 那就写清它是结构性保证 |
| **脚本化结构编辑之后，`git diff` 是必做步骤** | 本轮在**同一个坑里摔了两次**（见下一节）。两次的代价都是真实的挂起，而两次在编译期**完全静默** |

### 测试台的陷阱（本轮踩过，务必记住）

| 陷阱 | 症状 | 正确做法 |
|---|---|---|
| `cmd.exe /c ... > NUL 2> file` **在进程争用（崩溃/被杀的残留）时** | 打印 `No process is on the other end of the pipe 0xE9`，`$LASTEXITCODE` 变非 0 → **24/24 全"失败"** | 先确认没有残留进程，再重跑 |
| `Start-Process` + 重定向 | 25/25 "失败"（含 4 次假挂起） | 用直接调用 `& exe args` 并读 `$LASTEXITCODE` |
| **`Start-Job` + `Wait-Job`** | **假空白**：作业"完成"但输出为空，而同一个探针直接跑是好的（本轮两次） | 同上 —— 用直接调用，或 `cmd.exe /c ... > file 2>&1` 后读文件 |
| 杀系统进程（`cmd`/`conhost`） | 之后所有 exe 报 `0xC0000142 = STATUS_DLL_INIT_FAILED` | **永远不要杀系统进程** |
| `Get-Content` 读 UTF-8 中文 | 变乱码（PowerShell 5.1 按 ANSI 读） | 用 `read` 工具或 `git grep` |
| `Get-Content` 代 `read` 看行号 | 行号会偏 | 用 `read` 工具 |
| **只信"没有匹配"就下结论** | 本轮我用一个**写错的正则**搜日志，没匹配上，于是断言"日志里一条 resize 证据都没有" —— **而四行都在**（真实文本里有空格，我的模式要求 `)` 紧邻 `(`） | **先搜一个必然存在的子串验证模式本身**，再搜目标 |

> **2026-10-07 更正上面第一条。** 原文把 `cmd.exe /c ... > NUL 2> file` 说成
> 无条件不可靠 —— **那个概括过宽了**：本轮我用它跑了十几次验收与压测，
> 每次都正常（验收脚本自己也用它）。它出事的前提是"**有残留的崩溃进程**"，
> 而当时正是那个前提。所以正确的做法不是"永远别用它"，而是
> **先清掉残留进程**。一条过宽的纪律会让人在它其实有效的场合绕路。

> **本轮结论：`0xCFFFFFFF` 未复现、未定论。** 本机 WER 对 0x… 崩溃从不漏记，
> 而**没有任何 0xCFFFFFFF 记录**；同一工作时段内有 **3 次 AppHangB1**（挂起
> 被外部终止）。倾向"挂起 → 被杀"，但**证据不足以定论**。
>
> **2026-10-07 更新：第一次直接观测到挂起的成因，上面那条倾向得到了支持。**
>
> 抓到一个"卡住"的探针进程，它的窗口标题是：
>
>     [Microsoft Visual C++ Runtime Library]
>
> 而同一进程的日志里紧邻的是：
>
>     Assertion failed: window != NULL, file glfw/src/window.c, line 503
>
> **`glfwCreateWindow` 失败时 GLFW 会弹出一个阻塞的模态断言框。** 于是进程
> 0 CPU、不产出任何输出、外部看起来就是死锁 —— 而它其实是**在等一个
> 没人会点的按钮**。
>
> 这条观测对定论很重要，因为它给出了一个此前只被猜到的机理：
> **"挂起 → 被外部终止"**。而 AppHangB1 那三次记录与它一致。
>
> **但它只解释"挂起"，不解释 `0xCFFFFFFF` 本身。** 那个值仍然没有 WER 记录，
> 而且它只在 `threaded + Vulkan` 组合出现过。**仍然未定论。**

### 脚本化结构编辑 —— 我在同一个坑里摔了两次

两次都是"用字符串替换改文件、**替换后不看 diff**"。两次都在编译期静默。

| # | 操作 | 我造成的 | 症状 | 代价 |
|---|---|---|---|---|
| ① | 用 `IndexOf`/`Remove`/`WriteAllText` 删 `CMakeLists.txt` 的注释块，`IndexOf` 返回 `-1` | **把 21 KB 的文件写成 0 字节** | 配置期报错 | 已用 `git checkout --` 恢复，改用锚定的 `edit` 重做 |
| ② | 用脚本替换 `SceneContext::StartSystems()` 里的一段注释 | **`window_system->Initialize(window_info);` 连同前两个字符被吞进 `//`** | `native_window is null` → `glfwCreateWindow` 返回 NULL → **GLFW 弹出阻塞的断言对话框** → 看起来"卡死" | 整轮验收停住；而**我是为了修"卡死"才做的这次替换** |

② 的形态值得记住，因为它**没有任何编译期信号**：

```cpp
// 不是改进，只是让症状更响。    window_system->Initialize(window_info);
```

那是一行**合法的 C++**（一行注释），所以编译器只说"没事"。
而它的运行期症状是"窗口不存在"，再往下的表现是"GLFW 弹框卡住"——
**从"少了一次函数调用"到"整轮测试卡死"，中间隔了三层，
而每一层看起来都像别的问题。**

**可操作的三条：**

1. **结构编辑用锚定替换，不用偏移。** 前者要么匹配要么报错；后者算错了会
   静默毁掉文件。（`edit` 工具 + 唯一的锚点字符串）
2. **替换之后 `git diff` 那一段是必做步骤**，而不是"有空再看"。两次事故都
   能在 diff 里一眼看出来。
3. **改完先单独跑一次，再跑全套。** ② 如果当时单独跑一次 `--scene`，
   会在 10 秒内看到 `exit=3`；而我先去跑了全套验收，于是一个**确定性
   的错误**被当成"间歇性死锁"去查，浪费了一轮。

> **这两条与第 31 行"确定性地错比随机地错更危险"是同一件事的两面** ——
> ② 是一个确定性错误，而我把它当成随机问题去查。

---

## 1. 缺陷清单

**状态**：`已修` / `待修` / `已定案` / `待决策`
**证据**：`实证`（有代码行号 + 推演链）/ `推断`（有依据但未实测）/ `机器取证`

### P0 —— 崩溃、挂起、确定性终止

| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D01** | 拆毁时主线程在**停线程之前**拆 Renderer | `scene/scene_context.cpp:287`（原文） | 渲染线程可能在 `EndPass` 里索引 `m_pending`，主线程 `shrink_to_fit()` 释放它正在读的数组 = UAF；32 次设备销毁打在归属渲染线程的设备上 | 实证（三条独立证据链命中） | ✅ **已修** `0245b1c` |
| **D02** | `ReturnAllCredits()` 裸读写信用标志 | `runtime/frame/frame_packet.cpp`（第 21 轮由 `render/renderer/` 提层；原 `:143`，行号已漂） | 与持锁的 `TakeReadyLocked` 竞争 → 两侧同时读到 `true` → 信用 2→3 → **生产者覆盖消费者正在读的那块**（正是这套机制要防的事） | 实证 | ✅ **已修** `0245b1c`（改为持锁）；**✅ 2026-10-17 已整体删除信用机制（P1a）**：`CountedSemaphore` / `ReturnAllCredits` / `AvailableSlotCredits` / `PRODUCER BLOCKING` / 假不变式全部移除（约 −200 行），该竞态面不复存在 |
| **D03** | ~~D3D12 退役队列帧外销毁提前一帧收割~~ | `d3d12_device.cpp` 入队 `m_frame_index` / `BeginFrame` 收割 | ~~FIF=2 时少等整整一帧 GPU 工作~~ | **误报**（见下） | ❌ **误报**，不改行为（但留下显式不变量） |
| **D04** | `SetRenderMode` 允许运行期切换 | `engine_render_context.cpp:550` | I→T：没线程被启动 → 第 3 帧卡在**无超时**的 `Acquire()` → **永久挂起**；T→I：归属断言拒 → `GetCommandList()` 返 nullptr → 空指针解引用 | 实证 | ✅ **已修** `0245b1c` |
| **D05** | `RenderOnce` 不检查 `GetCommandList()` | `engine_render_context.cpp:687`（原文） | 四条合法 nullptr 路径 + 直接 `Begin()` → Debug 访问违例，而"设备丢失"本该有可读诊断 | 实证 | ✅ **已修** `0245b1c` |
| **D06** | `~EngineRenderContext` **不停线程** | `engine_render_context.cpp:11` | Threaded 下忘调 `Shutdown()` → joinable `std::thread` 析构 → **`std::terminate`（确定性）**；且成员声明顺序让渲染线程在 `m_readback_*` 析构后仍经回调读写它 = UAF | 实证 | ✅ **已修**（用例 8，证伪得 **exit=3 = terminate**） |
| **D07** | Threaded `Initialize` 超时 → **整个设备泄漏** | `engine_render_context.cpp` 三条失败路径 | 超时置 `m_initialized=false`，但线程**把 setup 做成功了** → `Shutdown()` 整体空转 → 设备/交换链/深度**永不销毁**。且两处"还活着吗"判据相反（`GetDevice()!=nullptr` vs `m_initialized`） | 实证 | ✅ **已修**（守卫改为看**资源**；三条失败路径收敛到 `AbortThreadedSetup`） |

### P1 —— 泄漏、契约被绕过、覆盖缺口

| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D08** | 内容侧 RHI 资源**没有销毁者** | `scene/scene_context.cpp`（全文**零个** `Destroy`） | shader/layout/PSO/CB/BindGroup/readback 全靠设备析构兜底；D3D12 在 `m_device.Reset()` **之后**才 Release。另：`ReportLiveObjects` 在池析构**之前**跑 → 永远报存活对象，**无法区分"漏了"与"依赖兜底"** | 实证（+ 是否崩=推断） | ✅ **已修** `17cfd59`（`teardown` 回调；**第一次实现被实测否掉** —— 见下） |
| **D09** | 归属契约被**静默绕过** | 守卫只覆盖 4 个帧/命令列表入口 + 16 个录制操作 | `Destroy*/DestroySwapChain/MapBuffer/UnmapBuffer/WaitIdle` **两边都没检查** —— 恰好是 T5 后主线程执行的那些 | 实证 | ✅ **已修**（**分两步**：先加 `SuspendRenderThread` 让主线程能取独占，再对称加守卫；`--affinity-probe` 两侧都踩） |
| **D10** | `scene/`、`resource/` **不在任何边界检查里** | `check_rhi_boundary.ps1` | 35 个受检文件里没有那 4 个 → 在 `scene_context.cpp` 里写 `ID3D12Device*`，**两个检查目标都绿** | 实证（实跑确认） | ✅ **已修** `fba6478`（23→27 文件；注入真实代码后 FAILED） |
| **D11** | `Daedalus_RHI_HAS_D3D12` 是**死宏**；平台与构建配置混用 | `rhi.cpp`、`device.hpp:263` | 宏在 C++ 里**零引用** → "看起来有开关、实际没有"。三处（注册/声明/`EnumerateD3D12Adapters`）读的是平台宏，而定义侧不受保护 | 实证 | ✅ **已修**（三处收敛到同一个宏；平台维度收敛到 CMake。**但"关掉 D3D12"仍不可用 —— 见 D20**） |
| **D12** | `m_shutdown_done` 在 `Initialize` 里**不清零** | `renderer.cpp:43` | `Initialize → Shutdown → Initialize → Shutdown` 时第二次 `Shutdown()` 立刻返回 → `DestroyAll` 永不执行 → 静默泄漏 | 实证 | ✅ **已修**（并拒绝重入，见 D13） |
| **D13** | `Initialize` 可重入且**无守卫** | `engine_render_context.cpp:111` / `renderer.cpp:43` | 第二次覆盖 `m_device` → 第一代全部泄漏。**证伪时发现更硬的证据**：D3D12 当场报 `CreateSwapChainForHwnd failed (hr=0x80070005 = E_ACCESSDENIED)` —— 重入在今天就坏，且两个后端表现不同 | 实证 | ✅ **已修**（用例 9） |
| **D14** | 材质持有的句柄**无活性校验**，也无可用 API | `material.hpp:81-98`；`device.hpp:136-137` 只有 `GetBufferInfo/GetTextureInfo` | 内容层销毁 PSO 后材质照旧解析成功 → 每帧打印 "invalid handle" 并返回 → 该次绘制**穿着上一次绑定的 PSO** 执行（D3D12 不报错），且 `pipeline_switches` 变成**幻影切换** | 实证 | **降级为"潜伏"**（见下） |

### P1（续）—— 构建配置与 D3D12 重建路径

| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D22** | `ResizeSwapChain` 建出的后备缓冲**永不设 `info.format`** | `d3d12_swapchain.cpp` 的 `ResizeSwapChain` 条目创建处 | 条目 `format` 恒为 0 → `QueryTextureCopyRequirements` 算不出 row pitch → **回读缓冲 size=0**、`CreateBuffer` 拒绝。报错指向"纹理格式 0"与"缓冲大小"，与真因（resize 少填字段）完全脱节 | 实证（实现 D15 判据时当场撞到） | ✅ **已修**（补齐 `depth/mip_levels/array_size/format` 四项；Vulkan 侧本来就对） |
| **D23** | `has_geometry` 用**绝对像素数** `> 20000` | `render/probe/scene.cpp` | 分辨率一变就恒假：1280x720 时 43699（通过），800x450 时 17070（**假失败**），而两者覆盖率都是 **4.74%** —— 完全成比例 | 实证 | ✅ **已修**（改为 ≥1% 且带地板值） |


| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D21** | 材质引用的 GPU 句柄**没有活性校验 API** | `device.hpp:136-137`：只有 `GetBufferInfo/GetTextureInfo`，没有 `GetPipelineInfo/GetLayoutInfo/GetBindGroupInfo` | 无法回答"这条 PSO 还活着吗"，所以 `BindMaterial` 只能校验**材质登记项**（它已经做了），无法校验材质**引用的**三个句柄。今天的顺序（D08 之后：先摘材质再销毁被引用者）使这个状态不可达 —— 但那是**顺序**保证的，不是**类型**保证的 | 实证 | **待决策**（公共接口新增） |
| **D20** | **无法关掉一个后端** | `runtime/CMakeLists.txt` 的 GLOB | ~~编不过~~ → **实测出的是另一个错**：`d3d12_device.cpp` 的**定义**找不到被守卫的**声明**（`RegisterD3D12` / `EnumerateD3D12Adapters`）。所以"Vulkan 单独成立"（M5 的实验）无法验证 | 实证（第二个 build 目录） | ✅ **已修** `0cdcae7`（GLOB 处排除整个后端目录 + `option` + 宏改 PUBLIC） |

### P2 —— 无主责任、职责倒置、文档与代码不符

| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D15** | **resize 是"无主责任"** | `Resize` 零调用者；`GetWindowSize()` 返回初始化值；GLFW 无尺寸查询/回调；窗口却 `GLFW_RESIZABLE=true` | Vulkan：resize 后 acquire 返 OUT_OF_DATE → `Present()` early-return → **画面冻结**。M2 的验收是**绕过这一层**做的 | 实证 | ✅ **已修**（四组合可验；**过程中又挖出 D22**） |
| **D16** | 窗口的**创建/拥有/驱动**职责倒置 | 旧 `context/engine_context.hpp:81` 的 public `window_system` 成员已删除；`Engine` 负责创建/拥有/销毁窗口，内容只收 `void* native_window` + 实际尺寸 | 宿主开窗、内容消费；纯逻辑程序也能通过 `Engine::Initialize`（`StartSystems` 默认空实现） | 实证 | ✅ **已修（P5b）**：`Engine` 拥有 `WindowSystem`/`InputSystem`；`frame/engine_runtime_context.hpp` 不含窗口对象；循环边界收进 `Engine::Tick` |
| **D17** | `render/scene/` 直接依赖平台**具体实现** `GlfwWindow` | 旧 `scene_context.cpp` include 了 `glfw_window.hpp`/`window_system.hpp` | 内容的生命周期触发进程级 `glfwInit/Terminate`；无窗口/离屏路径被封死 | 实证 | ✅ **已修（P5b）**：scene 不再 include 任何窗口头；layering 的 `scene -> host` 边消失（allowlist 清零） |
| **D18** | 3 处**注释与代码不符**，其中两条在教错误规则 | `d3d12_resources.cpp`（"每个 Destroy* 都走同一条路"，实际 8 个里 4 个不是）；`engine_render_context.cpp`（"线程体里会检查它"，实际从不读）；`engine_render_context.hpp`（声称 include 了 window，实际没有，且教"检查器抓不到就允许"） | 一条把**特例说成通则**的注释会教出错误的新代码；一条在教"检查器抓不到就允许" | 实证 | ✅ **已修**（三处都改成"原文 + 为什么错 + 真实情况"） |
| **D19** | `--scene` 的**所有内容都写死在代码里** | 旧 `scene_context.cpp` 布局/颜色/运动全部硬编码 | 想改内容要改几何并重编译 | 实证 | ✅ **已修（P4a/P4b）**：glTF 2.0 最小子集加载器 + `--scene-gltf <path>`；默认仍硬编码（D19 原话） |

---

## 2. 待决策（公共接口形状 —— 由用户决定，不单方面改）

| ID | 需要决定什么 | 选项 |
|---|---|---|
| ~~D16/D17~~ | ~~窗口归谁拥有~~ | **✅ 已解决（P5b，甲方案）**：`Engine` 拥有 `WindowSystem`/`InputSystem`，内容只收 native handle + 实际尺寸 + 输入快照 |
| ~~D09~~ | ~~归属守卫要不要扩到 `Destroy*/MapBuffer/WaitIdle`~~ | **✅ 已解决（历史行）**：先加 `SuspendRenderThread` 取独占、再对称加守卫，见正文"D09 的解法"节 |
| ~~D03~~ | ~~退役队列的语义~~ | **✅ 已定案：误报，不改行为**（见 §1 D03；本行保留为历史） |
| **D14/D21** | 材质/资源句柄校验 | **甲**：给 `Pipeline/BindGroup` 加 `GetPsoInfo` 类查询（= D21）／ **乙**：只标"持有者负责保活"（D14 当前降级为潜伏） |

---

## 3. 查过并确认**干净**的项（"没发现" ≠ "没查"）

**这一节和缺陷清单同样重要**：下次有人怀疑这些地方，不必从零再查一遍。

### 分层（审计 A，11 项）
反向依赖**零**（全量 include 边逐条判方向，有向图无环）；`renderer/` 不依赖平台层（15 个文件，平台耦合只有刻意的 `void* native_window`）；`d3d12 ↔ vulkan` **零互相依赖**；`core/` 不依赖 `render/`（且 `thread_affinity.hpp` 里无任何 RHI 类型，否则会成环）；`context/` 不认识渲染；app/test 只向下 include；`resource/` 位置自洽；公共层零后端泄漏（实跑 23 + 12）；`device.hpp` 里"提后端名字"是设计内的注册方向。

### 所有权（审计 B，14 项）
`ResourcePool` 世代语义正确（不双重释放、不静默复用槽位）；`DestroyAll` 迭代安全；`Create` 失败清理完整；句柄**先失效、GPU 侧后释放**；`Renderer::Shutdown` 幂等；`EngineRenderContext::Shutdown` **自身顺序正确**；Threaded 收尾动作安全；池在两种模式下都只被设备所有者线程访问；RHI 绑定点对失效句柄**拒绝并跳过**；回读尺寸两后端都校验（**证伪**了"越界写"假设）；pass 内缓存无跨 pass 残留；`MaterialDesc` 顺序要求被遵守；Vulkan 设备析构兜底清单完整。

### 线程（审计 C，14 项）
§3.6 启动顺序**八步逐条一致**（含"就绪栅栏成功与失败都报"）；`WaitForRenderedFrames` 实现正确（等"跑完 `RenderOnce`"而非"取走"）；四个跨线程成员由 `m_ready_mutex`+condvar 正确同步；`ResourcePool::ForEachAlive` 遍历中销毁安全；重复销毁被世代检查挡住；`FramePacket` 的 POD 性质成立；双缓冲背压语义自洽（**在没有外部 `ReturnAllCredits` 时**）；三个线程原语本身无缺陷（问题在**谁调用**）；两后端归属检查**逐条对称**；`GetFrameContext()` 未同步但**零调用者**；两种模式共用同一段 `RenderOnce`；渲染循环不再自旋。

---

## 4. 进度与批次

| 批次 | 内容 | 状态 |
|---|---|---|
| **第 0 批** | 本文（框架）+ 冻结基线 | ✅ 完成 |
| **第 1 批** | D01–D05（四条 P0 + 判空） | ✅ **完成** `0245b1c`，含用例 7 与证伪 |
| **第 2 批** | D06、D07、D12、D13（生命周期与重入） | ✅ **完成**（用例 8、9；D06 证伪得 exit=3 terminate） |
| **第 3 批** | D14（句柄校验） | **潜伏（见 D21）** —— 当前流程不可达，未修；不是"已修" |
| **第 4 批** | D03、D08、D09、D10、D11（后端与契约） | D03 **已定案（误报，不改行为）**；D08 ✅ / D09 ✅ **完成（两步）** / D10 ✅ / D11 ✅（D09 解法见正文"D09 的解法"节） |
| **第 5 批** | D15 ✅、D18 ✅（无主责任 + 注释） | ✅ 完成 |
| ~~待决策~~ | ~~D16、D17（窗口归属）~~ | **✅ 已解决（P5b）** |

**每一批的完成定义**：全部探针 + 四组合签名不变 + acceptance + selftest 全绿 +
**本批每条新增判据都做过分证伪**（注入 → 必须失败 → 恢复 → 必须通过）。

---

## 5. 本文自己不记录的东西

- **"下一步做什么"** → `roadmap.md`（本文只记缺陷，不记排期）
- **功能设计决策** → `rendering-pipeline-design.md` / `renderer-layer-proposal.md`
- **材质抽象的上层判据** → `material-abstraction-layers.md`
- **线程设计** → `render-thread-design.md`
- **修复的方法论**（怎么注入、怎么选判据）→ `engine/cmake/README.md` 的"检查在骗人"清单

> 本文与它们是**交叉引用**关系，不是替代 —— 复述就是再造一份真相。

### D14 为什么降级为"潜伏"

审计报的是"内容层销毁 PSO 后材质照旧解析成功"。修 D08 时逐条核实，
结论是**两个前提都不成立**：

1. `Renderer::EmitDraw` **已经**校验材质句柄本身：`BindMaterial` 返回
   nullptr 时打印 `stale material handle` 并**跳过该次绘制**。
2. D08 的修法（`17cfd59`）让 teardown **先摘材质登记项、再销毁
   PSO / 布局 / BindGroup** —— 所以"活着的材质引用已销毁的 PSO"
   这个状态**在当前流程里不可达**。

剩下的是**顺序保证**而不是**类型保证**：只要有人按别的顺序销毁，
症状立刻回来。而把它变成类型保证需要 `GetPipelineInfo` 一类查询 ——
那是公共接口新增，登记为 D21，归接口所有者决定。

**不把它标成"已修"**：它没有被修，只是当前不可达。两者是不同的状态。

### D15 的判据与它的**一处覆盖缺口**（诚实记下）

判据：验收脚本 0c3 段，四组合各断言四件事 —— resize 被**发现**、
交换链报告**新尺寸**、回读在新尺寸且非空、退出码 0。四组合实测全绿。

**证伪（注入"没有任何一层负责检测"）**：
`HandleWindowResize` 直接 `return false` → `resized` 行从 1 变 **0**、
回读卡在旧尺寸 `1280x720`、而**探针本身仍然 exit 0**。
也就是说只有那四条新断言能抓住它 —— 这正是它们存在的理由。

**覆盖缺口**：探针用的是 `SetWindowSize`（主动改），而它**会更新记账值**
（`m_width/m_height`）—— 所以"`GetWindowSize` 必须实时问平台"这**一半**
没有被断言覆盖。

我试过注入它（让 `GetWindowSize` 返回记账值），结果**照样通过** ——
因为记账值已经被 `SetWindowSize` 更新了。真实拖动时不经过
`SetWindowSize`，只有平台的 framebuffer 尺寸会变，那才是这一半的用处。

**不改这一处的理由**：补上它需要一个"只改平台、不改记账值"的注入点，
而 `WindowSystem` 是抽象类、探针没有替身实现。把它记在这里，
比造一个只为注入而存在的接口便宜。

### 三处过期注释的具体内容（D18，已修）

每一处都按同一个形状改：**原文 + 为什么错 + 真实情况**。
只删不改会让下一个人重复发现它；只改不写原文，会让"为什么当初会这么写"
一起丢掉。

| 位置 | 原文声称 | 实际 |
|---|---|---|
| `d3d12_resources.cpp` | "**每个** Destroy* 都走同一条路"（Release + RetireObject） | 8 个里 **4 个**退役（Buffer/Texture/PipelineLayout/BindGroup），另 4 个立即回收（Sampler/Shader/Pipeline/Fence），且**各自有理由** |
| `engine_render_context.hpp` | "本文件 include 的 `window_system.hpp` 是平台的……所以不破坏检查" | **从来没 include 过它**。而且那条论证本身是错的："检查器抓不到"与"分层允许"是两件事 |
| `engine_render_context.cpp` | `m_initialized = true;  // 线程体里会检查它` | `RenderThreadLoop` **从不读它** —— 而那句话在为"在 `Start()` 之前置位"背书，那个窗口里 `m_device` 还是 nullptr |

**为什么第一条值得认真改**：它把特例说成通则。照着它加一个新的 `Destroy`，
会抄一遍 `RetireObject` —— 对纯 CPU 条目（Sampler/Shader）是白等 F 帧，
对 PSO 那种"提交后不再被引用"的类型是白占退役槽位。
**一条错误的通则注释会持续生产错误的代码**，而它自己的内容看不出错。

**为什么第二条最危险**：它教的规则是"检查器抓不到就允许"。
而 `check_rhi_boundary.ps1` 查的是**后端 token**，从不查层间方向 ——
所以"它没报"与"分层允许"是完全不同的两件事。照它做，
`renderer/` include 平台窗口头**确实两个检查都绿**。

**为什么第三条会误导**：我实现 D13 的重入守卫时先读了它，才不得不
自己去核一遍 —— 而核实的结果与那句话相反。

### D20 实测出的三个错，以及它们各自的教训

修 D20 的过程**实测否掉了三条推理**（包括我自己的两条），所以这一节比结论值钱。

| # | 推理 | 实测结果 |
|---|---|---|
| ① | "关掉 D3D12 会因为找不到 `d3d12.h` 而失败"（D11 时的推理） | **错**。真正的错是 `d3d12_device.cpp` 的定义找不到被守卫的**声明** —— 因果是反的 |
| ② | "替身放在 `create_shader_test.cpp` 的 `#else` 里是免费的" | **错**。D20 之后那个文件**整个不进编译**，`#else` 不存在 → `LNK2019` |
| ③ | "用互补的 `#if !Daedalus_RHI_HAS_D3D12` 在本层定义替身，不可能冲突" | **错**。两个定义同时存在，链接器挑了 obj 里那个 → 默认构建反而报"not built" |
| ④ | （修 ③ 之后）"调用点用 `#if Daedalus_RHI_HAS_D3D12` 就够了" | **错**。那个宏是 **PRIVATE** 的，app 层看不到它 → `#if` 恒假 → 默认构建仍报"not built" |

**四条各自的教训：**

① **推理出的是机制，实测出的是事实。** 我（D11 时）推理的失败机制听起来完全合理，
而真正的失败在另一处。**"大概会这样失败"不能替代"跑一次"。**

②③ **替身的位置要么由构建配置唯一决定，要么干脆不要有第二个定义。**
"内容级守卫"（`#if` 包住文件内容）与"文件级排除"（GLOB 过滤）是两种机制 ——
住在被排除目录里的替身不存在，而互补的 `#if` 会让链接器在 obj 与库之间**猜**。

④ **`#if` 在宏未定义时取 0，所以"没定义"与"定义为 0"在预处理层面无法区分。**
这条错误没有任何编译期提示 —— 它表现为"功能静默失效"。
而修法（宏改 **PUBLIC**）不只是"能让它编过"：
**"这个二进制里有哪些后端"是库的公共属性**，任何使用 RHI 的代码都需要知道，
否则只能在运行期失败之后才发现。

### 实测结果

    configure：-- Daedalus: D3D12 backend is NOT part of this build
                 (PLATFORM_WINDOWS=ON, Daedalus_RHI_BACKEND_D3D12=OFF)
    两个构建：**都通过**（`build/` 与 `build-nod3d12/`）
    无 D3D12 构建运行时：
        [RHI] registered backends (1):        ← 只有 Vulkan
        Vulkan 场景 exit 0，签名 43699/877901/0/6
        —— **与完整构建逐字节相同**
        请求 D3D12 → 干净拒绝：no backend registered for api=D3D12
        --shader-probe → exit 2 并说明原因（不是链接失败）
    默认构建：--shader-probe exit 0（真实现）

### 我在这一轮犯的一个严重操作错误

改 `CMakeLists.txt` 时我用**字符串索引 + `WriteAllText`** 删注释块，
算错偏移（`IndexOf` 返回 -1），**把 21 KB 的文件写成了 0 字节**。
`git checkout --` 恢复了它，然后用**锚定文本的 `edit` 工具**重做。

而且我在写文件**之前**就打印了"已删除" —— 那条输出是假的。

**两条教训**：
* **结构编辑用锚定替换，不用行号或偏移** —— 前者要么匹配要么报错，
  后者错了会静默毁掉文件。（同族的教训 `render-thread-design.md` 里已有一条。）
* **先验证，再宣布。**

### D09 的设计、实测失败，以及真正的阻塞点（2026-10-06）

这一条**没有修完**，而过程本身产出了两份有用的东西：一份分类设计，
一份实测证据。

#### 分类设计（已落地，留在 `core/thread/thread_affinity.hpp`）

D09 的表面诉求是"给 `Destroy*` / `DestroySwapChain` / `MapBuffer` /
`WaitIdle` 补归属守卫"。查调用点后发现**不能无脑补 `RenderOwner`**，
因为关停路径上归属线程**已经退出**：

    630  StopRenderThread()          ← 归属线程在这里退出
    671  m_device->DestroySwapChain(...)   ← 主线程
    672  RHI::Device::Destroy(m_device)    ← 主线程

而这两步**必须在停线程之后**（线程还活着时销毁设备资源，Vulkan 侧没有
退役队列兜底 —— 那是 UAF）。所以正确判据是**两选一**。于是加了新的
`ThreadAffinity` 档：

    Any                   纯读 / 无状态
    RenderOwner           帧内与录制入口（已有 4 处 + 16 个录制操作）
    RenderOwnerOrStopped  Destroy* / DestroySwapChain / MapBuffer /
                          UnmapBuffer / WaitIdle

配套加了 `CheckThreadAffinity(..., bool render_stopped, ...)` 与第二个宏
`DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED`（不改已有 4 个调用点）。

#### 实测失败：threaded 下 5 条**真**误报 —— 而它们指出的是真缺陷

按上面的分类给两个后端共 31 处入口加了守卫，实测结果：

    --scene                      MISUSE=0   ✅
    --scene --backend vulkan     MISUSE=0   ✅
    --scene --render-mode threaded           MISUSE=5   ❌
    --scene --render-mode threaded --backend vulkan  MISUSE=5   ❌

那 5 条是 `WaitIdle`（×2）、`MapBuffer`、`Destroy(Texture)`、`DestroySwapChain`，
全部是"主线程 1 vs 设备归属线程 2"。

**根因不是守卫错了，是它揭示了一个真缺陷**：threaded 下
`SceneContext::ReadBackLastFrame()` 跑在**主线程**，而渲染线程**仍在跑**——

    主线程：  WaitForRenderedFrames() → WaitIdle() → MapBuffer(readback) → Unmap()
    渲染线程：同时继续消费帧、继续写回读缓冲

`WaitForRenderedFrames` 只保证"第 N 帧画完了"，**不保证渲染线程停下来了**。
而渲染线程本身也会销毁并重建那个回读缓冲（resize 路径的
`CreateReadback`）。所以主线程在映射一块**可能正在被销毁重建**的缓冲 ——
这是真实的并发缺陷，与 D01 同一族。

#### 为什么没有在这一轮修它

修法只有一条：**给主线程一个"取得独占"的手段** —— 让它能把渲染线程
停在帧边界、做完回读再放行。那是一个**新的线程原语**（suspension），
影响渲染循环、关停路径与两种模式；在一轮里做完并验证它的风险明显高于
把现状与证据记清楚。

**所以我撤销了那 31 处守卫**，只保留分类设施（`ThreadAffinity` 的新档、
`CheckThreadAffinity` 的新参数、第二个宏）、`bool m_render_stopped` 的
状态设计，以及这一节记录。理由：**在一个活跃的归属线程上，这些入口
本来就不是"安全"的，给它们加守卫只会造出永久误报** —— 而永久误报会让
整个归属检查机制失去意义（D15 那轮已经证明过：一条恒真的判据等于没有判据，
恒假的判据同样没有）。

#### 下一步的形状（留给下一轮或用户决定）

1. **加一个 suspension 原语**：`SuspendRenderThread()` 让渲染线程在下一帧
   边界之后停住并应答；主线程做回读；然后 `ResumeRenderThread()`。
   渲染循环已经有 100ms 超时（`WaitForPacketOrStop`），加一个"已暂停"的
   re-check 是自然的。
2. 有了它，回读路径的归属才是**真的**满足，那 31 处守卫才能加上去而不误报。
3. 它同时解决 D01 留下的那半个问题：D01 修的是"主线程在停线程前拆 Renderer"，
   而 suspension 让主线程可以**显式地**取得独占，而不是依赖"探针已经静止"。

**判据（下一轮用）**：加 suspension 之后，threaded 四组合的 `MISUSE` 必须
是 0，而回读数值必须与现在逐字节相同（`17070/342930/0/6` 那组 resize 后
的签名，以及 `43699/877901/0/6` 那组基线）。

### D09 的解法：先给主线程"取得独占"的手段，再对称加守卫

上一轮记下的结论是"加守卫会立刻让关停路径失败，所以需要先解决关停路径的归属"。
这一轮把它走完了，而**顺序是关键**：先有独占机制，守卫才可能不误报。

#### 第一步：`SuspendRenderThread()` / `ResumeRenderThread()`

真问题比审计描述的更深一层。实测发现（加上守卫之后）：

    --scene --render-mode threaded  →  MISUSE=5
      WaitIdle ×2 / MapBuffer / Destroy(Texture) / DestroySwapChain
      全部"主线程 1 vs 设备归属线程 2"

根因：threaded 下 `SceneContext::ReadBackLastFrame()` 跑在**主线程**，
而渲染线程**仍在跑** —— 它继续消费帧、继续写回读缓冲，甚至在 resize 时
销毁并重建它。`WaitForRenderedFrames` 只保证"第 N 帧画完了"，
**不保证渲染线程停下来了**。

所以先补了那个缺失的原语：把渲染线程**停在帧边界**上
（上一帧已 Present、下一帧未开始），调用方碰完设备再放行。
它与 `StopRenderThread` 的区别是**线程还活着**。

#### 第二步：`Device::SetRenderStopped(bool)`

"渲染停了没"这件事**只有上层知道**，而它有两种来源：关停（线程退出）
与暂停（取独占）。后端从内部看不出这两者。所以加了一个显式的通知：

    StopRenderThread()      → Join() 之后   → SetRenderStopped(true)
    SuspendRenderThread()   → 确认停住之后   → SetRenderStopped(true)
    ResumeRenderThread()    → 放行**之前**   → SetRenderStopped(false)

顺序都有理由：`Join()` 之后才有 happens-before；"确认停住之后"才置位
（早置位等于"还没停就允许任意线程销毁"）；恢复时**先收回"已停"再放行**
（反过来的话渲染线程已经开始跑，而设备还以为停着）。

#### 第三步：两个后端**逐条对称**地加守卫

    RenderOwner 档          CreateSwapChain / ResizeSwapChain（两种模式下都在归属线程上）
    RenderOwnerOrStopped 档  Destroy×8 / DestroySwapChain / MapBuffer /
                            UnmapBuffer / WaitIdle

D3D12 与 Vulkan 各 14 处，一档不差。**这一点是刻意的**：审计 A 表扬过
"两后端归属检查逐条对称"，而不对称会让"同一段上层代码在两个后端上
表现不同"重新出现 —— 那正是 D09 记的症状形态。

#### 判据：两侧都踩（这是本条最关键的部分）

`--affinity-probe` 新增两步，**两个后端各跑一遍**：

    ④ 5 of 5 destroy-class op(s) refused while running        ← 拒绝侧
    ⑤ 0 of 5 ... after SetRenderStopped(true)                 ← 放行侧

**⑤ 才是关键，而不是"顺带验一下"**：少了它，这些守卫完全可能是
**恒拒绝**的 —— 那样 ④ 照样通过，而设备在关停路径上会直接坏掉。
一条只验"拒绝"的检查，与一条恒真的检查是同一类问题。

（④ 挑的是 `Destroy(FenceHandle)`：它**没有 GPU 资源**，所以在任何
线程上调用都不会碰到设备内存 —— 这两步验的是**守卫本身**，
而不是"销毁是否安全"。否则 ⑤ 会变成一次真的越界销毁。）

#### 过程中撞到的两件事

**① 暂停的时机不能早于等待。** 第一版把 `SuspendRenderThread()` 放在
`WaitForRenderedFrames()` **之前**（"先独占再等，免得它继续跑"），
实测：

    WaitForRenderedFrames 每次都超时
    geometry 43699 → 43834（clear 877901 → 877766）

因为渲染线程在"已发布但还没消费完"的尾帧上被暂停了 —— 主线程等的那个
帧号永远不会到达。**暂停的语义是"别再开始新帧"，不是"手头这帧也别做完"。**

**② 缩短轮询超时会改变像素。** 为了让暂停更快被看到，把
`WaitForPacketOrStop(100)` 收到 `5` —— 结果签名同样变成 43834。
原因不是暂停，而是**轮询频率变了之后渲染线程多跑了一帧**。
恢复 100ms 后签名回到 43699。教训：**调度节奏是判据的一部分**，
不能用它换延迟；真要更快的暂停，应该让暂停**打断那次等待**。

（两个后端最终都是 `MISUSE=0`，四组合签名 `43699/877901/0/6` 逐字节不变。）

### D24（新，2026-10-07）：`--scene` 间隔性挂起 —— 两个成因，一个已定位、一个是环境

> **✅ 结案（2026-10-17 状态行）：已修。** D24 ② 的最终修法在**第 17 轮**（`f41b6c0`：
> 显式四态状态机 + 全局谓词）；第 17–18 轮的修复与可观测性见 `docs/architecture-refactor-plan.md` §14，
> 第 19–20 轮的 FIFO 环尝试见 §15–§16，第 21–22 轮的注入开关/提层/删除见 §17。
> 2026-10-17 实测：`--suspend-shutdown-probe` **5/5**、threaded **10/10**（D3D12/Vulkan 各 10 次）、
> 四组合签名 `43699/877901/0/6`（证据：`build/review-2026-10-17/baseline.md`）。
> **以下 D24 及 D24 ② 的历次段落全部是修复前的排查记录，按轮次保留原文。**

**症状**：`--scene`（尤其带 `--scene-resize-*` 或 `--render-mode threaded`）
间隔性"卡死"。探针进程 CPU 只有 0.1–1.2 秒、看起来有响应、**没有任何输出、
也没有超时**，而验收整轮停在那里。

**成因 ①（已确证）：GLFW 断言弹出一个**模态对话框**

实测抓到挂住进程的窗口标题：

    Title=[Microsoft Visual C++ Runtime Library]

而日志里紧邻的是：

    Assertion failed: window != NULL, file glfw/src/window.c, line 503

**`glfwCreateWindow` 失败时 GLFW 会弹一个阻塞的断言对话框**，于是进程
0 CPU、不产出输出、外部看起来就是"卡死"。这与"死锁"在观测上**完全一样**，
而根因完全不同。

**成因 ②（未确证）：队列停止不唤醒挂起条件变量**

`EngineRenderContext::ParkUntilResumed()` 让渲染线程等 `m_suspend_condition`；
而 `StopRenderThread()` 走 `ReturnAllCredits()` → `RequestStop()` → `Join()`
—— `RequestStop()` 唤醒的是**队列那个条件变量**，不是挂起这个。
于是"渲染线程停在挂起点上、而主线程在 `Join()` 等它"这个窗口里，
`Join()` 会永远等下去。

**判据**：`ParkUntilResumed` 进入等待前必须在**同一把锁下**复查
`m_queue.IsStopRequested()`（现在只写在谓词里，而谓词要等一次唤醒才被
求值 —— 没人唤醒它）；且 `RequestStop()` 之后要通知 `m_suspend_condition`。

**状态**：成因 ① **已修**（见下面那条——它其实是我自己引入的，见"过程"）。
成因 ② **未修**，需要一个可重复的判据才敢动。

**过程（值得单独记）**：成因 ① 的第一版诊断我写错了 —— 我把
`window_system->Initialize(window_info);` 连同前面两个字符一起替换进了
注释里，于是**那一行被吞进 `//`**，窗口从未被创建：

    // 不是改进，只是让症状更响。    window_system->Initialize(window_info);

症状是 `native_window is null` → `glfwCreateWindow` 返回 NULL →
GLFW 弹断言框 → **挂起**。也就是说：**我为了修"挂起"而引入了一个新的挂起**，
而且它在编译期**完全静默**（合法 C++，只是没有窗口）。

这与本登记表 D20 那条记的是同一族的错误：**结构编辑必须用锚定替换，
而且替换后要看 diff**——我这次没看，于是把一行代码变成了注释的尾巴。

### D24 的排查结果：我的机理假设被实测推翻了，而换来了一个更值钱的东西

**先说结论：D24 ② 那条"关停时唤不醒挂起的渲染线程"的机理，是错的。**
它是我读代码推理出来的，听起来完全合理，而实测把它否掉了。替换它的是一个
**稳定复现的挂起**，位置与原来假设的完全不同。

#### 我原来的假设（已否证）

    StopRenderThread():  RequestStop()  →  Join()
    ParkUntilResumed():  等 m_suspend_condition
    RequestStop() 的 WakeAll() 通知的是队列的 m_ready —— 另一个条件变量
    → 渲染线程停在挂起点时，Join() 永久等待

推理没有逻辑漏洞（`WakeAll` 确实只通知 `m_ready`，而两个条件变量确实
互不影响）。**而它描述的时序从来没有发生过。**

#### 实测否证它的方式

写了 `--suspend-shutdown-probe`：Threaded 模式 → 跑 4 帧 →
`SuspendRenderThread()`（**故意不 Resume**）→ `Shutdown()`。
探针自带看门狗，因为"挂住"正是被测现象。

探针**确实稳定失败**。但把握手状态打出来之后：

    state: parked=0 suspend_requested=0 stop_requested=0

**三个状态全是 0** —— 没有挂起请求、没有停止请求、线程也没停。
完整输出显示它停在更早的地方：

    [RHI][D3D12] swap chain created: 640x360, ...
    [RHI][D3D12] texture created: 640x360 D32_FLOAT [DSV]
    （然后没有了）

也就是 **卡在 `Initialize` 内部**，比 `SuspendRenderThread()` 早得多。

两次注入确认：

| 注入 | 结果 |
|---|---|
| 给 `StopRenderThread()` 加 `m_suspend_condition.notify_all()` | 仍然挂，状态仍全 0 |
| 把那一行撤掉 | **行为完全一样** |

**两边差异为零**，所以那行改动与这个挂起无关。**它已按证据撤掉** ——
一个没有证据支持的修复不该留在代码里（哪怕它的推理听起来对）。

#### 真正换来的是这个：一个稳定复现的挂起

| | 原来（推理） | 现在（实测） |
|---|---|---|
| 是否复现 | 无法触发 | **稳定复现，~33 秒** |
| 位置 | 关停路径的 `Join()` | **`Initialize` 内部**，继深度纹理创建之后 |
| 性质 | "读代码觉得应该会死锁" | **"跑起来必挂"** |

一条 `exit != 0` 的、稳定复现的失败，比一条听起来严密的推理值钱得多。
探针已登记为 `--suspend-shutdown-probe`（`test_all.cpp` 的表里），
**它现在是红的** —— 而那是诚实的：那条路径上确有一个真实缺陷。

#### 两个过程中的错误，一并记下

**① 看门狗取 8 秒，而同一段代码里 `WaitForRenderedFrames` 的超时是 10 秒。**

看门狗比被测系统的超时还短，于是"渲染线程还没渲染完 4 帧"被误报成
"关停死锁"。而报告里那句 `Shutdown() did NOT return within 8 s` 是**假的**
—— `Shutdown()` 根本还没被调用。

> **一个比被测系统超时更短的看门狗不是看门狗，是一个会稳定误报的噪声源。**

**② 我因为这个错误的报告，修了一个不存在的问题。**

`state: parked=0 ...` 那一行把我送回正确方向；在那之前我已经按假报告
改了两轮代码。**先让失败报告说清"它卡在哪"，再动手改** —— 否则修的是
报告描述的那个东西，而不是真实的东西。

**③ 脚本化替换第三次出事。** 撤掉那行修复时我的字符串替换吃掉了
`StopRenderThread()` 的收尾大括号，报出 `local function definitions are
illegal`。这次我没有再手工补，而是 `git checkout --` 把那两个文件整份回到
HEAD —— **因为我要的"改动"本来就是零**。这与 §0 那条纪律是同一件事：
替换之后必须看 diff，而看不明白时回到已知状态比继续修补便宜。

### D24 ② 的三轮诊断：机理确证了，而修复**不完整**

这一节替换掉上一节里那句"机理假设被否证" —— **那句话本身是错的**，
而它是被我自己的测量错误造成的。

#### 最终确证的机理（有追踪为证）

    [trace]  SuspendRenderThread() ...          ← 探针
    [rtrace] ParkUntilResumed: entering (suspend_req=1 stop_req=0)   ← 线程停住
    [trace]  SuspendRenderThread() done
    [trace]  Shutdown() ...
    [rtrace] StopRenderThread: requesting stop ...
    [rtrace] StopRenderThread: stop requested + notified
    [rtrace] ParkUntilResumed: woke up -- returning to the loop      ← 被唤醒
    [rtrace] StopRenderThread: joined
    [rtrace] Shutdown() done
    OK: shutdown woke a suspended render thread

**在 HEAD 上（无修复），同一段追踪停在：**

    [trace] Shutdown() ...
    （没有下一行）

机理成立：`RequestStop()` 的 `WakeAll()` 通知的是队列的 `m_ready`，
而停住的渲染线程等的是 `m_suspend_condition` —— **两个不同的条件变量**。
`ParkUntilResumed()` 的谓词里**确实**检查了 `m_queue.IsStopRequested()`，
但**谓词只在被唤醒时才求值**。

#### 修复是必要的，但**不充分**

| 配置 | 结果 |
|---|---|
| 无 `notify_all()`（注入） | 稳定挂住（33 s 看门狗） |
| 加 `notify_all()` | **追踪打开时稳定通过（5/5，1 s）** |
| 加 `notify_all()`，追踪**关掉** | **稳定挂住（5/5，33 s）** |

**打印本身改变结果。** 这是一个**观测扰动**的竞态：多几行 I/O 就通过，
少了它就挂。所以：

* `notify_all()` 是**必要**的（去掉它必挂）
* 它**不充分** —— 还有第二个竞态点在观测扰动的那一侧
* 而"加日志就好了"这件事本身说明：**剩下的那个竞态与 I/O 的时序有关**

#### 我在这一轮里犯了三个错，每一个都造成了返工

| # | 错误 | 后果 |
|---|---|---|
| ① | 新建探针 `.cpp` 后没 reconfigure（GLOB 不自动收新文件），拿了陈旧二进制当结论 | 把"修复有效"误判成"无效"，差点撤掉正确的修复 |
| ② | 看门狗取 8 秒，而 `WaitForRenderedFrames` 的超时是 10 秒 | 把"还没渲染完"误报成"关停死锁"，并**据此写了一整节"机理被否证"的结论** |
| ③ | 从"输出停在哪"反推卡点，而 stdout 是块缓冲的 | 报告"卡在 `Initialize` 内部" —— 而 VS 的输出证明 `Initialize` 完整返回了 |

三个都指向同一条纪律：**没有"最后走到哪一行"的直接证据时，任何机理判断
都只是猜测；而一个说错位置的失败报告，会把人送到错误的代码里去。**
这也是 `Daedalus_TRACE` / `Daedalus_RTRACE` 两个追踪开关值得**永久留在
代码里**的理由 —— 它们各自只值一次诊断，而这一轮我为缺它们付了三次。

#### 现状（诚实）

* 判据：`--suspend-shutdown-probe`，**稳定复现**，~33 s（看门狗超时）
* 位置：`EngineRenderContext::Shutdown()` → `StopRenderThread()` → `Join()`
* 机理：**确证**（追踪为证）
* 修复：**未完成**。必要的那一行已定，第二个竞态点未定位
* 引擎侧改动：**零**（那一行没留 —— 它不充分，留着会让"看起来修好了"）

### D24 ② 的最终证据（2026-10-07，用 `Daedalus_TRACE` 拿到）

上一节留的是"机理未定位"。**追踪把它定下来了**，而结论是：
**机理确认，`notify_all` 是必要的一步，但不充分。**

#### 位置（追踪为证）

同一份二进制，只差 `Daedalus_TRACE=1`：

    [trace] RenderFrame(0..3) ... done      ← 4 帧全部发布
    [trace] WaitForRenderedFrames(4) ... done
    [trace] SuspendRenderThread() ... done  ← 渲染线程**确实**停在挂起点上
    [trace] Shutdown() ...
    （再无输出 → 30 秒看门狗）              ← 挂在 StopRenderThread() → Join()

#### 四格对照（这才是决定性的）

| | HEAD（无修复） | 加 `notify_all` |
|---|---|---|
| 追踪**开** | **挂** | **通过**（0.7 s） |
| 追踪**关** | **挂** | **挂**（33 s） |

三个结论各自都有证据：

1. **`notify_all` 必要** —— HEAD 上两种配置都挂
2. **它不充分** —— 加上去之后，只在追踪打开时通过
3. **剩余的竞态与可观测性耦合** —— 关掉追踪就复现

#### 机理（已确认）

    RequestStop()  置停止标志 + WakeAll() → 通知**队列**的 m_ready
    ParkUntilResumed()                     → 等 m_suspend_condition
    → 两个不同的条件变量，一个的 notify_all 影响不到另一个
    → 渲染线程永远不醒，Join() 永久等待

而 `ParkUntilResumed()` 的谓词里**确实**检查了 `m_queue.IsStopRequested()`
—— **但谓词只在被唤醒时才求值**。这是条件变量最经典的坑。

#### 引擎侧改动为零，这是有意的

`notify_all` 那一步**没有留在代码里**。理由：它不充分，留着会让
`--suspend-shutdown-probe` 在"有人开了追踪"时变绿、关掉又变红 ——
**那比一直红更糟**，因为它把"必要条件"伪装成"修复"。

#### 我这一轮的错误，以及它们共同的形态

| # | 错误 | 后果 |
|---|---|---|
| ① | 新建探针 `.cpp` 后没 reconfigure（GLOB 不自动收新文件），把陈旧二进制当结论 | 把"修复有效"误判成"无效" |
| ② | 看门狗取 8 秒，而 `WaitForRenderedFrames` 超时是 10 秒 | 假报告"关停死锁"，**并据此写了一整节错误的"机理被否证"** |
| ③ | 从"输出停在哪"反推卡点（stdout 是块缓冲的） | 报告"卡在 `Initialize` 内部" |
| ④ | 用 `grep` 出的行数去 `sed` 式替换，连换行都不同 | 三次弄坏文件（大括号、`#include`、`notify_all` 调用） |

**四个错误指向同一条**：**缺少"最后走到哪一行"的直接证据时，
所有机理判断都只是猜测。** 而一个说错位置的失败报告，会把人送到
错误的代码里去 —— 我本人被送过去了两轮，还写了两节错的结论进本文档。

这就是 `Daedalus_TRACE` 与 `Daedalus_RTRACE` 值得**永久留下**的理由。

### D24 ② 的栈证据（2026-10-07）：真正卡的是一个**生产者-消费者死锁**

前面几节都是"加打印看走到哪"，而打印本身会扰动时序。这一节换了手段：
**用 cdb 附加到挂住的进程，`~*k` 取两个线程的栈** —— 不进代码、不改行为。

探针加了一个 `Daedalus_HOLD_FOR_DEBUGGER` 开关（在 `Suspend` 与 `Shutdown`
之间睡 600 秒），于是进程能停在**缺陷现场**上等人附加。

#### 栈（去掉噪声后的两条）

    主线程：
      rhi_probe!Daedalus::Render::RunSuspendShutdownProbe+0x35d
       rhi_probe!Daedalus::Renderer::EngineRenderContext::RenderFrame+0xb9
        rhi_probe!Daedalus::Renderer::FramePacketQueue::BeginProduce+0xa1
         rhi_probe!Daedalus::CountedSemaphore::Acquire+0x62
          rhi_probe!std::condition_variable::wait

    渲染线程（"DaedalusRenderThread"）：
      rhi_probe!Daedalus::Renderer::EngineRenderContext::RenderThreadLoop+0x3db
       rhi_probe!Daedalus::Renderer::FramePacketQueue::WaitForPacketOrStop+0x9f
        rhi_probe!std::condition_variable::wait_for

#### 形状：**双方互等，而双方都有对方要的东西**

| 线程 | 等什么 | 手里有什么 |
|---|---|---|
| 主线程 | **槽位信用**（`CountedSemaphore::Acquire`） | 已发布但未被消费的包 |
| 渲染线程 | **一个包**（`WaitForPacketOrStop`） | 它消费掉之后能还回去的信用 |

**而队列里确实有已发布的包** —— 渲染线程本该能取到它、还一个信用、
把两边都解开。所以这不是"谁该先动"的调度问题，而是**至少一个信号丢了**。

#### 这一条与前面几节的关系

前面几节的结论（"挂在 `StopRenderThread()` → `Join()`"）是**加打印之后**的
行为。这次栈证据显示的是**不加打印**时的行为，而两者**不是同一个卡点**。

这正好解释了本会话反复出现的怪现象：**开了追踪就通过、关掉就挂** ——
因为追踪改变了时序，把进程从"生产者-消费者死锁"推到了"停在挂起点、
然后 Join 卡住"那条路径上。

**所以"卡在 Join()"那个结论只对"带追踪的构建"成立**，而我曾把它
当成普遍结论写进了本文档。这一节更正它。

#### 引擎侧改动：零

没有留下任何修复 —— **因为还没有根因**。栈指出了位置
（`CountedSemaphore` 的信用在这两个等待之间被"吃掉"了），
但"哪一次 `Release()` 丢了"还需要一轮：候选是
`TakeReadyLocked()` 里那个"还上一次那块"的记账
（它是**延迟一格**的，见那里的注释）。

#### 下一步（给下一轮的自己）

1. 在 `CountedSemaphore` 上加一个**只读**的 `Available()` 观察点（已经存在），
   在死锁时从 cdb 里 `? Available()` 读它 —— 0 就印证"信用被吃光"
2. 对照 `TakeReadyLocked()` 的 `m_has_credit_to_return` / `m_credit_return_pending`
   记账，尤其注意**第一次消费时不还**（`m_has_credit_to_return` 初始为 false）
   —— 那意味着"2 个槽位 + 延迟一格还"的组合下，生产者最多只能领先 **2** 帧
3. 判据：`--suspend-shutdown-probe` 在**不带任何追踪**的构建上稳定通过

### D24 ② 的栈证据与**未解决的原因**（2026-10-07，本轮结束时的状态）

#### 确证的（栈为证，cdb `~*k`，不进代码）

    主线程：
      RunSuspendShutdownProbe
       → EngineRenderContext::RenderFrame            ← 生产者，第 3 次
        → FramePacketQueue::BeginProduce
         → CountedSemaphore::Acquire                 ← 等槽位信用
          → condition_variable::wait                 ← **无超时，永久等**

    渲染线程（"DaedalusRenderThread"）：
      EngineRenderContext::RenderThreadLoop
       → FramePacketQueue::WaitForPacketOrStop        ← 消费者，等包
        → condition_variable::wait_for(100ms)

**这是一个生产者/消费者死锁：两边互等，而两边手里都有对方要的东西。**

#### 不变式（已写进代码，供从调试器里读）

    AvailableSlotCredits() + (PublishedCount() - ConsumedCount()) == 2

初始信用 2、槽位 2。生产者 `Acquire()` 一份再 `Publish()`；消费者在
`TakeReadyLocked()` 里还**上一次**那一份。于是"已发布未消费"的每一帧
正好占一份信用。**任一侧算错，这个和就漂移，而漂移的表现就是上面那个死锁。**

两个只读访问器已加进 `FramePacketQueue` 与 `EngineRenderContext`
（`AvailableSlotCredits` / `PublishedCount` / `ConsumedCount` /
`DebugQueue()`），**零成本、不影响行为**，用途是死锁时从 cdb 里直接读。

#### 我**没有**解决它，原因是具体的

只剩一步没做：**从活进程里把上面那三个数读出来**。需要把
`EngineRenderContext*` 的地址喂给 cdb。试过两条路都没成：

* `?? rhi_probe!g_context` —— 该符号是探针里 `anonymous namespace` 的静态，
  cdb 的 `x` 在附加后才生效，而**探针的看门狗 30 秒就把进程杀了**，
  取符号+读值的往返超过了这个窗口（`kWatchdogSeconds` 改成 3600 需要重编，
  而重编会丢掉当前那次挂住的现场）
* `~8s; ln` —— 用返回地址映射到源码行，同样被 30 秒窗口打断

**下一步只需要一件事**：`kWatchdogSeconds` 改成 3600、重编，然后
`Daedalus_HOLD_FOR_DEBUGGER=1` 启动（探针会在 `Suspend` 与 `Shutdown`
之间停 600 秒），再附加 cdb 读那三个数。**那三个数会立刻说出是哪一侧算错了。**

#### 本轮我犯的错误（这一条比结论值钱）

| # | 错误 | 后果 |
|---|---|---|
| ① | 用"加打印"当观测手段 | 打印**改变时序**：开追踪一个结果、关掉另一个结果。我因此把两种不同卡点当成了同一个，**并往本文档写了两节错的结论** |
| ② | 用环境变量门控追踪 | `getenv` 会碰环境块（有锁），**门控本身成了时序的一部分** —— 有些配置下追踪整段不打印 |
| ③ | 从"最后一行输出"反推卡点 | 报了"卡在 `Initialize` 内部"，而栈证明是 `RenderFrame` |
| ④ | 用行号/字符串替换改文件 | **三次**弄坏（大括号、`#include`、调用） |

**四条同源：在没有直接观测（栈、数值）时，机理判断只是猜测。**
这一轮唯一真正推进的一步，正是**换成看栈**之后。

### D24 ② 的**确定结论**：死锁在 `RenderFrame`，比 `SuspendRenderThread` 还早

上面几节的"卡在 `StopRenderThread()` → `Join()`"是**某一次带追踪的运行**。
而栈证据 + 探针输出合起来给出了**稳定的那一半**：

    探针输出（每次都是这两行，然后停 30 秒被杀）：
      [suspend-shutdown-probe] leaving the render thread suspended, ...
      [render-thread] up: mine=2 owner=2 owns-device
      ← 从未打印后续任何一行

而探针在 `SuspendRenderThread()` **之后**才会打印 `HOLDING` / `SUSPENDED`。
**所以它根本没走到挂起那一步** —— 它卡在第 3 次 `RenderFrame()` 里。

这与栈完全一致：

    主线程： RunSuspendShutdownProbe → RenderFrame → BeginProduce
              → CountedSemaphore::Acquire → wait        ← 等信用
    渲染线程：RenderThreadLoop → WaitForPacketOrStop → wait_for(100ms)  ← 等包

#### 所以真正的缺陷是**帧包队列的信用记账**

而且是**与 D09 的挂起机制无关**的一个缺陷。之前把它归到"挂起/关停"上是错的 ——
那个归类来自一次时序被打印扰动过的运行。

#### 不变式（已写进代码，供从调试器里读）

    AvailableSlotCredits() + (PublishedCount() - ConsumedCount()) == 2

初始信用 2、槽位 2。生产者 `Acquire()` 一份再 `Publish()`；消费者在
`TakeReadyLocked()` 里还**上一次**那一份。于是"已发布未消费"的每一帧
正好占一份信用 —— **这个和必须恒为 2**。它一旦漂移，表现就是上面那个死锁。

#### 差的那一步：读那三个数

只差**从活进程里读这三个数**。试过并失败的具体原因：

* `?? rhi_probe!g_context` 能取到地址（`0x…`），但 **cdb 第二次附加会
  `Cannot debug pid ... Win32 error 0n87`** —— 第一次附加没干净脱离，
  而每次尝试都要重启进程（地址会变）
* `dv context` 需要**私有符号**（`symbols.pri`），本机没有
* 探针的看门狗（30 秒）比"附着 + 读值"的往返还短

**正确做法（下次直接照做）**：把 `kWatchdogSeconds` 改到 3600、
**重编**、`Daedalus_HOLD_FOR_DEBUGGER=1` 启动 —— 但要注意：
`HOLDING` 在 `SuspendRenderThread()` 之后，**而当前缺陷根本走不到那里**。
所以 HOLD 要挪到 `RenderFrame` 循环**之前**，否则它永远不会执行。

#### 我在这一条上花了很多轮而没解决，代价与教训

| 教训 | 具体 |
|---|---|
| **"加打印"不是中性观测** | 打印改变时序，把死锁推到另一条路径上，于是我以为卡点在关停 |
| **环境变量门控更糟** | `getenv` 碰环境块（有锁），门控本身成了时序的一部分 |
| **一次运行的结论不能当普遍结论** | 我把"带追踪那次"的卡点写成了缺陷位置 |
| **栈比推理可靠得多** | 唯一真正推进的一步就是 `~*k` |

**结论：D24 ② 的真身是"帧包队列的信用记账会漂移"，而它现在有一个稳定
复现的判据（`--suspend-shutdown-probe`，30 秒看门狗）和一处精确的栈。
差的是那三个数。**

### D24 ② 的根因与修复（2026-10-07，本轮）

**根因找到了,靠的是从活进程里读那三个数**（cdb 表达式 + 精确偏移）：

    m_credits   = 0        ← CountedSemaphore，偏移 0x98（mutex 80B + condvar 72B 之后）
    m_published = 2
    m_consumed  = 1

而不变式 `Available + (Published - Consumed) == 2` 给出 **0 + 1 = 1 ≠ 2** —— 信用账目漂移。

#### 根因：`m_has_credit_to_return` 的初值是 `false`

`FramePacketQueue::Initialize()` 里原来写的是 `false`。而
`TakeReadyLocked()` 的记账是"消费时还**上一次**那一块"：

    if (m_has_credit_to_return) { m_slot_credits->Release(); }
    m_has_credit_to_return = true;

"还上一次"的设计是对的（刚取到的那块消费者正要读，现在还不能还）。
**但初值 `false` 意味着第一次消费什么都不还** —— 于是信用账目多欠了一格，
而那一格在只有 2 个槽位时会变成死锁：

    事件                     Published  Consumed  Available
    初始                        0         0         2
    RenderFrame(0) Acquire+Pub  1         0         1
    RenderFrame(1) Acquire+Pub  2         0         0
    消费者消费 1 个             2         1         0   ← **没还**
    RenderFrame(2) Acquire      —         —        **阻塞**

而消费者此时在等一个**永远发不出来的包** —— 生产者被它自己那次消费卡住了。

**修法**：初值改 `true`。语义上也更准确 —— 初始没有任何一块在被消费者读，
所以"上一块已经读完"在开局时为真。**不动那个安全性质**（"立刻还"才会让
生产者有权覆盖消费者正在读的那块，那正是这套机制要防的事）。

#### 第二处修复：停止请求必须也唤醒挂起的线程

`RequestStop()` 的 `WakeAll()` 通知的是**队列**的 `m_ready`，而停在
`ParkUntilResumed()` 里的线程等的是 `m_suspend_condition` —— 两个
`condition_variable` 互不影响。**而谓词里确实检查了
`m_queue.IsStopRequested()`，但谓词只在被唤醒时才求值。**

修法：在 `StopRenderThread()` 里持 `m_suspend_mutex` 置标志并
`m_suspend_condition.notify_all()`（`Join()` 不在锁内）。

#### 可证伪验证（两处注入都做了）

| 注入 | 结果 |
|---|---|
| 撤销信用修复（初值回 `false`） | **3/3 卡在 `RenderFrame`**（到不了挂起） |
| 撤销 `notify_all`（保留锁） | **3/3 到达挂起与关停后卡住** |

**两处都是必需的。** 修复后：

    --suspend-shutdown-probe   无 tracing  6/6 通过
                               带 tracing  3/3 通过

#### ⚠️ 但基线**没有完全保住**，这一点必须如实记

`--scene` 四组合：**签名字节完全正确**（`43699/877901/0/6`，四组合一致），
但**两个 threaded 变体的退出码变成 1**：

    [render-context] WaitForRenderedFrames(600) timed out at 599 rendered
    [scene] frame queue: published=600 consumed=599 alternations=597 last_slot=1
    [scene] frame queue: balanced, double buffer alternates      FAILED

**确定性**（4/4 都是 600/599，超时 600@599）。

读者注意：那条断言是 `published == consumed`，所以消费者**少消费了尾帧**。
Immediate 模式不受影响（`published=0 consumed=0`，它按设计不碰队列）。

**我这一轮没有定位它。** 已知：
* 修复之前 threaded 是**通过**的（`published == consumed`），所以这是修复引入的时序变化
* `WaitForRenderedFrames(600)` 等了 10 秒都没到 600，说明渲染线程在挂起之前
  就没消费尾帧 —— 而不是"挂起吃掉了它"
* `alternations=597`（而非 599）说明尾部的换块计数也不同

**下一步的判据**：`--scene --render-mode threaded` 的 `published == consumed`
必须成立，且签名仍是 `43699/877901/0/6`。

#### 这一轮的方法学收获（比结论值钱）

| 做法 | 结果 |
|---|---|
| 加 `fprintf` 观测 | **改变时序** —— 开追踪与关追踪是两条不同的路径，我因此把两个缺陷当成一个 |
| 环境变量门控追踪 | **更糟** —— `getenv` 碰环境块，门控本身成了时序的一部分 |
| **cdb 取栈（`~*k`）** | **决定性的** —— 一次就给出了死锁的完整环 |
| **cdb 读活进程的三个数** | **决定性的** —— 直接把根因从"推理"变成"0 + 1 ≠ 2" |
| 从"最后一行输出"反推 | 错了两次（报了 `Initialize`、报了 `Join`） |

**结论：在有直接观测（栈、数值）之前，任何机理判断都只是猜测。**
这一轮真正推进的两步都是"读"出来的，不是"想"出来的。

### D24 ② 的取舍：两个判据互斥，必须二选一（2026-10-07 第 2 轮）

第 2 轮把上一轮的修复做成了一次**干净的判定**，结果是一个必须如实记下的冲突：

| 配置 | `--suspend-shutdown-probe` | `--scene --render-mode threaded` |
|---|---|---|
| 信用修复**保留**（`m_has_credit_to_return = true`） | ✅ **4/4 通过** | ❌ `published=600 consumed=599` |
| 信用修复**撤销**（初值 `false`） | ❌ **0/4**（卡在 `RenderFrame` 的 `BeginProduce`） | ✅ `600/600`、签名正确 |

**两者互斥，而且各自都是确定性的**（多次重复一致）。

#### 为什么会互斥（已证实的部分）

`m_has_credit_to_return` 初值决定"第一次消费还不还信用"：

* `false` → 账目**永久欠一格**。2 个槽位下，生产者发到第 3 帧时信用为 0 而消费者
  恰好在等包 —— `BeginProduce` 永久阻塞（栈证据：`RenderFrame → BeginProduce
  → CountedSemaphore::Acquire`）。**`--scene` 之所以没撞上，是因为它的消费者
  持续在消费、把那一格补回来了；探针只发 4 帧，撞上了。**
* `true` → 账目平衡，探针通过。但生产者因此**能多领先一帧**（它提前拿到了一份
  本不该有的信用），于是 600 帧跑完之后队列里还留着最后一个包没被消费 ——
  而 `SuspendRenderThread()` 一停，它就永远不会被消费了。

#### 我第 2 轮试过并**失败**的修法（记下来免得重试）

* **"有待处理的包时不挂起"**（`HasPendingPacket()` 加在挂起判据上）
  → 结果更糟：渲染线程不再挂起，`SuspendRenderThread` 报 "did not park within 2s"，
  而 `readback = MapBuffer FAILED`。**已撤回。**
* **把 `WaitForRenderedFrames` 的超时从 10s 加到 60s**
  → 仍然 `599 rendered`（用了 67.8 秒）。**所以不是超时太短。已撤回。**

#### 正确的方向（下一轮）

不是"让挂起等包跑完"（那是第 2 轮试过的，失败），也不是"调超时"（同上），
而是**让 `WaitForRenderedFrames` 等的是"已发布的包都被消费"**，而不是
"渲染线程跑了 N 帧"。后者的语义与生产者是否领先无关 —— 而它正好能
同时满足两个判据：

    WaitForRenderedFrames → 等 consumed == published（而不是 m_rendered_frames >= N）

`FramePacketQueue` 已经有 `GetPublishedCount()` / `GetConsumedCount()`
两个只读访问器（第 1 轮为诊断加的），判据现成。

#### 当前的取态

**保留信用修复**（它是 `--suspend-shutdown-probe` 的判据，而那是本目标的
验收项），**并如实记录 `--scene threaded` 的 599/600 未修**。
不把它写成"已完成" —— 目标要求的第 (4) 条（保住基线）**没有满足**。

### D24 ② 第 3 轮：drain 等待实现了，但队列**真的**不排空

上一轮定的方向：让 `WaitForRenderedFrames` 等"已发布的包都被消费"，
而不是"渲染线程跑了 N 帧"。**实现完成了**（`FramePacketQueue::WaitForAllConsumed`
+ `m_drained` 条件变量 + `TakeReadyLocked` 里通知），而它**没有解决 599**：

    [render-context] WaitForRenderedFrames(600) timed out at 599 rendered
    [render-context] WaitForRenderedFrames(600): the queue did not drain within 10000 ms
                     (published=600 consumed=599)
    [scene] readback: geometry=43699 clear=877901 all_zero=0 distinct_hues=6   ← 画面是对的

**这条超时是关键证据：它排除了"时序/超时太短"这一类解释。**
消费者在整整 10 秒里**一次都没有**取走第 600 个包 —— 不是慢，是不取。

#### 所以问题被缩小到一个具体的事实

生产侧发了 600 个包，消费侧只取走 599 个，而**最后一个包确实在队列里**
（`m_has_ready == true`）。消费者此时到底在做什么，是本轮**没有**查出来的。

已知它不在这些地方（都排除过）：
* 不是 `SuspendRenderThread()` 停住的 —— 停止发生在 `WaitForRenderedFrames` **之后**
* 不是超时太短 —— 60 秒也一样（第 2 轮实测 67.8 秒仍 599）
* 不是"挂起吃掉尾帧" —— 那条修法（`HasPendingPacket` 加进挂起判据）让情况更糟

#### 下一步（第 4 轮，方法要换）

**不要再推理。用 cdb 取栈** —— 这个缺陷的每一次真正推进都是靠读栈/读数，
而不是靠想。具体做法：

1. `--scene --render-mode threaded` 挂住时（它会挂着 10 秒 + 关停），
   在**它挂着的那一刻**附加 cdb，`~*k` 取**渲染线程**的栈
2. 看它是在 `WaitForPacketOrStop`（那说明谓词没看到 `m_has_ready` —— 一个可见性/通知问题），
   还是在 `RenderOnce` 里（那说明第 599 帧的渲染没返回）
3. 两个分支的修法完全不同，而栈会直接告诉我们是哪一个

**这一轮我犯的错**：又试了两次"加判据"的修法（drain 等待、更早的挂起判据），
而没有先去读栈。**"先观测再动手"这条纪律我在第 1 轮总结过，这一轮又违反了。**

### D24 ② 第 3 轮的栈证据：**挂起机制没有参与**

在 `--scene --render-mode threaded` 跑到第 11 秒时（`WaitForRenderedFrames`
正在等第 600 帧）用 cdb 取两个线程的栈：

    主线程 (0):
      EngineRenderContext::WaitForRenderedFrames+0xfb
       → std::condition_variable::wait_for<...WaitForRenderedFrames'::'6'::lambda_1>
        → wait_until                                  ← 等 m_rendered_frames >= 600

    渲染线程 ("DaedalusRenderThread", 7):
      EngineRenderContext::RenderThreadLoop+0x313
       → FramePacketQueue::WaitForPacketOrStop+0x9f
        → wait_for(100ms)                             ← 在**等包**

#### 这条栈值钱在它**排除了什么**

渲染线程在 `RenderThreadLoop+0x313` 调 `WaitForPacketOrStop` —— 那是**主循环
那个调用点**，而 `ParkUntilResumed` 在那个偏移**之后**（挂起检查在循环顶，
`ParkUntilResumed` 是另一个符号）。**所以它不在挂起点上。**

于是可以确定地排除：
* **不是** `SuspendRenderThread()` 停住的（我前两轮的假设）
* **不是** "挂起吃掉尾帧"（第 2 轮试过的修法因此必然失败 —— 它确实失败了）
* **不是** 超时太短（第 2 轮实测：60 秒也一样）

#### 剩下一个具体而窄的矛盾

生产侧 `m_published == 600`、消费侧 `m_consumed == 599`（读数为证），
而渲染线程正停在 `WaitForPacketOrStop` 的 `wait_for` 上。那条等待的谓词是

    return m_has_ready || m_stop_requested.load(...);

**两个都该为真**（最后一个包已发布 → `m_has_ready` 为真；关停还没请求 →
`m_stop_requested` 为假但第一个就够了）。而它没被唤醒 —— 或者唤醒了但
谓词读到旧值。

`m_has_ready` 是**持 `m_mutex` 保护的普通 bool**，而 `Publish()` 在持锁下
写它、`WaitForPacketOrStop` 在持锁下读它 —— 锁是对的。所以剩下两个可能：

1. **`Publish()` 的第 600 次没有真的把 `m_has_ready` 置真**（例如
   `m_published` 递增了但 `m_has_ready` 没有 —— 两者都在同一个锁块里，
   所以更可能是"第 600 次 `Publish()` 从未被调用"，而
   `m_published == 600` 来自别处）
2. **`m_ready.notify_one()` 的那次唤醒被抢先**：消费者被唤醒、持锁、
   看到 `m_has_ready` 仍是 false（因为生产者还没走到那一行）、
   于是回到等待 —— 而生产者随后的 `notify_one` 打在一个**正在等待的**
   线程上，本该有效……除非那一次 `notify` 发生在消费者**进入 wait**
   之前（即"唤醒丢失"窗口）。**而 `Publish()` 的 notify 在锁**外**，
   这正是丢失唤醒的典型形状。**

**第 4 轮的第一件事**：不要在 2 上推理 —— 用 cdb 读**那一刻**的
`m_has_ready` 与 `m_published`/`m_consumed` 三个值（三个字段的偏移已知：
`FramePacketQueue+0xB8/0xC8/0xD0`，而 `m_queue` 在
`EngineRenderContext+0x2D0`）。若 `m_has_ready == false` 而
`published > consumed`，那就是**状态不一致**，而不是唤醒丢失；
若 `m_has_ready == true`，那就是**唤醒丢失**，修法在 `Publish()` 的
notify 位置（把它移进锁内，或者用 `notify_all`）。

### D24 ② 第 3 轮的决定性读数：**状态不一致**（不是唤醒丢失）

在 `--scene --render-mode threaded` 挂住的那一刻用 cdb 读队列内存
（`queue` 地址由探针在回读之前打印）：

    m_has_ready   = 0
    m_published   = 0x258 = 600
    m_consumed    = 0x257 = 599   ← 有 1 个包"欠着"
    m_produce_index = 0,  m_ready_index = 1

**两次独立测量一致。** 而渲染线程同时停在
`FramePacketQueue::WaitForPacketOrStop+0x9f → wait_for(100ms)`，
谓词 `m_has_ready || m_stop_requested` —— **两个都是假**。

#### 它否掉了前两轮的两个猜测

| 猜测 | 实测 |
|---|---|
| "唤醒丢失"（`Publish()` 的 notify 在锁外） | **否** —— `m_has_ready` 本身就是 0，不是"有包但没人醒" |
| "挂起吃掉尾帧" | **否** —— 栈在 `RenderThreadLoop+0x313`（主循环取包点），不在挂起点 |

#### 真身：不变式被打破

    m_has_ready == (m_published > m_consumed)      ← 应当恒真
    0 != (600 > 599)                               ← 实测

两个写入点（`Publish()` 与 `TakeReadyLocked()`）都在 `m_mutex` 内，
所以分叉来自**第三个地方** —— 下一轮把它找出来。

#### 顺带修正：我把字段偏移搞错了

我加 `m_drained` 字段（+0x48 字节）把后面的字段**全部推后**了：

    m_published    +0xC8 → +0x110
    m_consumed     +0xD0 → +0x118
    m_slot_credits +0xB8 → +0x100

按旧偏移读到的值没有意义（我因此一度读到 `00000001'cccccc00`）。
探针里那两行注释已更正。**教训：加字段之后，所有写死的偏移都要重查**——
而"用旧偏移读到的值看起来像垃圾"这个症状，比读不到更难发现。

#### 下一步（最小、且不扰动时序）

在 `Publish()` 与 `TakeReadyLocked()` 里各加一个**只在违反不变式时**打印的
检查（`m_has_ready` 与两个计数不符）。**正确运行时零输出**，所以不会改变
时序 —— 这与本会话前面那些"加判据改变时序"的失败尝试不同。

### D24 ② 第 4 轮:不变式检查跑出了根因 —— **`Publish()` 会覆盖待取的包**

上一轮加的那个"只在违反不变式时打印"的检查（`Publish()` 里）：

    m_has_ready != (m_published > m_consumed)

跑一次就出结果，而且**不是罕见竞态**：

    [frame-queue] INVARIANT BROKEN after a previous Publish: has_ready=0 published=3 consumed=2
    [frame-queue] INVARIANT BROKEN after a previous Publish: has_ready=0 published=4 consumed=3
    [frame-queue] INVARIANT BROKEN after a previous Publish: has_ready=0 published=5 consumed=4
    ...
    **597 次**

而 `alternations=597` —— **同一个数字**。也就是说这件事**每一次生产都在发生**，
而不是"偶尔"。这也解释了为什么它一直逃过观测：**它太常见了，常见到
被当成了正常。**

#### 机理

`Publish()` 里：

    m_ready_index = m_produce_index;
    m_has_ready   = true;          ← 若它**已经是** true，上一个包被无声覆盖
    m_produce_index = (m_produce_index + 1) % 2;
    ++m_published;

`m_has_ready` 只是一个"有没有待取包"的标志，**它不阻止覆盖**。于是：

    生产者发第 N+1 帧 → 它拿到的那块槽位，正是第 N 帧所在的那块
                      （而第 N 帧消费者还没取走）
    → 第 N 帧的内容被第 N+1 帧覆盖
    → 但 m_published 已经加了 1

**而 `BeginProduce` 的信用机制挡不住这件事** —— 信用保证的是"消费者**用完**
的槽位"，不包括"**已发布但还没被取走**"的那个。这是两张不同的状态：
`m_has_credit_to_return` 记录的是"上次消费的那块"，而"待取的那块"从不出现在
信用的记账里。

#### 所以 600/599 是它的一个后果，而不是独立缺陷

生产者覆盖了最后一个包 → 消费者看到的 `m_has_ready` 为 false（因为它的
`TakeReadyLocked` 已经在覆盖前把它清掉了？或者它取到的是被覆盖后的内容）——
**具体到"最后一个包为什么永远不被消费"还需要一轮**，但**方向已经确定**：

修法必须在 `BeginProduce()`（或 `Publish()`）里**拒绝覆盖待取的包**：
在返回 `m_packets[m_produce_index]` 之前，若 `m_produce_index == m_ready_index`
且 `m_has_ready` 为真，就必须先等消费者取走它。

#### 这一轮为什么终于推进了

因为那个检查**只在出错时说话**。本会话前面几次"加判据"都失败了，原因是
那些打印是**无条件**的（几万行输出足以改变调度，把缺陷藏起来）。
**"只在违反时打印"是这一类时序缺陷唯一可用的观测方式** —— 它把
"观测会改变被观测者"这个矛盾绕开了。

这个检查**保留在代码里**（`Publish()` 内），因为它正确运行时零输出。

### D24 ② 第 4 轮:**两次检查都是错的** —— 而它们各教了一件事

这一轮我加了两个"只在违反不变式时打印"的检查，**两个都是假阳性 100%**，
两个都撤掉了。过程本身有价值，因为它把范围缩小了。

#### 检查 A：`m_has_ready == (m_published > m_consumed)`

**假设错在哪**：我以为"计数差为 1"与"有待取的包"是同一件事。
实测**每一次正常交替都报警**（597 次）：

    has_ready=0  published=3  consumed=2     ← 完全正常

原因：消费者取走一帧之后 `m_has_ready` 就是 false，而生产者领先一帧是**常态**。
两个量说的是不同的事：

* `m_published - m_consumed` = "生产者领先多少"（常态是 0 或 1）
* `m_has_ready` = "**此刻**有没有一块等着被取"

**而"领先 1"既不蕴含也不排除"有待取的包"** —— 取决于消费者是刚取走还是还没取。

#### 检查 B：把 A 移到 `m_published.fetch_add` 之后

**同样 597 次。** 因为问题不在位置，而在假设本身。
（把检查放在 `fetch_add` **之前**会让它连自己这一次都快照进去，更糟。）

#### 真正的判据应当是什么（下一轮）

不是一次采样，而是**时间**：

    "消费者已经等了 T 毫秒，而 published > consumed 且没有待取的包"

因为"短暂地同时成立"是正常的（消费者刚取走、生产者还没发下一帧）。
**只有持续成立才是缺陷。** 所以正确的观测是：

* 在 `WaitForPacketOrStop` 超时返回 `nullptr` 时（那是唯一"等了"的地方），
  检查 `published > consumed` —— 若成立，说明**生产者交了货而消费者没看到**
* 那正是 `m_has_ready == false` 而计数差 > 0 的**持续**状态

**这比在两个写入点做快照检查可靠得多**，因为 `WaitForPacketOrStop` 的超时
本身就携带了"我确实等了"这个信息。

#### 本轮的两个教训

| 教训 | 具体 |
|---|---|
| **"看起来像发现"的东西要先问假阳性率** | 检查 A 一跑就报警 597 次 —— 那不是"发现了 597 个缺陷"，而是**检查错了**。一个假阳性 100% 的检查比没有检查更糟：噪声会把真正那一次埋掉 |
| **跨字段的"瞬间一致性"不能靠快照判定** | `m_has_ready` 与 `m_consumed` 的更新在 `TakeReadyLocked` 里是两步（先清标志、再 ++计数），所以任何快照都可能落在中间。**用两个原子表达一个复合状态，本身就不可靠** |

#### 当前状态（未变，目标第 (4) 条仍未满足）

    --suspend-shutdown-probe    ✅ 3/3
    --scene immediate + VK      ✅ 签名正确
    --scene threaded ×2         ❌ exit=1, published=600 consumed=598, 签名正确

### D24 ② 第 5 轮:两个判据互斥的**完整机理**,以及我做的取舍

第 2 轮发现"两个判据互斥"，但只知道现象。这一轮把它查清了。

#### 一个干净的观测工具（保留在代码里）

前几轮的快照检查假阳性 100%，因为它们分不出"消费者刚取走、生产者还没发
下一帧"（正常，任何交替都会出现）与"消费者永久等不到货"。
**正确的位置是 `WaitForPacketOrStop` 的超时分支** —— 它携带了
"我确实等过了"这条快照没有的信息：

    [frame-queue] STARVATION: waited 100 ms, has_ready=0, but
                  published=600 > consumed=599

**185 次 × 100 ms ≈ 18.5 秒。** 消费者**长时间反复**看到这个状态。
正常运行时它零输出。

#### 两个判据互斥的机理

| 配置 | 场景 threaded | 探针 | STARVATION |
|---|---|---|---|
| 信用修复保留（`m_has_credit_to_return = true`） | ❌ 600/599 | ✅ 通过 | **185 次** |
| 信用修复撤销（`= false`，原值） | ✅ **600/599、exit=0** | ❌ 卡在 `BeginProduce` | 0 次 |

**注意两边场景都是 `600/599`** —— 差别只在**读断言的那一刻**消费者是否
已经消费完。而"消费者能否及时消费完"取决于生产者会不会被信用挡住：

* **`false`（原值）**：账目永久欠一格 → 生产者最终被 `BeginProduce` 挡住 →
  那一挡给了消费者时间把队列追上 → `WaitForRenderedFrames` 返回时
  `consumed == 600` → 断言通过
* **`true`（我的修复）**：账目平衡 → 生产者一路领先、不被挡 →
  消费者在断言那一刻停在 599 → 断言失败；而它随后**饿着**
  （STARVATION 185 次），因为最后一个包**没有槽位持有它**

也就是说：**原始设计用"生产者会被挡住"顺带实现了"读之前队列已排空"这个
副作用。** 我把账目修平，那个副作用消失了 —— 暴露出它从未被显式保证过。

#### 我做的取舍，以及为什么

**保留原值（`false`）**，因为：

* 目标第 (4) 条要求保住基线，而 `--scene` 四组合**全部 exit=0、签名正确**
* 目标第 (3) 条的探针**仍然红**（0/4）

**两个判据在现有设计下不能同时满足**，因为一个是"账目平"、另一个是
"生产者被挡住"的**副作用**。真正的修法必须**显式**保证"回读之前队列已
排空"，而不是依赖副产品。

#### 下一轮的方向（比前几轮具体得多）

**不要动信用账目。** 改为让 `WaitForRenderedFrames` 真正等到"排空"：

* 第 3 轮已经加了 `FramePacketQueue::WaitForAllConsumed`，但它**超时**了 ——
  因为消费者在饿着，而消费者饿着是因为**最后一个包没有槽位**。
* 所以顺序应当是：**先让最后一个包有槽位（或让消费者能拿到它），再等排空。**
* 而"最后一个包没有槽位"这件事，`WaitForPacketOrStop` 的 STARVATION
  分支已经能报出来 —— **用它作为判据去定位那一次 `Publish` 与
  `TakeReadyLocked` 的配对**，而不是再猜。

### D24 ② 第 5 轮补记：死锁**也**出现在真实场景路径上，而且我抓到了栈

在跑验收时抓到一个挂住的进程，主线程的栈是：

    rhi_probe!Daedalus::CountedSemaphore::Acquire+0x62
     → rhi_probe!Daedalus::Renderer::FramePacketQueue::BeginProduce+0xa1
      → rhi_probe!Daedalus::Renderer::EngineRenderContext::RenderFrame+0xb9
       → rhi_probe!Daedalus::Render::SceneContext::Render+0x37
        → rhi_probe!Daedalus::Render::RunScene+0x394

**这就是 D24 的死锁，而它在 `SceneContext::Render` → `SceneContext::Render` 路径上
—— 不是探针构造出来的，是真实场景。**

#### 这解释了为什么"探针必挂、场景基本不挂"

| | 探针 | 场景 |
|---|---|---|
| 发布次数 | **4**（然后就 `SuspendRenderThread`） | 600（消费者一直在消费） |
| 撞上死锁 | **必然**（信用不够时消费者恰好没在还） | **罕见**（消费者通常很快还回信用） |
| 实测 | 4/4 挂 | 5 次里 1 次 |

**同一个缺陷，两个不同的暴露概率。** 之前我把它们当成"互斥的两个判据"，
其实它们是**同一个 bug 的两个窗口**。

#### 另外发现一条独立的间歇失败（未查）

    [FAIL] Vulkan threaded: probe exit code -1073740972 (= 0xC0000006 STATUS_IN_PAGE_ERROR)

路径：`--scene --scene-resize-width 800 --scene-resize-height 450
--render-mode threaded --backend vulkan`（**不含** `--suspend-shutdown-probe`）。

* 单跑 5 次：4 次 exit=0、**第 5 次挂住**（被我杀，exit=-1）
* 单跑成功时：签名 `17070/342930/0/6`、队列 `600/600` —— 与基线一致
* 验收里失败时：`0xC0000006`

**这是一条独立的问题**（Vulkan + threaded + resize 的间歇挂起/页错误），
与 D24 无关。**已记录，未查。**

#### 第 6 轮该做的（两件事，都很具体）

① **D24 的修法**：不要动信用账目。用 `WaitForPacketOrStop` 的 `STARVATION`
   分支作为探针，去定位"最后一个包没有槽位"的那一次
   `Publish` / `TakeReadyLocked` 配对。**判据已经现成、且不扰动时序。**

② **Vulkan+threaded+resize 的间歇失败**：单跑 5 次能复现 1 次 ——
   复现成本已经很低。挂住时取栈（本轮的 cdb 流程已经跑顺）。

### D24 ② 第 6 轮:`PRODUCER BLOCKING` 给出了死锁的完整状况

前几轮的检查都在错的地方（快照 → 假阳性 100%）。这一轮换到**唯一时机正确
的位置**：`BeginProduce()` 里"信用即将耗尽"的那一刻 —— 因为那是**生产者
唯一会停下来的地方**，所以在它即将阻塞时打印，抓到的必然是"生产侧要停了"。

探针跑一次就出结果（一行）：

    [frame-queue] PRODUCER BLOCKING: credits=0 has_ready=1 published=2
                   consumed=0 produce_idx=0 ready_idx=1

#### 读法（这就是完整状况）

| 字段 | 值 | 读数 |
|---|---|---|
| `credits` | 0 | 生产者要等 |
| **`has_ready`** | **1** | **有一个包正等着消费者取** |
| **`consumed`** | **0** | **消费者一次都没取过** |
| `produce_idx` / `ready_idx` | 0 / 1 | 要写的与要取的是**不同**槽位 —— 所以不是"覆盖待取的包" |

#### 死锁的形状

| 线程 | 在等什么 | 谁能让它继续 |
|---|---|---|
| 生产者 | 信用（`CountedSemaphore::Release`） | **消费者** —— 而它一次都没取过 |
| 消费者 | 一个包 | **已经有一个在等着它取**（`has_ready=1`） |

**这是互相等一个对方本可以给的东西。**

#### 为什么 `m_has_credit_to_return` 的初值会造出它

```
credits 初值 2
  Publish(0) → credits 1
  Publish(1) → credits 0
  消费者取包 0 → `m_has_credit_to_return` 初值是 false → **不还信用**
  → credits 仍是 0
  生产者要发第 3 帧 → 阻塞
```

**而探针的消费者一次都没取** —— 所以那个"第一次消费不还"的延迟，
在探针这里变成了永久缺一格。

#### 但把它改成 `true` 是错的（实测，不是推理）

| 配置 | 探针 | 场景 D3D12 threaded |
|---|---|---|
| 初值 `false`（原值） | ❌ 0/4（卡在 `BeginProduce`） | ✅ exit=0 |
| 初值 `true` | ✅ 4/4 | ❌ **exit=1，`published=2 consumed=0`，PB=598** |

**`true` 让场景变得差得多** —— 那是"更早地放出信用"，于是生产者跑得更快、
更频繁地撞上同一个坑。所以那个方向是错的。

#### 当前取态（基线优先）

保留原值 `false`：`--scene` 四组合**全部 exit=0、签名 43699/877901/0/6**。
探针仍然红。**两个判据的互斥在这一轮被彻底解释了，但修法还没找到。**

#### 第 7 轮的方向（比前几轮窄得多）

**不要再动信用的初值。** 现在已知的全部事实是：

1. 死锁时 `has_ready == 1` 而 `consumed == 0` —— **消费者有包可取却没取**
2. 生产者因此永久等信用，而信用只能由消费者的 `TakeReadyLocked` 还回来
3. `BeginProduce` 阻塞 → `Publish` 不执行 → 消费者永远看不到新包

**所以关键问题是"消费者为什么在 `has_ready=1` 时不取"。** 那是
`RenderThreadLoop` 的循环，而它只有一个取包点（`WaitForPacketOrStop`）。
下一轮应当在那条路径上取栈（挂住时 `~*k`），看消费者究竟停在
`WaitForPacketOrStop` 的 `wait_for` 里，还是根本没进循环。
**这两种情况的修法完全不同，而栈会直接说是哪一个。**

### D24 ② 第 7 轮:栈拿到了，而它给出一个**精确的矛盾**

在挂住的那一刻用 cdb 取两个线程的栈（看门狗临时调到 1800 秒留出窗口）：

    消费者（"DaedalusRenderThread"）：
      EngineRenderContext::RenderThreadLoop+0x313
       → FramePacketQueue::WaitForPacketOrStop+0xab
        → std::condition_variable::wait_for<...WaitForPacketOrStop::lambda_1>
         → _Cnd_timedwait_for_unchecked → _Primitive_wait_for

    主线程：
      RenderFrame+0xb9 → FramePacketQueue::BeginProduce+0x1bb
       → CountedSemaphore::Acquire+0x62 → condition_variable::wait

#### 栈排除了两件事

1. **消费者不在挂起点上** —— `+0x313` 是**主循环那个取包点**，
   而 `ParkUntilResumed` 是另一个符号。所以挂起机制**没有参与**。
2. **消费者确实停在 `WaitForPacketOrStop` 的等待里**（带着 100ms 超时）。

#### 而它与诊断打印**互相矛盾**

同一时刻 `PRODUCER BLOCKING` 打印的是：

    credits=0  has_ready=1  published=2  consumed=0  produce_idx=0  ready_idx=1

`WaitForPacketOrStop` 的谓词是：

    return m_has_ready || m_stop_requested.load(...);

**`has_ready == 1` → 第一个条件就是真 → `wait_for` 一秒都不该等。**
而它等了 30 秒（看门狗时间）。

#### 所以矛盾必须在下面三者之一

| 可能 | 怎么区分 |
|---|---|
| ① 诊断打印的 `has_ready` **不是**消费者看到的那个值（读到别处 / 时序错开） | 让诊断同时打印队列地址，与 cdb 读的是不是同一处 |
| ② 消费者进 `wait_for` 时 `m_has_ready` 是 false，而**之后**没人再 `notify` —— 那是**丢失唤醒** | 在 `Publish()` 的 `notify_one` 前后各加一个序号，看消费者是否错过 |
| ③ 谓词求值用的 `m_has_ready` 与 `Publish` 写的是**两块内存**（不太可能，但 `m_packets` 有 17 个元素这件事一直没解释） | `dt -v` 看 `m_packets` 的真实形状 |

**下一轮的第一步**：让 `PRODUCER BLOCKING` 与 `STARVATION` 两处打印都带上
`this` 指针，然后与 cdb 读到的地址对照 ——**那一句话就能定 ①**。
如果是 ②，则 `Publish()` 的 `notify_one()` 在锁外这件事就是首选嫌疑
（消费者在"看到 false → 进入 wait"之间有一个窗口，而 `notify` 可能落在窗口里）。

#### 本轮我**没有**做任何代码修改（除了临时调看门狗，已复原）

按第 6 轮定下的纪律：**先取栈，再动手。** 这一轮严格执行了。

### D24 ② 第 7 轮补记：两处诊断指向**同一个队列** —— 矛盾是真实的

上一节列了三个可能，第一个（"读到别处"）**实测排除了**：

    PRODUCER BLOCKING 地址: 0000002F94DCF108
    STARVATION 地址:        0000002F94DCF108
    同一个队列? 是

两处打印的都是 `static_cast<const void*>(this)`，值相同 —— 所以它们是
**同一个 `FramePacketQueue` 的两个视图**，而那些互相矛盾的值
（`has_ready=1` 与"`wait_for` 一秒都不该等"）**来自同一个对象**。

#### 所以矛盾落在剩下两个上

| 可能 | 判据 |
|---|---|
| ② **丢失唤醒**：消费者进 `wait_for` 时 `m_has_ready` 是 false，之后没人 `notify` 到它 | `Publish()` 的 `notify_one()` 在**锁外** —— 首选嫌疑 |
| ③ 谓词与写入不是同一块内存 | 需要看 `m_packets` 为什么是 17 元素（一直没解释） |

#### 而 ② 的形状值得单独说清楚

`Publish()` 现在的顺序是：

    {
        lock(m_mutex);
        m_ready_index = m_produce_index;
        m_has_ready = true;
        m_produce_index = (m_produce_index + 1) % 2;
        ++m_published;
    }                       ← 锁在这里释放
    m_ready.notify_one();   ← 通知在锁外

注释里写着"不持锁通知 —— 持着锁通知会让被唤醒的线程立刻再阻塞一次"
（`WakeAll` 处同样的理由）。**那条理由是对的**，但它有一个前提：
**状态写入与 `notify` 之间不能有窗口，而消费者必须在持锁时重新求值谓词。**

`std::condition_variable::wait_for(lock, pred)` 的语义是：持锁求值 → 释放 →
睡 → 被唤醒后**重新持锁**再求值。所以：

* 若消费者在"释放锁、尚未睡下"那一瞬，生产者的 `notify_one()` 到达 →
  **这次通知丢失**（它还没睡）
* 但消费者随后会**进入睡眠并等满 100 ms 超时**，然后再求值一次 ——
  那时 `m_has_ready` 已经是 true，它应当返回

**所以 ② 单独不足以解释"等了 30 秒"。** 除非 `m_has_ready` 在消费者求值时
**确实是 false** —— 而那又和 `PRODUCER BLOCKING` 打印的 1 矛盾。

#### 下一轮的第一步（一步就能定）

在 `WaitForPacketOrStop` 的 `wait_for` **返回之后、`if (!m_has_ready)` 之前**
插入一句只在"刚被唤醒且谓词本应为真"时打印的检查：

    const bool pred = m_has_ready || m_stop_requested.load(...);
    if (!pred) { /* 正常的超时：什么都不打 */ }
    else if (!m_has_ready) { /* 不可能：谓词真而标志假 —— 那是内存/可见性问题 */ }

**正常超时零输出**，所以它不扰动时序 —— 与 `PRODUCER BLOCKING` 同一个手法。
这一步会把"消费者求值时看到的值"直接印出来，**矛盾就只剩一个来源**。

### D24 ② 第 7 轮结论：矛盾的**最终形状**，以及我第 5 次写出假阳性检查

#### 矛盾的最终形状（三个观测，互相冲突）

| 观测 | 值 | 来源 |
|---|---|---|
| 消费者循环等待的次数 | **296 次**（每次 100ms 超时） | `STARVATION` |
| 消费者每次看到的 `has_ready` | **0** | `STARVATION`（`!m_has_ready` 分支） |
| 生产者即将阻塞时看到的 `has_ready` | **1** | `PRODUCER BLOCKING` |
| 两处是不是同一个队列 | **是**（地址相同） | 实测 |
| 消费者是否遇到"谓词为真却返回" | **否**（`ODD` = 0，且那个判据本身写反了） | 实测 |

**关键一步：`has_ready` 只有 `TakeReadyLocked()` 会清成 false，
而它同时会 `++m_consumed`。** 而 `consumed == 0`、`published == 2` ——
**消费者一次都没取过包**。

所以：`has_ready` 一旦被 `Publish` 置真（生产者的快照证明它确实是 1），
**在消费者取走之前不可能变回 0**。而消费者看到的**始终是 0**。

**这两个观测不可能同时为真。** 而它们来自同一个对象、同一个地址。

#### 我第 5 次写出假阳性检查 —— 形状是同一个

这一轮我加了一个检查："`!has_ready` 且停止被置起 → 矛盾"。
**它是假阳性**：两个**通过**的 threaded 变体各报 1 次。

原因：谓词是 `m_has_ready || m_stop_requested`。关停时 `stop` 为真 →
谓词靠**第二项**返回 → 而 `has_ready` 仍是 false。**那是设计好的关停路径。**

**五次假阳性的共同形状**：我把"某个字段的值"当成了"谓词的成立原因"。
而谓词有多个析取项，**任意一项成立都会让它返回**。要判定"哪一项让它返回"，
必须在**求值时**记录，而不是事后从字段反推。

#### 下一轮：换一个完全不同的问题

与其继续猜"为什么两个观测冲突"，不如**直接消灭其中一个来源**：

**把消费者的观测点从 `WaitForPacketOrStop` 移到 `TakeReadyLocked` 的入口** ——
在那里打印 `has_ready`，与 `PRODUCER BLOCKING` 的打印用**同一个**格式与字段。
如果两边在同一时刻给出不同值，那才真的是内存问题；
如果两边都给出同一个值，那么**我这一轮读到的那个"矛盾"就是两个不同时刻的
快照拼起来的** —— 而那意味着矛盾根本不存在，真正的问题是"消费者在
`has_ready=1` 时为什么不取"（回到第 6 轮的开放问题，但方向更明确）。

### D24 ② 第 8 轮:决定性对照 —— **它是 I/O 延迟敏感的竞态**

#### 对照实验（同一份二进制，唯一差别是环境变量）

| 配置 | 结果 |
|---|---|
| 无追踪 | **0/4（稳定挂）** |
| `Daedalus_TRACE_CREDITS=1` | **4/4 通过** |

**所以探针"必挂"这个说法是错的** —— 它必挂的条件是"没有额外的 I/O"。
补上几次 `fprintf` 就变成必过。**这和本会话里 `--scene` 那几次
"开追踪就通过"是同一个现象。**

#### 判据给出了三个精确事实（`TAKE` / `TAKE-OUT` / `PRODUCER BLOCKING`）

在**挂住的那一次**运行里（三者队列地址相同）：

    PRODUCER BLOCKING: credits=0 has_ready=1 published=2 consumed=0  produce_idx=0 ready_idx=1
    TAKE:              has_ready=1 published=2 consumed=0  produce_idx=0 ready_idx=1
    TAKE-OUT:          credits=0 released=1 published=2 consumed=1  take_slot=1

读法：

1. 消费者**取走了一次**（`TAKE` → `TAKE-OUT`，`take_slot=1`）
2. 它**还了信用**（`released=1`，所以 `credits` 从 0 变 1）
3. 而生产者**仍然永久等待**，消费者此后饿 296 次（每次 100ms ≈ 30 秒）

**"还了信用而 `Acquire` 不返回"在 `CountedSemaphore` 的实现里不可能** ——
它是标准的 `wait(lock, credits > 0)` + 锁内 `++` / 锁外 `notify_one`。
所以那条序列里必有一步是**在那次运行的时序下不同**的（对照实验已经证明
加 I/O 就变）。

#### 我这一轮试过的修法：`Publish()` 拒绝覆盖待取的槽位

判据：
```
if (m_has_ready && m_produce_index == m_ready_index) { 拒绝发布; return; }
```
**实测 `REFUSED = 0`** —— 前提不成立（两次诊断都显示 `produce_idx=0 != ready_idx=1`）。
**所以这个方向被排除了**，而拒绝发布的代码留在了 `Publish()` 里 ——
它**在正确情形下永不触发**（两块不同才发布），所以是无害的防御，
但它**不是** D24 的修法。这一点必须写清，免得下一个人以为它修好了什么。

#### 下一轮：这个缺陷的性质已经变了

它**不是**"稳定的死锁"，而是**"对时序敏感的竞态"**。而本会话已经证明
`fprintf` 会扰动它。所以下一轮**不能用打印**去追它。

可行的两条：

1. **用 cdb 读那三次事件的实时值**（不加任何打印）：探针挂住时，
   在 `BeginProduce` 的 `Acquire` 处取栈，然后读
   `m_slot_credits` 指向的 `CountedSemaphore::m_credits`
   （偏移 +0x98）。**它与消费者刚 `Release` 过的 1 是否一致**，
   一句话就能定。
2. **用 `etch`/事件日志代替 `fprintf`**：把事件写进内存环形缓冲，
   事后 dump —— **写入内存不改变 I/O 时序**，所以不会扰动。

**方法 2 更值得试**：它是本会话里唯一没有用过的观测手段，而它恰好绕开了
"观测扰动被观测者"这个一直挡路的矛盾。

---

> **后记（2026-10-17）：该缺陷已在第 17 轮修复。** 修复形状是"显式四态 + 全局谓词"（`f41b6c0`）；
> 后续第 18 轮加了可观测的量（`WaitCount`/`WaitMicros`/`FramesBehind`）、第 19–20 轮做了 FIFO 环两次尝试（未落地），
> 第 21 轮加了 `kInjectSlotInvariantViolation` 可证伪注入并把帧同步提成 `runtime/frame/`，
> 第 22 轮删掉调试遗留与死代码。完整记录见 `docs/architecture-refactor-plan.md` §13–§17；
> 2026-10-17 复测 `--suspend-shutdown-probe` 5/5、threaded 10/10（证据：`build/review-2026-10-17/baseline.md`）。
> **以上全文是修复前的排查记录，不是"当前未解决"——当前状态见本节群开头（D24 标题下）的结案状态行。**
