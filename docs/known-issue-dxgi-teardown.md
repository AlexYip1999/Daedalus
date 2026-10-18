# DXGI 交换链拆除：**已解决**

> **状态：2026-09 已修复。** 所有 D3D12 探针退出码均为 **0**（此前除
> `--backend-probe` 外全部是 2173）。验收脚本里那条"容忍 2173"的放行
> 也已撤销 —— 留着它，回归会以 `[KNOWN]` 的形式静默通过。

## 根因

**`EndFrame` 的 fence Signal 在 Present 之前，所以 `WaitIdle()` 从来不覆盖 Present。**

`EndFrame` 的顺序是「提交 → **Signal** → Present」。那个顺序本身是**正确的**，
代码里也写明了理由：

> Signal 记录的是"这个 slot 的 GPU 工作到哪了"。放在 Present 之前，
> BeginFrame 等待本 slot 时就不会顺带把呈现也等了 —— 呈现本身带延迟
> （尤其开了 vsync），等它会让 CPU 被无谓地拖住，N-buffering 的
> CPU/GPU 重叠就白做了。

代价是：**我们的 fence 永远不覆盖 Present。**

而 `Present` 是 DXGI 的操作，**它同样引用后备缓冲**。所以 `WaitIdle()`
返回时，Present 的内部收尾可能仍在进行；紧接着销毁交换链，DXGI 释放
后备缓冲时看到"资源仍在使用"，报 CORRUPTION 并**直接终止进程**
（退出码 2173 = 0x0000087D，没有任何可读错误）。

## 修法

`D3D12Device::DrainQueue()` —— 在 Present **之后**再 Signal 一次并等待：

```cpp
const uint64_t signal_value = m_next_fence_value++;
m_command_queue->Signal(m_frame_fence.Get(), signal_value);
m_frame_fence->SetEventOnCompletion(signal_value, m_fence_event);
WaitForSingleObjectEx(m_fence_event, INFINITE, FALSE);
```

**为什么这样就够了**：`ID3D12CommandQueue::Signal` 是**队列有序**的 ——
它排在已经入队的 Present 之后。所以这一次 Signal 完成，就意味着队列
前面的东西（包括 Present）都已经处理完。

调用点是 `ReleaseBackBufferReferences()` 的开头，而那是
`ResizeSwapChain` 与 `DestroySwapChain` **共用**的入口 —— 放在共享入口里，
"排空"就不可能只在其中一条路径上生效。

它与 `WaitIdle()` 的分工是**互补的，缺一不可**：

| | 覆盖 |
|---|---|
| `WaitIdle()` | 我们自己的 fence —— 提交的命令执行完了 |
| `DrainQueue()` | 队列排空 —— **包括 Present** |

## 这条缺陷为什么这么难查（值得留下）

排查过程中"看起来都排除了"的原因，是**测量位置错了**：

| 被排除的假设 | 为什么它其实是错的 |
|---|---|
| "后备缓冲被别人多握着" | 引用计数**实测干净**（= 2）。而这个测量足以让人相信"释放侧没问题"，于是把注意力引向别处 —— 但真正缺的不是"释放引用"，而是**等待** |
| "销毁时还有 Present 在飞" | 这条**是对的**，但第一次试的方向是 DXGI 的 frame-latency waitable object，加了它之后 reset 反而崩得更早、resize 也坏了，于是它被当成"排除掉了"。实际上问题在**用什么手段等**，不在于"要不要等" |
| 九个"次序"方向的假设 | 全都是在"谁先谁后"上试。而缺陷不在次序里，在一个**从来没被等过的操作**上 |

> **教训：把"某个方向试过、失败了"当成"这个方向被排除了"，是危险的。**
> 需要区分"这个方向错了"与"这次的手段不对"。

## 参考：当年留下的排查记录

下面是缺陷存在期间的原始记录，保留下来是因为**过程本身有价值** ——
它记录了一个真实缺陷如何被九个错误的假设反复挡住。


## 2026-09 更新：崩溃点已精确锁定，并排除了两大方向

这一轮拿到了之前没有的东西，先把**结论**放前面：

### 崩溃点：`chain.reset()` 内部

在 `D3D12Device::Shutdown` 的每一步之间插了 `stderr + fflush` 探针，
最后一条输出就是崩溃位置：

```
[shutdown] ENTER
[shutdown] 1. WaitIdle done
[shutdown]    1b. closing list / resetting allocator      ×2
[shutdown] 1b. all frame slots closed + allocators reset
[shutdown] 2a. draining retire queue (this is where the swap chain dies)
[shutdown]     2a-i. about to run one retired deleter
                          <- 之后没有任何输出
```

`2a-i` 与 `2a-ii` 之间只隔一个 `deleter()`，而那个 deleter 就是
`chain.reset()`。所以**崩溃发生在交换链析构本身**，不在我们代码的其它位置。

### 新拿到的测量：销毁那一刻后备缓冲的引用计数是干净的

在释放完纹理池条目之后、`chain.reset()` 之前直接量：

```
[RHI][D3D12] DestroySwapChain: back_buffer[0] refcount=2 (2 means clean)
[RHI][D3D12] DestroySwapChain: back_buffer[1] refcount=2
[RHI][D3D12] DestroySwapChain: back_buffer[2] refcount=2
```

计数 2 = `GetBuffer` 的一次 + 探针 `AddRef` 的一次，也就是**没有别人握着**。

> 这是本项目第一次在**销毁路径**上拿到这个数（之前只在 resize 路径上量过）。
> 它把"谁还握着引用"从猜测变成了数字。

### 因此被排除的两个方向

| 方向 | 怎么排除的 |
|---|---|
| **"后备缓冲被别人多握着"** | 引用计数实测 = 2（干净）。所以下面那九个"次序"方向的假设，以及任何"某个对象忘了解引用"的假设，都不是本次的原因 |
| **"销毁时还有 Present 在飞"**（本文档下面「当年的『下一步』清单」第 4 条） | 试过加 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` + `SetMaximumFrameLatency(1)` + 销毁前 `WaitForSingleObject`。**等待成功返回**（没有超时），崩溃点不变。而且它还**弄坏了 resize 路径**，已完整撤回 |

### 顺带修好的一个真缺陷（它不是本次崩溃的原因）

`DestroySwapChain` **从不释放纹理池里那三个后备缓冲条目** ——
那段代码只写在 `ResizeSwapChain` 里，而 `rhi_clear` 这类程序从不 resize，
所以那条路径上的同一个缺陷没有任何东西去暴露它。

后果：后备缓冲的引用活到**设备析构**，比交换链本身还晚。
修法是提取 `ReleaseBackBufferReferences()`，两处共用一份"释放引用清单"。

证据是 `rhi_clear` 打印的资源统计（这个数字以前根本看不到，见下）：

```
[clear] live_buffers=0 live_textures=0 pending_retire=1
```

**但这个修复并没有解决退出崩溃** —— 引用计数在它之后才是干净的，
而崩溃依旧。两件事必须分开记，否则下一个人会以为修完了。

### 还发现的第二个诊断缺陷

`rhi_clear.cpp` 里 `"shutting down"` 与 `"live_buffers="` 两条 `printf`
**没有 `fflush`**，而它们恰好落在会崩的拆除路径上 —— stdout 是块缓冲，
进程被 D3D12 运行时直接终止时缓冲区内容整个丢掉。

实测后果：排查时看到的最后一条输出是**第 900 帧的 FPS**，一个完全无害的
位置。而"这两条到底打没打出来"恰恰是判断"崩溃在 `DestroySwapChain`
之前还是之后"的唯一依据。已补 `fflush`。

> 与下面"崩溃形态"一节里那条教训是同一件事：
> **崩溃路径上的输出必须显式刷新。**

### 当时列的三个候选方向 —— 最后都不是答案（留档）

这一节写在根因找到**之前**。保留它是因为**三个候选全错**，而错法各有各的
教育意义 —— 比只留下正确答案更有用。

| 当时的候选 | 后来怎样 |
|---|---|
| **描述符堆的生命周期** —— RTV 描述符是否真的被释放 | **不是原因。** 堆在 `ReleaseBackBufferReferences` 里被 `Reset()`，而根因根本不在这里 |
| **`ID3D12CommandQueue` 与交换链的绑定交叉** —— 队列在第 ⑤ 步才释放，交换链在第 2a 步就析构 | **不是原因。** 那个交叉确实存在，但它是无害的：DXGI 在交换链析构时不依赖队列存活 |
| **对照官方 `D3D12HelloTriangle`** | **没做，也不需要了。** 真正有用的不是对照样例，而是 `Shutdown` 逐步探针 —— 它一次就把范围压到一行 |

**三个候选的共同错法**：它们都在"**谁持有引用**"这个方向上找。
而真正缺的是"**少等了一次 Present**" —— 问题不在持有者，在**时序**。

> 一条可复用的教训：当"引用计数已经干净"而崩溃仍在时，
> 该换的是**问题的类别**，而不是继续在同一类里加候选。
> 当时那一轮我已经量出 `refcount=2`（干净），却还在列"谁持有"的候选。

---

## 崩溃形态

```
exit code 2173 = 0x0000087D
```

**没有任何可读错误信息。** D3D12 运行时在 `FinalRelease` 里直接抛异常终止进程，
不是 `HRESULT` 返回，所以：

* 我们自己的 `FAILED(hr)` 检查抓不到它
* 调试层的 `InfoQueue` 里读不到消息（进程已经死了）
* `printf` 的输出会丢（stdout 是块缓冲）—— 排查时必须换成 `stderr` + `fflush`

崩溃转储在 `%LOCALAPPDATA%\CrashDumps\rhi_probe.exe.*.dmp`，用 cdb 分析：

```bat
"C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe" ^
    -z "%LOCALAPPDATA%\CrashDumps\rhi_probe.exe.<pid>.dmp" -c "kb 24; q"
```

## 转储栈（两个位置，同一个根因）

### 位置 A：交换链重建

```
dxgi!CDXGISwapChain::DestroyBackBuffers
dxgi!CDXGISwapChain::ResizeBuffers
rhi_probe!Daedalus::RHI::D3D12Device::ResizeSwapChain
```

### 位置 B：交换链析构 / 设备关闭

```
dxgi!CDXGISwapChain::DestroyOwnedBuffer
dxgi!CD3D12Resource::~CD3D12Resource
D3D12Core!CLifetimeTracker::DestroyOwnedObject
d3d12!NOutermost::CDeviceChild::FinalRelease      <- 在这里抛异常
D3D12Core!CLifetimeTracker::DestroyOwnedObject
dxgi!CD3D12Resource::~CD3D12Resource
dxgi!CDXGISwapChain::DestroyBackBuffers
```

带调试层时同一栈上还有：

```
D3D12SDKLayers!NDebug::CDeviceChild<ID3D12CommandAllocator>::VerifyNotInUse
D3D12SDKLayers!NDebug::ReportCorruption
```

**共同点**：释放后背缓冲时，仍有**设备子对象**引用它。调试层版本点名是
`ID3D12CommandAllocator`。

## 已排除的假设（都实测过，别再试）

| 假设 | 验证方式 | 结果 |
|---|---|---|
| 窗口句柄不是真 HWND | `hwnd_probe` | **是真的，但曾经不是** —— 见下面的「已修复的两个真 bug」 |
| 后备缓冲引用没释放 | 在 resize 前 `back_buffer.Reset()` | ❌ 仍崩 |
| 命令列表停在录制状态 | 按 `is_open` 状态 `Close()` | ❌ 仍崩 |
| 命令分配器未回收 | 改成「只 Reset 不释放」 | ❌ 仍崩 |
| RTV 描述符堆持有引用 | resize 前释放堆、之后重建 | ❌ 仍崩 |
| 缺少 `WaitIdle` | 在释放前调用 | ❌ 仍崩 |
| 顺序问题：交换链先于分配器释放 | 调整为「先回收分配器再放交换链」 | ❌ 仍崩 |
| DXGI 调试工厂标志太严格 | 移除 `DXGI_CREATE_FACTORY_DEBUG` | ❌ 仍崩 |
| 调试层过于严格（release 下没问题） | `Daedalus_NO_VALIDATION=1` 关掉调试层 | ❌ **仍崩** → 证明是真实的 API 违规 |
| 释放顺序：交换链先于分配器 | 调整为「先回收分配器再放交换链」 | ❌ 仍崩 |

最后一条很关键：**关掉调试层也一样崩**，所以这不是"验证层在挑刺"，
而是真的违反了 D3D12 的某个约束。

### 决定性的一组对照实验（三种顺序全部失败）

这是最关键的一组结果 —— 它排除了"顺序问题"这个方向本身：

| 尝试 | 做法 | 崩溃点 |
|---|---|---|
| **A** | 先**彻底释放**命令分配器（`ComPtr::Reset()` + 清空容器），再收割退役队列 | 在 `allocator.Reset()` 处**立刻**崩 |
| **B** | 只 `Reset()` 分配器、让它继续存活，再收割退役队列 | 崩在后面（交换链释放时 / 设备关闭时）|
| **C** | 完全不碰分配器，让交换链先释放 | 同样崩 |

**三种顺序全部失败，且崩溃点都落在同一族 API 上。** 这意味着问题不是
"谁先谁后"，而是交换链的释放路径与命令分配器之间存在某种
DXGI/D3D12 层面的交互，任何一种排法都会踩到对方。

附带一个反直觉的观察：**A 比 B 更早崩**。也就是说"顺手把分配器释放掉"
反而会让问题提前暴露 —— 保持分配器存活（B）能多跑一段。

### 另一个被排除的方向：不是"Present 未被 fence 覆盖"

曾怀疑 `WaitIdle()` 只等我们自己 `Signal` 的 fence，而 `Present` 是 DXGI
内部操作、不经过我们的 fence，所以"等 GPU 空闲"可能没覆盖 Present 的收尾。
在关闭序列里插入了**第二次** `WaitIdle()`（见 `Shutdown` 第 ④ 步），无效。

## 已修复的两个真 bug（这两个是本轮的实际收获）

### 1. `GetNativeWindowHandle()` 返回的不是 HWND

`glfw3native.h` 只在 `GLFW_EXPOSE_NATIVE_WIN32` **已定义**时才声明
`glfwGetWin32Window`。那个宏必须在 include 之前自己定义 —— 该头文件里那段
`#if defined(_WIN32) && defined(GLFW_WIN32)` 形式的自动判断永远不会成立，
因为 `GLFW_WIN32` 是 **CMake 变量**、不是预处理器宏。

漏掉它的后果：走进 `#else` 分支，把 `GLFWwindow*` 当 HWND 交出去。
DXGI 收到非法句柄后返回 **`E_ACCESSDENIED (0x80070005)`** ——
而不是任何一句"无效 HWND"。这个误导性让排查绕了很多弯。

修法：在 `glfw_window.hpp` 里、include `glfw3native.h` 之前定义它。
验证工具：`build\bin\hwnd_probe.exe`。

### 2. 帧生命周期（见设计文档 4.5 节）

命令列表必须每帧创建、帧末释放，不能跨帧存活。原因是
`ID3D12CommandAllocator::Reset` 只在"仍有命令列表在录制并引用它"时返回 `E_FAIL`。

## 当年的"下一步"清单 —— 第 4 条就是答案（这一段值得单独读）

四条建议里，**第 4 条是对的**：

> 4. **一个更可能的方向**：是不是 `m_command_queue` 里还有未完成的 Present？
>    `WaitIdle` 等的是**我们自己 Signal 的 fence**，而 Present 是 DXGI
>    内部的操作，不经过我们的 fence。
>    加一次 `m_command_queue->Signal()` + 等待，或者用
>    `IDXGISwapChain3::GetFrameLatencyWaitableObject` 试试。

诊断完全正确 —— 至少**前半句**是。而最终的修法就是
`D3D12Device::DrainQueue()`：**加一次 Signal + 等待**。

**它是怎么被错过的**：那一句写的是"A **或者** B"，而 B
（frame-latency waitable object）在一次尝试里弄坏了 resize 路径，
于是整个第 4 条被当作"试过了、不行"划掉。**而 A 从来没被单独试过。**

> **教训：把两个候选写成一个"或者"，会让其中一个的失败连坐另一个。**
> 当一组候选中有一个失败时，要问的是"**这一个**为什么失败"，
> 而不是"这个方向不行"。
>
> 这也与本文件 `## 这条缺陷为什么这么难查` 里那条元教训是同一件事，
> 只是那次记的是"方向 vs 手段"，这次记的是"**并列候选的连坐**"。

**为什么 A 能成而 B 不成**：它们等的是不同的东西。

| | 等什么 | 结果 |
|---|---|---|
| A：`Signal()` + 等待 | 队列**有序** —— 排在已入队的 Present 之后 | ✅ 等到它就等于等到 Present 收尾 |
| B：frame-latency waitable object | 一整套 DXGI 帧队列语义（需要创建时的 flag、会改变帧排队行为） | ❌ 副作用波及 resize |

**A 更简单，而且不需要任何额外的 DXGI flag** —— 这一点当时就写在建议里了
（"加一次 Signal + 等待"），只是被 B 的失败盖住了。

## 其余三条（留档，都未采用）

1. **对照官方样例。** 一直没做，最后也不需要了 —— 真正有用的是
   `Shutdown` 逐步探针，它一次就把范围压到一行。
2. **二分法定位持有者。** 未采用。而且事后看方向就错了：引用计数实测是
   干净的（`refcount=2`），"持有者"根本不存在。
3. **怀疑谁持有了后备缓冲。** 同上，未采用。

## 当前状态（2026-10-17）

> **下面两节是「历史（2026-09 修复前）」的记录，保留用于复盘。当前状态以本节为准：**
>
> * resize **默认就走**（`--swapchain-probe` 不再躲在开关后面）；要关掉它用 `Daedalus_NO_RESIZE=1`。
>   `Daedalus_RESIZE=1` 现在只被读取后丢弃（保留名字是为历史记录）。
> * `run_m2_acceptance.ps1` 已**删除 2173 容差**：命中即 `[FAIL]`（报告 "the DXGI teardown crash is BACK"），
>   不再按 `[KNOWN]` 放行。
> * `--swapchain-probe` 两后端各 **6 条断言**通过（2026-10-17 基线实测）。
> * 2173 拆除崩溃的根因与修法见本文开头；修法是 `D3D12Device::DrainQueue()`。

## 历史（2026-09 修复前）：当时可用的能力

| 能力 | 状态 |
|---|---|
| 交换链创建（flip model / 3 缓冲 / RTV 堆） | ✅ 已验证 |
| 后备缓冲取用与句柄化 | ✅ 已验证 |
| `Transition` / `SetRenderTargets` / `ClearRenderTarget` | ✅ 已验证 |
| `Present`（含 `DEVICE_REMOVED` / `OCCLUDED` 分类处理） | ✅ 已验证 |
| 长时间运行（1000 帧 @120 FPS） | ✅ 已验证 |
| 写入顺序与 viewport/scissor | ✅ 已验证 |
| **交换链重建（resize）** | ❌ 崩溃。默认被 `Daedalus_RESIZE=1` 环境变量挡住，不阻塞探针的其余部分 |
| **干净退出（销毁交换链后关设备）** | ❌ 崩溃，退出码 2173 |

**渲染能力是完整的。** 崩溃只发生在拆除路径上 ——
对"能不能画出东西"没有影响，但对"能不能可靠退出/拖窗口"有影响。

## 历史（2026-09 修复前）：当时的处理方式

* `rhi_probe --swapchain-probe` 默认**跳过** resize（用 `Daedalus_RESIZE=1` 才跑）。
  理由：让一个已知会崩的步骤挡住整个探针，会让"其它部分是否正常工作"
  这个更有用的问题失去答案。
* `run_m2_acceptance.ps1` 把退出码 2173 标成 `[KNOWN]` 而不是 `[FAIL]`，
  但仍然要求渲染路径全部通过 —— 不是放水。
* `rhi_clear` 会跑满 1000 帧、正常渲染，只在进程退出时崩。

**对开发迭代的实际影响**：几乎没有。改完代码直接重跑即可；
只有在需要"拖窗口"或"优雅退出"时才会遇到。
