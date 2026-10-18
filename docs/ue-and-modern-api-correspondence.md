# 同一套抽象，两种 API：Daedalus 实测出来的对应关系

> **这份文档的定位，以及它与 `docs/research/` 的分工**
>
> * `docs/research/ue-rhi-research-report.md` 是对 **UE 的外部核实** ——
>   每条结论都带 URL 与置信度，并且专门有一节写"**没能核实的东西**"。
> * **本文写的是本项目自己量出来的事实** —— 每一条都有探针输出或注入实验
>   作为依据，出处集中在 `docs/rhi-backend-neutrality-audit.md`。
>
> 两者的证据等级不同，所以刻意分开写。本文提到 UE 的地方，
> 只引用上面那份报告里已核实的结论；**凡是没核实过的一律不写**，
> 而不是"凭印象补一句"。
>
> 为什么值得单独写一份：这一轮之前，这些对应关系散落在**代码注释**里。
> 注释适合解释"这一行为什么这么写"，不适合回答"整体上谁对应谁"。

---

## 一句话总结

**现代图形 API（D3D12 / Vulkan）不是同一件事的两种拼写，而是两个
形状不同的东西。** 抽象层能盖住的是"意图"，盖不住的是"形状"——
而**判断某个抽象是否成立，靠的是把两个后端的差异一条条列出来数**，
不是靠读接口设计文档。

本文第八节那张表就是那个"数出来的结果"。

---

## 一、抽象边界画在哪里

### 我们的做法

多态**只到两个类为止**，全项目一共 4 个子类：

```
Device          <- D3D12Device, VulkanDevice
CommandList     <- D3D12CommandList, VulkanCommandList
```

资源（缓冲、纹理、管线、绑定组、采样器）**不是多态对象**，而是
`Handle<Tag>{index, generation}` 加一组 POD 描述结构。
`Handle` 与 `ResourcePool<T,Tag>` 住在**公共层**，所以两个后端和
上层的 `renderer/` 用的是同一份实现。

### 为什么这么切

* 有句柄池之后，"资源是什么"由**句柄 + 描述**就能完整表达，
  再包一层虚基类只会多一次间接跳转和一次堆分配。
* 反过来，`Device` 和 `CommandList` 是**真的有两种实现、且调用点极多**
  的东西 —— 它们是唯一值得付虚函数代价的地方。

### 对应到 API

| 我们的 | D3D12 | Vulkan |
|---|---|---|
| `Device` | `ID3D12Device` | `VkDevice`（+ `VkPhysicalDevice`、`VkInstance`） |
| `CommandList` | `ID3D12GraphicsCommandList` | `VkCommandBuffer` |
| `Handle<BufferTag>` | `ID3D12Resource*`（COM 指针） | `VkBuffer` + `VkDeviceMemory` |

**一处结构性差异**：Vulkan 的缓冲是"对象 + 内存"两件东西
（`VkBuffer` 与 `VkDeviceMemory` 分开创建、再 `vkBindBufferMemory`），
而 D3D12 的 `CreateCommittedResource` 把两者一步做完。
所以我们的 `CreateBuffer` 在 D3D12 上是一段，在 Vulkan 上是四段
（查需求 → 选内存类型 → 分配 → 绑定），**每一步都可能因不同原因失败**，
所以报错必须分开报。

### 与 UE 的关系

UE 走的是另一条路：`FDynamicRHI` 是虚基类，平台后端通过
`PlatformCreateDynamicRHI()` **条件编译**选出来，另有
`IRHICommandContext` / `FRHICommandList` 这一层。

【未核实，故不作为结论】UE 的 RHI 线程、命令列表的延迟执行模型
在本项目的 `docs/research/` 里**没有对应的已核实条目**。
本项目**没有 RHI 线程**，这个选择本身是有意的（见第四节）。

---

## 二、资源模型：引用计数 vs 句柄 + 池

### 我们的做法

`Handle<Tag>` 里带 **generation**。`Destroy` 让 `alive=false` 并
`generation++`，于是**旧句柄立刻失效**，而槽位可以被复用。
查询（`GetBufferInfo` 等）会校验 generation，不匹配返回"无效"。

**为什么 generation 要 ++ 而不是清零**：清零会让"新分配的句柄"和
"刚释放的句柄"长得一样，悬垂句柄就再也检不出来。

### 实测到的行为

* `--render-pass-probe`：销毁后**立刻**查不到资源（在 GPU 侧真正释放之前），
  两个后端都是。
* `--render-pass-probe`：`live_*_count` 是真的在数 —— 它以前在 Vulkan 上
  被硬编码成 0，是探针先发现"池里有东西而计数说没有"。

### 对应到 API

| | D3D12 | Vulkan |
|---|---|---|
| 生命周期 | COM 引用计数，最后一个 `Release` 才销毁 | **手动** `vkDestroyBuffer` + `vkFreeMemory` |
| 释放时机 | 我们自己决定（退役队列） | 我们自己决定（现在直接 `WaitIdle` 后销毁） |
| 悬垂检测 | 无（裸指针） | 无（裸句柄） |

**关键点**：两个 API **都不提供**悬垂检测。所以我们自己加的 generation
不是"重新发明 API 已经有的东西"，而是补上**两个 API 都没有的那一层**。

### 实测到的跨后端差异

`Destroy(BufferHandle)` 在两个后端上**行为一致**（重复销毁静默、
悬垂句柄报错）—— 这是**刻意对齐**的结果，不是碰巧：
两边的注释写着同一段理由。

但**释放手段不同**：
* D3D12：交给按 frame slot 分槽的**退役队列**，GPU 用完才真释放
* Vulkan：`WaitIdle()` 之后立即销毁（Vulkan 没有等价的"按槽位延迟释放"原语）

这是第五节/第八节那条"同一操作代价不同"的第一例。

---

## 三、同步：显式 vs 隐式

### 我们的做法

**`Transition(resource, before, after)` 的 `before` 必须由调用方给出。**
后端不做状态推导。

理由写在本项目最早的决策里：后端替调用方猜 `before`，会让写错也被自动
纠正，于是**永远不会真正理解屏障**。学习阶段宁可让错误暴露。

### 对应到 API

| | D3D12 | Vulkan |
|---|---|---|
| 表达 | `ResourceBarrier{ pResource, StateBefore, StateAfter }` | `vkCmdPipelineBarrier(srcStage, dstStage, …)` + `VkImageMemoryBarrier{oldLayout, newLayout, srcAccessMask, dstAccessMask}` |
| 粒度 | 一个资源一个状态 | 布局 + **两个 stage mask + 两个 access mask** |
| 缺一个的后果 | 状态错 → 花屏/读不到 | **数据竞争**（Vulkan 不报，只在你机器上偶发） |

**这是全项目最重要的一处不对称**：抽象层的 `ResourceState` 是一维的，
D3D12 上 1:1 映射，Vulkan 上要**展开成五元组**。
展开表在 `vulkan_translate.cpp`。

> 如果哪天要给 `ResourceState` 加字段，加之前先想清楚
> "它在 Vulkan 上展开成什么" —— 那张表就是抽象边界的证伪点。

### 自检机制（实测）

我们记录了一份 `TransitionStats{total, mismatched_before, first_use_after_acquire}`：
* `mismatched_before`：调用方给的 `before` 与后端记账不符的次数
* `first_use_after_acquire`：交换链后备缓冲第一次使用时的例外（刚 acquire
  的图实际是 UNDEFINED，而契约承诺 Present）

**注入验证过三次**，每次只打掉一条断言，确认三条各自都能失败。

### 实测到的跨后端差异（重要）

同一个 `before` 写错：

* **D3D12：拒绝** —— 不发屏障，资源状态不变
* **Vulkan：报告，但仍然发屏障** —— 用的是后端记录的真实 layout

**两者都有道理**：D3D12 的 `StateBefore` 写错会让调试点直接报错（拒绝更响）；
Vulkan 的 layout 是后端自己知道的，沿用真实值至少不会破坏内存布局。
但**后果不同**：同一次误用之后，D3D12 的资源还在原状态，Vulkan 的已经变了。

所以探针里那条断言只能写成"状态是这两者之一"，
**钉死一个具体状态会让其中一个后端必然失败**。

---

## 四、帧循环与 N-buffering

### 我们的做法

`BeginFrame()` / `EndFrame()` 之间拿到本帧的命令列表；
`frames_in_flight` 个槽位轮转，每个槽位有自己的
分配器、命令列表、栅栏值。

**D3D12 侧从"五个并行数组"合并成了一个结构体**：

```cpp
struct D3D12FrameSlot {
    ComPtr<ID3D12CommandAllocator>       allocator;
    ComPtr<ID3D12GraphicsCommandList>    list;
    std::unique_ptr<D3D12CommandList>    wrapper;
    std::shared_ptr<D3D12CommandListState> state;
    uint64_t                             fence_value;
};
```

【为什么值得记一笔】五个数组描述的是**同一批对象**，而"它们必须一起改"
的地方有五处。任何一处漏改都产生"句柄指向 A、状态记的是 B"这类错误 ——
而那种错误不报错、只表现为画面不对。同一个对象的字段天然同步。

### 对应到 API

| | D3D12 | Vulkan |
|---|---|---|
| 分配器 | `ID3D12CommandAllocator`，每槽一个 | `VkCommandPool`，每槽一个 |
| 重置 | `Reset()` + 列表 `Reset(allocator, pso)` **必须配对** | `vkResetCommandPool`（或 `ONE_TIME_SUBMIT` 自动失效） |
| 列表状态 | 显式 `Close()` 才算结束 | `vkEndCommandBuffer` |
| 重录 | 每帧 `Reset` 后重录 | 每帧 `vkBeginCommandBuffer` 重录 |

### 与 UE 的关系

【已核实，来自 research 报告】UE 用 `FShaderPipelineCache` +
`GRHISupportsPSOPrecaching` 做 PSO 预编译，阈值默认 **20 ms** ——
判定一次 PSO 编译算不算卡顿。

**我们的 `PipelineStats` 用了同一个阈值**：`>= 20 ms` 就警告。
这不是照抄，而是**同一个物理事实**（PSO 编译是"平时看不见、偶发卡顿"的
典型来源）在两个引擎里得到同一个数量级。

**【未核实】** UE 是否包装 D3D12 的命令分配器、以及为什么
（常见说法是"因为 RHI 线程"），在 `docs/research/` 里**没有已核实条目**。
本项目**没有 RHI 线程**，所以分配器可以是纯粹的 frame-scoped 对象 ——
但"UE 因为 RHI 线程才包装它"这句话本文**不作为结论**。

---

## 五、描述符与绑定

### 我们的做法

`PipelineLayoutDesc` 里是 `set` + `binding`；
约定 **`set` == shader register space**，`binding` == register。

**实测到的结构性差异**：

* **D3D12**：描述符是**堆里的位置**。我们把它切成两段：
  * **每帧分配**（per-frame）：每帧常量缓冲的 CBV、临时 SRV。
    按 frame slot 分区，`ResetFrameSlot` 归零。
    实测布局：`frame region 2 x 1024`（2 个槽位 × 1024 个 CBV/SRV/UAV）。
  * **常驻分配**（persistent）：永不归零。`persistent 2048` + `samplers 256`。
* **Vulkan**：描述符集是**对象**（`VkDescriptorSet`），
  从 `VkDescriptorPool` 分配、`vkUpdateDescriptorSets` 写入。

### 那条"必须一次提交"的规则

`vkUpdateDescriptorSets` 读的是**最终**的指针值。所以填充 write 数组时
如果边 `push_back` 边提交，vector 重新分配会让先前记录的指针失效 ——
那是真实的悬垂指针 bug。代码里为此专门有一段注释。
**D3D12 没有对应的问题**（描述符是位置，拷贝即生效）。

### 实测到的身份差异

* Vulkan 的 `VkDescriptorSet` **是一个可以命名的对象** ——
  我们给它命名，抓帧里看得到。
* D3D12 那边**根本没有对应物**（"绑一组资源"是一个根参数加一堆
  GPU 虚拟地址），所以**没有名字可给**。

> 抓帧时看到的那一栏因此天然不对称。**这不是缺陷，是 API 形状的差异。**

### 与 UE 的关系

【已核实】UE 的 RDG 里有 **static slot 与 unique slot** 的区分：
static UB "bound to a static slot directly to the RHI command list
rather than to a unique slot for each individual shader… binding now
occurs at the **pass** frequency rather than the **PSO** frequency"，
并且"Binding a pipeline state on the command list **invalidates all
shader bindings**"。

【已核实】UE 还有 `FRHIResourceCollection` + `RHIGetBindlessSupport`
（`Unsupported / RayTracingOnly / AllShaderTypes`）这条 bindless 路线。

**【未核实】** UE 的 uniform buffer 与 **Vulkan descriptor set /
D3D12 root signature** 的对应关系：research 报告明确写了
"no Epic page addresses this mapping"。
所以本文**不给这张映射表** —— 它要么是猜的，要么得先有出处。

---

## 六、管线与着色器

### 我们实测到的三处形状差异

**① Vulkan 的 PSO 内嵌 layout。**
`VkGraphicsPipelineCreateInfo::layout` 是 PSO 的一部分；
D3D12 的 PSO 与 root signature 是**两个独立对象**（创建 PSO 时传进去）。
抽象层把两者分开（`CreatePipelineLayout` / `CreateRenderPipeline`），
后端各自翻译。

**② 入口点在 D3D12 上是装饰性的，在 Vulkan 上是硬要求。**
这一条是**踩出来的真实 bug**：第一版在 Vulkan 侧写死了 `pName = "main"`，
因为 D3D12 的 `ShaderDesc::entry_point` 只是装饰（DXIL 的入口名烘在字节码里，
创建 PSO 时不需要它）。而 Vulkan 的 `pName` 必须是 SPIR-V 里
`OpEntryPoint` 的名字 —— 而 dxc 编 SPIR-V 时用的是 **HLSL 里的函数名**
（`VSMain`/`PSMain`）。校验层报：

```
VUID-VkPipelineShaderStageCreateInfo-pName-00707
pName `main` entrypoint not found for stage VK_SHADER_STAGE_VERTEX_BIT
```

> **教训：一个在 A 后端上"有字段但没人读"的东西，
> 在 B 后端上可能是必需的。跨后端移植时，那些被忽略的字段是第一批要检查的。**

**③ push constant 的两种拼写。**
HLSL 里要写 `[[vk::push_constant]]` 才能编出 SPIR-V 的 push constant；
同一个着色器在 D3D12 上编译时，那个 attribute 会产生一条警告。

**这条警告的原文是实测出来的，不是凭记忆写的**（第一次写这份文档时
我引用的是一个错误的错误码，编译一次才发现）：

```
triangle.vert.hlsl:46:3: warning: 'push_constant' attribute ignored [-Wignored-attributes]
[[vk::push_constant]] ConstantBuffer<PushConstants> g_push : register(b0);
  ^
```

两次编译都 `exit 0`。**警告不是失败** —— 而"预期中的警告"与
"被忽略的真实问题"在日志里长得一模一样，所以它必须被写下来，
否则下一个人会去查一个不存在的问题。

### 与 UE 的关系

【已核实】UE 的 PSO 缓存与 precaching：`.upipelinecache`（记录型，SHA 哈希）
与 `.spc`（稳定键）两种格式，且**"用 D3D12 RHI 收集的缓存不能用于 Vulkan"**
—— 即 PSO 缓存在 UE 里是**按 RHI 分开的**。

**我们目前只有一个进程内的 `PipelineCache`（按描述哈希）**，
没有跨进程的缓存文件。这不是"简化"，而是**尚未做的 M6 内容**。

---

## 七、渲染 pass：抽象层取严的那一边

### 我们的做法

一句 `SetRenderTargets(targets)` 说清所有附着点，
`LoadOp` / `StoreOp` 直接填在里面。**不引入 render pass 对象**。

### 为什么是"取严"

| | D3D12 | Vulkan |
|---|---|---|
| 目标设置 | `OMSetRenderTargets`（RTV 数组 + 单个 DSV） | `vkCmdBeginRendering`，`loadOp/storeOp` 填进 attachment |
| pass 内清屏 | **允许** | **无法表达**（layout 冲突，也不能嵌套 pass） |
| pass 内拷贝 | 允许 | 明确规定不得执行 |

**抽象层采用 Vulkan 的时机约束，但采用 D3D12 的描述方式。**
方向不是二选一：只要有一个后端表达不了宽松行为，宽松就**不是**
抽象层能承诺的东西。

实测：三条 pass 内违规操作（独立清色、独立清深度、拷贝）在两个后端上
都被拒绝，措辞一致。

### 一个真实的坑：深度附着点

Vulkan 的 `VkRenderingInfo` 里颜色附着点是 **`(count, pointer-to-array)`**，
而深度是**单个指针** —— 于是那个指针必须在 `vkCmdBeginRendering`
期间保持有效，**不能是 `SetRenderTargets` 里的局部变量**。
D3D12 没有这个问题（`OMSetRenderTargets` 立即拷贝句柄）。

而这个字段**一开始漏了**，症状是"D3D12 上深度测试有效，Vulkan 上无效"
（画序改变会改变图像）。探针里那条断言抓到了它。

---

## 八、实测的跨后端分歧表 ★

**这是本文的核心。** 每一条都是本项目量出来的，不是推测的。

| # | 同一句抽象调用 | D3D12 | Vulkan | 为什么不可能一样 |
|---|---|---|---|---|
| 1 | 回读的行距 | 必须向上对齐到 **256** | **紧凑**（无对齐要求） | `D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` 是硬约束 |
| 1b | 回读的 `dst_offset` | 必须是 **512** 的倍数 | 必须是 **4** 的倍数 | `D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT` vs `VkBufferImageCopy::bufferOffset` —— **差 128 倍**。**2026-10-17 起由 `TextureCopyRequirements.dst_offset_alignment` 回报，两个后端用同一份规则校验（P1c-1）** |
| 2 | 交换链 resize 尺寸 | **听请求的**（800×450） | **听 surface 的**（保持 640×360） | Vulkan 的交换链尺寸归窗口系统所有；D3D12 可以任意改。**2026-10-17 起 `Device::GetSwapChainInfo()` 暴露实际值（P1c-1b），上层不再把请求值当实际值** |
| 3 | 独立清屏 | `ClearRenderTargetView` | **空 pass**（只有 `loadOp=CLEAR`） | Vulkan 无法在 pass 外直接清一张 attachment 纹理 |
| 4 | 描述符集的**身份** | 无对应物，**没有名字可给** | `VkDescriptorSet` 是对象，可命名 | D3D12 的描述符是"堆里的位置" |
| 5 | 调试标记 | **不发**（blob 格式文档标为 Internal） | 真发 `vkCmdBeginDebugUtilsLabelEXT` | 见下方说明 |
| 6 | `before` 写错时 | **拒绝**，不发屏障 | **报告但仍发**（用真实 layout） | 两边都有道理，后果不同 |
| 7 | 内存选择 | 堆类型（DEFAULT / UPLOAD / READBACK） | `memoryTypeBits` + 属性位组合 | 两种内存模型 |
| 8 | 栅栏 | 一条栅栏 + 每槽一个值 | 每槽 `in_flight` 栅栏 **+** `image_available` 信号量，另有一组 `render_finished` | Vulkan 的 acquire/present 必须走信号量，栅栏管不了 |
| 9 | 退役（延迟释放） | 按 frame slot 分槽的退役队列 | `WaitIdle` 后立即销毁 | Vulkan 没有等价的按槽延迟释放原语 |
| 10 | 绑定层级（binding tier） | 有（Tier 1/2/3） | **根本没有这个概念** | 后端如实报告"我这里没有" |
| 11 | `BufferUsage` 不匹配 | 本来只警告后照绑 | **硬拒绝**（缺 usage bit 就是校验错误） | 我们**统一成拒绝** —— 见下 |
| 12 | 交换链 Y 轴 | NDC 的 y 向上 | y 向下 | 需要 viewport 翻转 |

### 第 5 条为什么"不做"而不是"没做"

查证过：官方文档写明 `ID3D12GraphicsCommandList::BeginEvent`
"Not intended to be called directly… support method used internally by
the PIX event runtime"，三个参数全标 **"Internal"**。
绕过它要么依赖 WinPIXEventRuntime（本项目没有这个依赖），
要么自己构造那段 blob —— **那是在猜一个文档明确称为 Internal 的 ABI**，
猜错的表现是抓帧里显示乱码，而我们没有任何自动手段能发现。

所以选了"不发，但明确说一次"。
**这是唯一一个不会让代码看起来比实际更能干的选项。**

### 第 11 条为什么统一成"拒绝"

方向不是二选一：Vulkan 侧的 `VkBuffer` 缺 `VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`
时，`vkCmdBindVertexBuffers` **本身就是校验错误** —— 它做不到宽松。
所以抽象层只能取严的那一边（与第七节同一个道理）。

---

## 九、这些分歧教给我们的事

### 1. 抽象层能承诺的是"意图"，不是"代价"

第 1、3、8、9 条都不是"谁对谁错"，而是**同一个操作的实现在两个 API 上
代价不同**。抽象层能让调用方写同一句话，但没法让两个后端付出同样的代价。

### 2. "两个后端都能跑"不等于"两个后端一致"

第 2 条（resize 尺寸）就是这样：两边都成功、都不报错，
**只有把数字打出来看，才知道它们做的是不同的事**。

所以本项目的验收脚本现在做**跨后端数字比较**：triangle / cube /
texture / scene 四个探针的回读数字必须**完全相等**。
回读就是渲染出来的图像 —— 数字相等即图像相同。

> 这是"抽象是否成立"唯一能自动化的判据。

### 3. 不一致最常出在**没测过**的地方

本项目记到第 41 号的缺陷里（见 `docs/rhi-backend-neutrality-audit.md`），
最严重的几个全部来自覆盖率为零的区域：

* 五份会漂移的"每格式字节数"表 —— 因为所有探针都用 4 字节格式
* resize 从来没被测过 —— 因为唯一的"断言"是 `Step(true, ...)`
* scene 探针每次输出都不同 —— 因为没有跨后端比较，就没人发现它不可复现

**发现它们的方法不是读代码，是问"哪一块从来没被测过"。**

### 4. 编译器早就在说，而它变成了背景

那份"每格式字节数"表里有一张长这样：

```cpp
switch (format) { default: return 4u; }   // 只有 default —— 恒为 4
```

编译器**每一轮**都在报 `warning C4065: switch statement contains
'default' but no 'case' labels`，而被 `Select-String "error"` 过滤了十几轮。

> **一条被过滤掉的警告，与一条不存在的警告，后果完全一样。**
> 而这次不是"少看一眼"，是"看习惯了"。

---

## 十、明确未核实 / 尚未做的

按 `docs/research/` 的标准，把"不知道"也写出来：

**未核实（本文不给结论）**
* UE 是否有 RHI 线程、以及它是否因此包装 D3D12 的命令分配器
* UE 的 uniform buffer ↔ Vulkan descriptor set / D3D12 root signature 映射
* UE 的 `FRHIResourceCollection` 为什么被加入

**本项目尚未做**
* **用户级 fence**：`CreateFence` 是 RHI 里最后一个 `NotImplemented`。
  它需要 `SignalFence` / `WaitFence` 这两个公共接口 —— 属于接口决策。
  （帧内部的栅栏两个后端都实现了，帧循环依赖它们。）
* ~~**把 `dst_offset` 的对齐要求暴露给调用方**~~ ✅ **已做（2026-10-17，P1c-1）**：
  `TextureCopyRequirements.dst_offset_alignment` 由 `QueryTextureCopyRequirements`
  填（D3D12=512 / Vulkan=4），`CopyTextureToBuffer` 用**同一个字段**校验；
  `--format-probe` 两后端各有一条"后端如实报告对齐"的断言。
* **Renderer 层**：`renderer/` 目前只有 `Mesh`。
  `docs/renderer-layer-proposal.md` 是一份提案，**尚未落地**。
  探针目前直接对着 RHI 画。
* **跨进程 PSO 缓存**：UE 有 `.upipelinecache` / `.spc`，我们只有进程内缓存。
* **材质与多 pass**（M6）、**渲染图**（M7）。
* **窗口尺寸接口**：`GlfwWindow` 没有 `SetWindowSize`，
  这也是第 2 条分歧无法修复的直接原因。
