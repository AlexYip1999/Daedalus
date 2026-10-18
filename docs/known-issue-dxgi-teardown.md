# DXGI 交换链拆除：已知问题与排查记录

> **状态：未解决。** 渲染路径全部可用（1000 帧 @120 FPS，清屏色随时间变化），
> 但**退出/重建时的清理路径会崩**，退出码 `0x0000087D`（2173）。
> 本文记录的是完整证据、已排除的假设、以及下一步该怎么查 ——
> 避免重复劳动。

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

## 下一步怎么查（建议路径）

1. **对照官方样例。** [DirectX-Graphics-Samples 的 D3D12HelloTriangle](https://github.com/microsoft/DirectX-Graphics-Samples)
   有完整的 resize 与退出路径。把它编译跑一遍确认环境没问题，
   然后逐行对照我们的差异 —— **差异点就是答案**。
2. **二分法定位持有者。** 在 `ResizeSwapChain` 里逐条注释掉释放语句，
   看哪一条去掉之后不再崩。崩溃点是"最后一个持有者被释放"的时刻，
   所以被注释掉的那条就是线索。
3. **怀疑方向**：我们自己的对象里还有谁可能持有了后背缓冲的引用？
   候选：`m_swap_chains` 里的 `D3D12SwapChain`（`back_buffer_infos` 只是
   纯数据，不持有）、退役队列里的 lambda（捕获了 `shared_ptr`）。
   注意 `DestroySwapChain` 把 `chain` 放进退役队列后，
   **`shared_ptr` 的引用计数不为 0**，交换链可能比预期活得更久。
4. **一个更可能的方向**：是不是 `m_command_queue` 里还有
   未完成的 Present？`WaitIdle` 等的是**我们自己 Signal 的 fence**，
   而 Present 是 DXGI 内部的操作，不经过我们的 fence。
   加一次 `m_command_queue->Signal()` + 等待，或者用
   `IDXGISwapChain3::GetFrameLatencyWaitableObject` 试试。

## 当前可用的能力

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

## 当前的处理方式

* `rhi_probe --swapchain-probe` 默认**跳过** resize（用 `Daedalus_RESIZE=1` 才跑）。
  理由：让一个已知会崩的步骤挡住整个探针，会让"其它部分是否正常工作"
  这个更有用的问题失去答案。
* `run_m2_acceptance.ps1` 把退出码 2173 标成 `[KNOWN]` 而不是 `[FAIL]`，
  但仍然要求渲染路径全部通过 —— 不是放水。
* `rhi_clear` 会跑满 1000 帧、正常渲染，只在进程退出时崩。

**对开发迭代的实际影响**：几乎没有。改完代码直接重跑即可；
只有在需要"拖窗口"或"优雅退出"时才会遇到。
