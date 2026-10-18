# 已知问题：D3D12 在渲染之后 resize 交换链会崩溃

**状态**：未解决。三条假设已被实验证伪，问题缩小到"渲染之后"这一半。
**影响面**：默认路径**不受影响**（渲染之前的 resize 两个后端都正常，
而且已经纳入默认测试）。本问题只在 `Daedalus_RESIZE=1` 时触发。
**最后更新**：第十六批审计之后。

---

## 症状

```
[swapchain-probe] calling ResizeSwapChain(1024, 576)
[RHI][D3D12] ResizeSwapChain: back_buffer[0] refcount=2 ...
<进程消失，退出码 0x0000087D (2173)>
```

进程死在 `IDXGISwapChain3::ResizeBuffers` **内部** ——
没有 HRESULT、没有调试层消息（代码里已经装了 InfoQueue 转储，
但根本走不到那一行）。cdb 分析的崩溃栈：

```
dxgi!CDXGISwapChain::DestroyBackBuffers
dxgi!CDXGISwapChain::ResizeBuffers
rhi_probe!Daedalus::RHI::D3D12Device::ResizeSwapChain
```

## 已经确定的事

**① 二分：问题只在"渲染之后"这一半**

| 时机 | 结果 |
|---|---|
| 渲染**之前** resize | **成功**（两个后端都是） |
| 渲染**之后** resize | D3D12 死在 `ResizeBuffers` 内部 |

所以 resize 那套逻辑本身是好的。**渲染之前的 resize 因此被提升为默认测试**
（见 `swapchain_probe.cpp`），它同时是这条二分结论的活证据。

**② 引用计数是干净的 —— 量出来的，不是推断的**

在 `ResizeBuffers` 之前对每个后备缓冲做 `GetBuffer` + `AddRef` + `Release`
并打印计数（这段诊断留在 `ResizeSwapChain` 里，它值这个位置）：

```
渲染之前：back_buffer[0..2] refcount = 2   -> 不崩
渲染之后：back_buffer[0..2] refcount = 2   -> 崩
```

**2 是干净基线**（渲染前那次测得 2 且成功），而且**渲染前后没有任何差别**。

这个诊断还顺带证明了它自己的价值：故意泄漏后备缓冲时它读到 **5**，
而在那个状态下 `ResizeBuffers` **返回** `0x887A0001`（INVALID_CALL）
而不是崩溃 —— 同一个 API，三种状态，三种反应。

**③ 与调试层无关**：`Daedalus_NO_VALIDATION=1` 一样崩。
**④ 与窗口可见性无关**：`Daedalus_VISIBLE=1` 一样崩。

## 已经被证伪的假设（**不要再试这些**）

| 假设 | 实验 | 结果 |
|---|---|---|
| 我们自己的对象还持有后备缓冲引用 | 量引用计数 | **证伪**：渲染前后都是 2 |
| 释放得不彻底（描述符堆 / 退役队列 / 分配器） | 逐项释放后再 resize | **证伪**：仍然崩 |
| 命令列表 / 分配器未回收 | 改成"只 Reset 不释放" | **证伪**：仍然崩 |
| 缺 `WaitIdle` | 已调用 | **证伪**：仍然崩 |
| **Present 还没完成（时序问题）** | 在 resize 前 sleep **1000 ms** | **证伪**：仍然崩。1 秒远超一两个垂直同步周期，"再等一会儿"不成立 |

那个 sleep 开关（`Daedalus_RESIZE_SLEEP=1`）**保留着**，
旁边写明结论是否定的 —— 目的是让下一个人不必重做这个实验。

## 还没试过的方向

按可能性排序，以及**为什么还没试**：

1. **`SetMaximumFrameLatency` / `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`**
   交换链创建时没有带这个 flag，之后也从未调用过 `SetMaximumFrameLatency`。
   若呈现队列确实占着后备缓冲，正规解法是等可等待对象，而不是 sleep ——
   而这恰好解释了为什么 sleep 没用：**sleep 不会让 Present 退役**。
   要试它需要改交换链创建参数。

2. **`ResizeBuffers` 的 flags 与创建时是否逐位一致**
   代码传的是 `(allow_tearing && !vsync) ? ALLOW_TEARING : 0`，
   推理上与创建时一致，但**没有把两者打印出来对过**。
   不一致时 DXGI 返回 INVALID_CALL —— 而我们见到过 INVALID_CALL（注入实验那次），
   所以这条值得验一下是不是同一个原因。

3. **最小复现对照**
   把崩溃栈与 `DirectX-Graphics-Samples` 的 `D3D12HelloTriangle`
   resize 路径逐行对照。本项目的 RHI 层已经排除得差不多，
   差异点应该就在交换链的创建/销毁参数上。

## 怎么复现

```powershell
$env:Daedalus_RESIZE="1"
build\bin\rhi_probe.exe --swapchain-probe
```

加 `$env:Daedalus_RESIZE_SLEEP="1"` 复现那个已被证伪的时序实验。

## 与其他已知问题的关系

`0x0000087D` **不是本问题专属的**：它是 DXGI 调用 `TerminateProcess`
时的退出码，**任何** corruption 都会得到它，包括
`docs/known-issue-dxgi-teardown.md` 里那个拆卸崩溃。

实测：本问题崩出来的也是 2173，而那个探针在**失败**时（注入实验，2 条
FAILED）退出码同样是 2173 —— 因为进程死在拆卸阶段，根本没走到 `return`。

> **所以退出码在 D3D12 上不能用来判成败。**
> 验收脚本因此查的是日志里的 `FAILED` 行，而不是退出码；
> 2173 也只在"该发生的断言都已经通过"之后才被放行。
