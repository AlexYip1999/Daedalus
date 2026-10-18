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
| **不得改变既有基线** | `--scene` 四组合 `43699/877901/0/6`、acceptance、selftest 14 条、边界检查 |
| **注释不是证据** | 本文有 15 条"注释与代码不符"。看代码，不看注释声称什么 |
| **测不出来就说测不出来** | 有的修复（如 D01）**无法**用探针证伪 —— 那就写清它是结构性保证 |

### 测试台的陷阱（本轮踩过，务必记住）

| 陷阱 | 症状 | 正确做法 |
|---|---|---|
| `cmd.exe /c ... > NUL 2> file` 包装器 | 崩溃争用时打印 `No process is on the other end of the pipe 0xE9`，`$LASTEXITCODE` 变非 0 → **24/24 全"失败"** | 直接调用 `& exe args`，读 `$LASTEXITCODE` |
| `Start-Process` + 重定向 | 25/25 "失败"（含 4 次假挂起） | 同上 |
| 杀系统进程（`cmd`/`conhost`） | 之后所有 exe 报 `0xC0000142 = STATUS_DLL_INIT_FAILED` | **永远不要杀系统进程** |
| `Get-Content` 读 UTF-8 中文 | 变乱码（PowerShell 5.1 按 ANSI 读） | 用 `read` 工具或 `git grep` |
| `Get-Content` 代 `read` 看行号 | 行号会偏 | 用 `read` 工具 |

> **本轮结论：`0xCFFFFFFF` 未复现、未定论。** 本机 WER 对 0x… 崩溃从不漏记，
> 而**没有任何 0xCFFFFFFF 记录**；同一工作时段内有 **3 次 AppHangB1**（挂起
> 被外部终止）。倾向"挂起 → 被杀"，但**证据不足以定论**。

---

## 1. 缺陷清单

**状态**：`已修` / `待修` / `已定案` / `待决策`
**证据**：`实证`（有代码行号 + 推演链）/ `推断`（有依据但未实测）/ `机器取证`

### P0 —— 崩溃、挂起、确定性终止

| ID | 缺陷 | 位置 | 症状 | 证据 | 状态 |
|---|---|---|---|---|---|
| **D01** | 拆毁时主线程在**停线程之前**拆 Renderer | `scene/scene_context.cpp:287`（原文） | 渲染线程可能在 `EndPass` 里索引 `m_pending`，主线程 `shrink_to_fit()` 释放它正在读的数组 = UAF；32 次设备销毁打在归属渲染线程的设备上 | 实证（三条独立证据链命中） | ✅ **已修** `0245b1c` |
| **D02** | `ReturnAllCredits()` 裸读写信用标志 | `frame_packet.cpp:143` | 与持锁的 `TakeReadyLocked` 竞争 → 两侧同时读到 `true` → 信用 2→3 → **生产者覆盖消费者正在读的那块**（正是这套机制要防的事） | 实证 | ✅ **已修** `0245b1c`（改为持锁） |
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
| **D16** | 窗口的**创建/拥有/驱动**职责倒置 | `context/engine_context.hpp:81` 是 public 成员；`engine.cpp:32-38` 反过来**要求**内容侧创建；窗口循环已两份（`engine.cpp:115-153`、`probe/scene.cpp:121-142`） | 宿主声称"开窗归我"（`engine_context.hpp:17-18`）却由内容创建；纯逻辑程序无法通过 `Engine::Initialize`（与 `:23-27` 自相矛盾） | 实证 | **待决策**（接口形状） |
| **D17** | `render/scene/` 直接依赖平台**具体实现** `GlfwWindow` | `scene/scene_context.cpp:5,175,184,293` | 同仓库已有 `Win32Window`，而 `engine/test/win32.cpp` **无法复用 `SceneContext`**；`glfwInit/Terminate` 是**进程级**副作用却被一个场景对象的生命周期触发；无窗口/离屏路径被封死 | 实证 | **待决策**（接口形状） |
| **D18** | 3 处**注释与代码不符**，其中两条在教错误规则 | `d3d12_resources.cpp`（"每个 Destroy* 都走同一条路"，实际 8 个里 4 个不是）；`engine_render_context.cpp`（"线程体里会检查它"，实际从不读）；`engine_render_context.hpp`（声称 include 了 window，实际没有，且教"检查器抓不到就允许"） | 一条把**特例说成通则**的注释会教出错误的新代码；一条在教"检查器抓不到就允许" | 实证 | ✅ **已修**（三处都改成"原文 + 为什么错 + 真实情况"） |
| **D19** | `--scene` 的**所有内容都写死在代码里** | `scene_context.cpp:656-708`（布局）、`661-667`（颜色 + 逐物体烘进顶点 → **16 mesh**）、`834-835`（运动）、`906`（排序键） | 想改一个颜色要改**几何**并重编译；16 个几何完全相同的立方体被当成 16 份数据 | 实证 | **已知，未立案**（见 `material-abstraction-layers.md`） |

---

## 2. 待决策（公共接口形状 —— 由用户决定，不单方面改）

| ID | 需要决定什么 | 选项 |
|---|---|---|
| **D16/D17** | 窗口归谁拥有 | **甲**：`Engine` 接受一个 `WindowSystem&`，内容只收 `void* native_window`（探针已经这么做）／ **乙**：保持现状，把"内容负责开窗"写成明确契约 |
| **D09** | 归属守卫要不要扩到 `Destroy*/MapBuffer/WaitIdle` | **甲**：扩一格（可能立刻暴露现有的关停路径）／ **乙**：写一份"哪些入口有意不检查"的显式清单（今天的空白是**沉默**的） |
| **D03** | 退役队列的语义 | **甲**：帧外销毁统一按"下一帧 + FIF"算（多等）／ **乙**：改成按提交序号入队 |
| **D14** | 材质句柄校验 | **甲**：给 `Pipeline/BindGroup` 加 `GetPsoInfo` 类查询／ **乙**：只标"持有者负责保活" |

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
| **第 3 批** | D14（句柄校验） | ⏳ 剩下 |
| **第 5 批** | D15 ✅、D18 ✅（无主责任 + 注释） | ✅ 完成 |
| **第 4 批** | D03、D09、D11（后端与契约） | — |
| **第 4 批** | D10 ✅、D11 ✅、D08 ✅ | ✅ 完成（D09 需要设计，见下） |
| **待决策** | D16、D17（窗口归属） | 等用户 |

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
