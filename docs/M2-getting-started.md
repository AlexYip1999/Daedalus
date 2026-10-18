# M2 开工指南：命令提交 + 交换链 + N-buffering

> ## ⚠️ 这是一份**历史文档**（2026-09 标注）
>
> **M2 早已完成，本文的"开工"部分（§1「你要实现的东西」、§4 验收标准）
> 已经执行完毕，不再是待办。**
>
> 保留它的理由是 §2（六个必撞的坑）、§3（分配器与命令列表的生命周期）、
> §5（黑屏调试决策树）—— 那几节讲的是 **D3D12 本身的性质**，不会因为
> 里程碑做完而失效。
>
> **"下一步做什么"见 `docs/roadmap.md`。**
>
> 下面这段状态表此前列着两处"❌ 崩溃"，两处都已修（见下面的更正）。

## 当前状态（已更新）

| 能力 | 状态 |
|---|---|
| 交换链创建（flip model / 3 缓冲 / RTV 堆 / Alt+Enter 已关） | ✅ |
| `Transition` / `SetRenderTargets` / `ClearRenderTarget` | ✅ |
| `Present`（含 `DEVICE_REMOVED` / `OCCLUDED` 分类处理） | ✅ |
| 长时间运行：**1000 帧 @120 FPS，清屏色随时间变化** | ✅ |
| 交换链重建（resize） | ✅ **已修** —— 而且现在**默认就跑**，不在开关后面 |
| 干净退出（销毁交换链后关设备） | ✅ **已修**（此前退出码恒为 `2173`） |

> **那两处崩溃的根因与本文原先的猜测不同。** 症状出现在拆除路径，
> 原因却在**帧的收尾**：`EndFrame` 在 Present **之前** Signal fence，
> 于是 `WaitIdle()` 从来没有覆盖 Present —— 而 Present 同样引用后备缓冲。
> 修法是 `D3D12Device::DrainQueue()`（Present 之后再 Signal 一次，
> 利用 Signal 的队列有序性）。
>
> 完整记录在 [`known-issue-dxgi-teardown.md`](known-issue-dxgi-teardown.md)
> —— 标题已从"未解决"改为"已解决"。**那条元教训值得单独读**：
> 当年那份"下一步候选"里，第 4 条的"Signal + wait"正是答案，
> 而它的措辞"A **或** B"让 A 在 B 失败时被一起丢掉了。

**先做这一件事：肉眼看一次 `build\bin\rhi_clear.exe`。** 它应该弹出一个窗口，
里面的颜色平滑变化，跑满 1000 帧后关闭。这验证的是 M2 唯一无法自动化的那部分。
自动化部分跑 `run_m2_acceptance.ps1`（见 §0）。

实现代码在：
* `rhi/d3d12/d3d12_swapchain.cpp` —— 交换链生命周期与句柄解析（新增）
* `rhi/d3d12/d3d12_command_list.cpp` —— `Transition` / `SetRenderTargets` / `Clear`
* `rhi/d3d12/d3d12_device.cpp` —— `EndFrame` 里的 Present 与关闭序列

---

## 0. 先跑一遍现状，确认基线

```bat
scripts\build_win.bat
build\bin\rhi_probe.exe --swapchain-probe
powershell -File engine\test\run_m2_acceptance.ps1 -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
```

`run_m2_acceptance.ps1` **曾经**把已记录的拆除崩溃标成 `[KNOWN]` 而不是失败。
**那条容忍已经撤销**：现在崩溃会让脚本 FAIL 并打印
`the DXGI teardown crash is BACK`。同时"退到 900 帧也算过"那条兜底也删了 ——
两者都是"不会失败的检查"，而它们要盖住的那个故障已经不存在。

### M3 的前置条件已经就绪

着色器编译链路已经搭好并**实测验证过**：

```
[shader-probe] triangle.vert.hlsl.dxil   3540 bytes  format=DXC container
[shader-probe] OK: PSO created from UNSIGNED DXIL -- the driver accepts it.
```

* `engine/shader/hlsl/*.hlsl` 在构建期由 `dxc` 编译成 `build/shader/*.dxil`
* **不需要 `dxil.dll`**，也不需要 `-Vd` —— 三条猜测都实测过了
* 产物格式是 DXC 容器（magic `DXBC`），不是裸 DXIL

细节见 `engine/shader/README.md`。

---

## 1. 你要实现的东西

**脚手架已经写好了**：`engine/test/rhi_clear.cpp` —— 窗口创建、设备创建、
主循环、计时与帧统计、退出清理，以及**完整的一帧录制调用序列**（转状态 → 设目标
→ 清屏 → 转回呈现）。跑 `build\bin\rhi_clear.exe` 现在会打印：

```
[clear]  M2 NOT IMPLEMENTED YET
[clear]  CreateSwapChain returned an invalid handle.
[clear]  Running in HARNESS-ONLY mode: ... This proves the plumbing
[clear]  works; it does NOT prove M2 works.
```

**你要写的是后端部分**，全部在 `rhi/d3d12/` 里，每个函数都有带文档指引的 TODO：

| 顺序 | 函数 | 文件 |
|---|---|---|
| 1 | `CreateSwapChain` | `d3d12_resources.cpp` |
| 2 | `GetCurrentBackBuffer` | 同上 |
| 3 | `Transition` | `d3d12_command_list.cpp` |
| 4 | `SetRenderTargets` | 同上 |
| 5 | `ClearRenderTarget` | 同上 |
| 6 | `EndFrame` 里接上 `Present` | `d3d12_device.cpp` |
| 7 | `ResizeSwapChain` / `DestroySwapChain` | `d3d12_resources.cpp` |

建议就按这个顺序做，**每做完一个就重跑一次 `rhi_clear.exe`** ——
`GetCommandList` 那套帧生命周期已经验证过了，剩下的每一步都能独立观察：

* 做完 1 → `M2 NOT IMPLEMENTED YET` 消失，进入正常帧循环（但屏幕还是黑的，
  因为还没 Present）
* 做完 1–6 → 屏幕出现颜色
* 做完 7 → 拖窗口不崩

这个顺序不是随便排的：它让每一步都有一个可观察的中间结果，
而不是"写完一大堆然后一次性调试"。

---

## 1.5 验收：跑脚本，别靠眼睛

```bat
powershell -File engine\test\run_m2_acceptance.ps1 ^
    -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
```

或者只想快速看后端实现到哪一步了：

```bat
build\bin\rhi_probe.exe --swapchain-probe
```

### 交换链探针：M2 里唯一可自动化的那部分

`--swapchain-probe` 用**隐藏窗口**跑通全链路，不需要你盯着屏幕：

```
[swapchain-probe] window native handle is non-null               ok
[swapchain-probe] CreateSwapChain returned a valid handle        ok
[swapchain-probe] rendered all frames without a hard failure     ok
[swapchain-probe] ResizeSwapChain returned without crashing      ok
[swapchain-probe] rendered a frame after resize                  ok
[swapchain-probe] OK: create -> clear -> present -> resize -> destroy all passed
```

每一行是一个单独的步骤，**失败的那一行会直接告诉你是哪一步**——
渲染问题的排查成本主要来自"不知道该怀疑哪一步"。现在：

* `CreateSwapChain returned a valid handle` 失败 → 交换链没建出来
* `rendered all frames` 失败 → 状态转换 / SetRenderTargets / Clear / Present 有问题
* `ResizeSwapChain` 之后那步失败 → 释放顺序不对（`WaitIdle` → 释放后备缓冲 → `ResizeBuffers`）

**为什么隐藏窗口也能验证交换链**：交换链的创建与渲染完全不依赖窗口可见性——
不可见只是没人能看到 Present 的内容。而 DXGI 要的是一个**真实 HWND**，
`GLFW_VISIBLE=FALSE` 仍然会真实创建窗口，所以句柄有效。
唯一无法自动化的是"肉眼确认颜色在变"，那一步留给 `rhi_clear`。

### 完整的验收脚本检查什么

`run_m2_acceptance.ps1` 会检查：交换链探针全过、能跑满 1000 帧、
**后端 stub 不再被命中**、交换链真的创建了、没有 `hr=0x` 失败、
调试层无 `D3D12 ERROR`、清屏色随时间变化、退出时无资源泄漏。

**为什么这个脚本是独立的、没有挂进 `build_win.bat`**：
`rhi_clear` 现在就能跑满 1000 帧并干净退出——**因为它什么都没画**。
把这种"通过"当成 M2 验收，就是造了一条不会失败的检查。
（这个项目已经栽过三次：`grep` 版本边界检查静默不跑、PowerShell 编码问题、
`build_win.bat` 把探针输出丢进 `nul` 再打印 OK。）

脚本里还有一条 `[SKIP] clear colour varies -- meaningless without a swapchain` ——
同一个道理：脚手架每帧都在算颜色值，跟有没有渲染无关，所以在交换链存在之前
这条检查没有意义。

---

## 2. 必须自己撞一次的坑（按撞到的概率排序）

### 2.1 flip model 只接受 `B8G8R8A8_UNORM`

`DXGI_SWAP_EFFECT_FLIP_DISCARD` 不接受 `DXGI_FORMAT_R8G8B8A8_UNORM` 作为后备缓冲格式。
用错的表现是 `CreateSwapChainForHwnd` 返回 `DXGI_ERROR_INVALID_CALL`，
而错误信息**不会告诉你是格式问题**。

`SwapChainDesc::format` 的默认值已经设成 `B8G8R8A8_UNORM`，照着用就行。
`RTV` 格式必须与它一致。

### 2.2 `CreateSwapChainForHwnd` 的第一个参数是命令队列，不是设备

```cpp
factory->CreateSwapChainForHwnd(
    m_command_queue.Get(),   // ← 命令队列。DXGI 需要它来调度呈现
    static_cast<HWND>(desc.native_window),
    &swap_chain_desc, nullptr, nullptr, &swap_chain);
```

传设备进去会编译失败（类型不符），这还算好的；真正坑的是有些人绕道
`D3D12CreateDevice` 的其它重载。

### 2.3 必须关掉 Alt+Enter 全屏

```cpp
factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
```

不关的话，Alt+Enter 会绕过你的 resize 逻辑直接改交换链，
表现是「按了 Alt+Enter 之后画面卡死或崩溃」，而且调试层不报错。

### 2.4 每一帧都要把后备缓冲转回 `PRESENT`

这是新手最经典的一帧错误，而且症状有欺骗性：

```
帧 0：后备缓冲初始状态 PRESENT -> 转 RENDER_TARGET -> 清屏 -> 转回 PRESENT -> Present   ✅
帧 1：转 RENDER_TARGET ... 如果忘了最后转回 PRESENT
      -> 下一次 Present 时资源状态是 RENDER_TARGET
      -> **第一帧正常、第二帧黑屏**
```

「第一帧正常、之后黑屏」这个症状基本可以直接锁定为状态转换问题。
反过来，如果你看到「第一帧就黑」，那更可能是 PSO 或 viewport 的问题。

### 2.5 `ResizeBuffers` 之前必须 `WaitIdle()`

交换链重建时，所有后备缓冲的引用都必须已经释放。做法：

```cpp
WaitIdle();                              // 等 GPU 停下
for (auto& bb : m_back_buffers) bb.Reset();  // 释放自己持有的后备缓冲引用
m_rtv_heap.Reset();                      // RTV 描述符也要重建
swap_chain->ResizeBuffers(...);
```

漏掉任何一个都会让 `ResizeBuffers` 返回 `DXGI_ERROR_INVALID_CALL`。

### 2.6 staging 缓冲要延迟释放

上传用的 `UPLOAD` 堆缓冲**必须等 GPU 用完才能释放**。立即 `Release()` 是
最经典的一类 use-after-free，而且往往在几十帧之后才崩，看起来毫不相关。

用现成的机制：

```cpp
RetireObject([buffer]() mutable { buffer.Reset(); });
```

它的语义是「第 N 帧请求销毁的资源，在第 N + frames_in_flight 帧的 fence
通过后真正释放」—— 不需要你自己发明任何东西。

---

## 3. 一个已实测确认的 D3D12 陷阱：分配器与命令列表的生命周期

**这一条你在 M2 会直接受益，因为它已经替你踩过了。**

### 现象

早期实现里，每个 frame slot 长期持有一个 `ID3D12CommandAllocator` +
一个 `ID3D12GraphicsCommandList`，每帧 `Reset` 复用。看起来是最标准的写法。
但只要出现过一次误用（`End()` 先于 `Begin()`，或者 `Begin()` 之后忘了 `End()`），
那个 slot 的分配器就**永久无法再 Reset**，恒返回 `E_FAIL`（`0x80004005`），
而且：

* `GetDeviceRemovedReason()` 返回 `S_OK` —— 设备没坏
* 没有任何 D3D12 调试层错误 —— 验证层也不认为有问题
* 报错信息完全指不到真正的原因

排查过程本身就是教训：失败的 slot 在**后续帧**才报错，与触发它的那一帧隔了两帧。

### 根因

MS 文档对 [`ID3D12CommandAllocator::Reset`](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset) 的原文：

> This method returns **E_FAIL if there is an actively recording command list referencing the command allocator.**

命令列表一旦停在「打开（正在录制）」状态，它的分配器就不能重置。
而误用路径恰好会让列表停在打开状态（我们的 `EndFrame` 兜底会替它 `Close()`，
但如果 `End()` 先于 `Begin()` 被拒绝，列表就一直是打开的了）。

### 现在的结构（不要改回去）

```
BeginFrame()      等本 slot 的 fence -> 收割退役队列
                  -> Reset 分配器          ← 此时不可能有列表引用它
                  -> 释放上一帧的列表指针、清录制状态标志

GetCommandList()  按需 CreateCommandList（绑定到本帧的分配器）

EndFrame()        关掉仍打开的列表（报错提示忘了 End）
                  -> 有内容就 ExecuteCommandLists
                  -> 无条件 Signal fence    ← 不在条件分支里
                  -> 释放本帧的命令列表与包装对象   ← 关键
                  -> 推进 frame slot
```

**核心原则：分配器与命令列表的绑定生命周期严格限制在单帧内，绝不跨帧存活。**

代价是每帧一次 `CreateCommandList`（微秒级）；收益是上面那个失败模式
在结构上不可能发生。

### 为什么 `Signal` 要无条件执行

fence 值必须单调递增才有意义 —— 它就是「本 slot 最后一次被用是何时」的记录。
如果跳过的帧不推进它，`BeginFrame` 里的等待判断就失去依据。

一帧一次 `Signal` 的开销可以忽略；把 `Signal` 塞进条件分支里省下的那点开销，
换来的是难以复现的时序 bug。不划算。

### 你现在能看到的证据

`engine/test/run_selftest.ps1` 里有三条负向断言盯着这个：

```
[OK]   no allocator Reset failure (misuse left device usable)
[OK]   no command list Reset failure
[OK]   no CreateCommandList failure
```

**如果你在 M2 里改动帧生命周期，先跑这个脚本。** 它会在一秒内告诉你
「误用之后设备还能不能继续用」。

---

## 4. 验收标准

| # | 标准 | 怎么验证 |
|---|---|---|
| 1 | 屏幕出现随时间变化的清屏颜色 | 肉眼看 |
| 2 | 拖窗口不崩、不泄漏 | 拖几次，然后 `--dump-alive-resources`（M4 才有）看是否残留 |
| 3 | 连续运行 ≥ 1000 帧无错误输出 | 让程序跑一会儿，stderr 应为空 |
| 4 | D3D12 调试层无 `D3D12 ERROR` | 调试层已默认开启，直接看输出 |
| 5 | `rhi_probe` 与 `run_selftest.ps1` 仍然通过 | 回归 |
| 6 | `DaedalusRHIBoundaryCheck` 仍然通过 | 构建时自动跑 |
| 7 | RenderDoc 能抓到一帧并看到 Clear + Present | 建议做一次 —— 它会让你对「一帧到底发生了什么」有具体认识 |

第 3 条容易被忽略但很重要：**能跑 5 帧和能跑 1000 帧是两件不同的事。**
N-buffering 的 bug 往往在几十帧后才暴露（资源被复用、句柄被覆盖）。

---

## 5. 调试决策树：黑屏怎么办

按这个顺序排查，每一步都能排除一大片可能：

```
黑屏
├─ 调试层有没有报 D3D12 ERROR？
│   ├─ 有 → 先修它。不要跳过，调试层的报错几乎总是真问题
│   └─ 无 → 继续
├─ Present 的返回值是什么？
│   ├─ DXGI_ERROR_INVALID_CALL → 后备缓冲状态不对（见 2.4）
│   ├─ DXGI_STATUS_OCCLUDED     → 窗口被遮挡，正常
│   └─ S_OK 但屏幕黑 → 继续
├─ 是「第一帧就黑」还是「第一帧正常、之后黑」？
│   ├─ 第一帧正常、之后黑 → 99% 是状态转换漏了转回 PRESENT（见 2.4）
│   └─ 第一帧就黑 → 继续
├─ ClearRenderTarget 被调用了吗？
│   ├─ 没有 → 检查命令列表的录制顺序
│   └─ 有 → 继续
├─ SetRenderTargets 时有没有同时设置 viewport 和 scissor？
│   ├─ 没有 → 就是它。**它们属于命令列表状态，不属于 PSO**，
│   │          忘记设置的表现是「什么都没画出来」且调试层不报错
│   └─ 有 → 继续
└─ 用 RenderDoc 抓一帧，看 RTV 的内容和 Draw call 的时机
```

---

## 6. 做完之后

```bat
powershell -File engine\test\run_m2_acceptance.ps1 -ClearExe build\bin\rhi_clear.exe
powershell -File engine\test\run_selftest.ps1 -Probe build\bin\rhi_probe.exe
```

两个都要过。然后把一个截图发我 review。我会按这个顺序看：

1. `DaedalusRHIBoundaryCheck` 是否仍然通过（后端类型有没有泄漏到公共层）
2. `run_selftest.ps1` 的负向断言是否仍然通过（帧生命周期有没有被改坏）
3. `BeginFrame` / `EndFrame` 里 **fence 的等待对象**对不对 ——
   应该等「本 slot 的上一帧」，而不是「最新一帧」。等最新一帧会让 CPU 被 GPU
   完全串行化，N-buffering 就白做了
4. 状态转换有没有遗漏转回 `PRESENT`
5. `ResizeSwapChain` 的释放顺序（`WaitIdle` → 释放后备缓冲引用 → `ResizeBuffers`）
6. `Present` 的返回值处理 —— 至少要检测 `DXGI_ERROR_DEVICE_REMOVED`
   并明确报错，而不是静默忽略

然后进 M3：PSO + 三角形。**着色器编译链路已经验证过了，M3 可以直接开始写着色器与 PSO。**
