# RHI 抽象层的中立性审计

> **目的**：在写 Vulkan 后端之前，先找出公共接口里**藏着 D3D12 假设的地方**。
> 这些缺陷不需要真后端就能发现 —— 它们藏在接口的**形状**里，不在实现里。
>
> 审计方法：只包含公共头（`rhi/*.hpp`），逐条问「这个表达的在后端上是
> 一种机制还是多种？如果是一种，抽象层就在选边站」。
>
> 配套工具：`rhi_probe --contract`（36 项契约检查，已实测会失败）。

---

## 第一部分：接口本身的契约（已自动化验证）

`build\bin\rhi_probe.exe --contract` 验证 36 项性质，覆盖：
句柄语义（含 generation 参与相等性）、描述结构的可平凡复制性、
枚举与字符串的一一对应、绑定槽位的固定分区、默认值的可用性。

**实测确认它会失败**：把 `Handle::operator==` 改成只比 index 之后，
精确报出 `FAIL: same index with different generation compares unequal`，
退出码 1。恢复后 36/36 通过。

> 契约通过**不能证明**抽象层可移植。真正能证伪的只有一件事：
> 把同一个渲染程序不改一行地跑在第二个后端上。契约测试是必要条件，
> 不是充分条件。

---

## 第二部分：真实的中立性缺陷（需要修，按严重程度排序）

这一节是本次审计的**主要产出**。每一条都给出了「为什么这是 D3D12 的
形状」以及「Vulkan 侧会怎样」。

### 缺陷 1（严重）：`TextureCopy::dst_row_pitch` 把 D3D12 的行对齐泄漏到了公共 API

```cpp
struct TextureCopy
{
    // ...
    uint32_t dst_row_pitch { 0 };   // 必须是 256 的倍数
};
```

**问题**：注释里那句「必须是 256 的倍数」是
`D3D12_TEXTURE_DATA_PITCH_ALIGNMENT` 的要求。**Vulkan 没有这个约束** ——
`vkCmdCopyImageToBuffer` 的行距可以是任意值（只要满足格式的最小对齐，
通常 4 字节）。

**为什么这是抽象缺陷而不是"合理的共同要求"**：
调用方为了满足 D3D12 被迫计算 `((width*4 + 255) / 256) * 256`，
而 Vulkan 后端会**忽略**这个值、自己算一个更紧凑的。于是：
* 同一个程序在两个后端上分配的缓冲大小不同；
* 调用方为了"能在 D3D12 上跑"付出了 Vulkan 不需要的代价；
* 而"行距"这个概念本身是 `ROW_MAJOR` 纹理布局的产物，
  与"读回一块图像"这个意图无关。

**该有的形状**：接口只表达意图 ——「把这张图读回这块缓冲」+「告诉我
你实际用的行距是多少」。行距由**后端**决定并**回报**（这正是
`MappedBuffer::row_pitch` 字段的用途），而不是由调用方规定。

**Vulkan 侧的对照**：`VkBufferImageCopy::bufferRowLength`/`bufferImageHeight`
同样是调用方给的，所以 Vulkan **也能**接受这个字段 —— 但这不改变
"调用方被迫知道一个后端细节"这个事实。**

### 缺陷 2（严重）：`CommandList::RenderTargets` 是 D3D12 的 RTV/DSV 模型

```cpp
struct RenderTargets
{
    TextureHandle color[8];
    uint32_t      color_count;
    TextureHandle depth;
    bool          has_depth;
};
virtual void SetRenderTargets(const RenderTargets&) = 0;
```

**问题**：注释里写得很诚实 ——「不引入 Framebuffer 对象，直接描述目标集合，
理由：D3D12 没有 framebuffer 概念」。**但这是让抽象层去适配其中一个后端。**

**Vulkan 侧会怎样**：
* **经典 render pass 路线**：需要一个 `VkRenderPass` + `VkFramebuffer`。
  `VkRenderPass` 描述的是"这一组附件在一次 pass 里的用法与 load/store 行为"，
  它是 **PSO 的一部分**（`VkGraphicsPipelineCreateInfo::renderPass`）。
  于是"PSO 与 render target 格式解耦"这件事在 Vulkan 上**天然不成立** ——
  换一组附件就要换 render pass，而换 render pass 就要重建 PSO。
* **`VK_KHR_dynamic_rendering` 路线**：`vkCmdBeginRendering` 接受
  `VkRenderingInfo`，结构与我们的 `RenderTargets` 相近 —— 但仍然需要
  `VkPipelineRenderingCreateInfo` 在**创建 PSO 时**声明附件格式。
  也就是说"格式是 PSO 的一部分"这条约束在两条路线上都存在。

**结论**：`RenderTargets` 这个形状**是可用的**，但需要补一件东西 ——
它必须表达 **load/store 行为**（"清屏"还是"保留上一帧内容"）。
D3D12 上这是 `ClearRenderTargetView` 这个独立命令；
Vulkan 经典路线上它是 render pass 的附件描述（`loadOp`/`storeOp`），
**不能事后单独下一条清除命令替代**。

**该有的形状**：`RenderTargets` 加一个
`AttachmentLoadOp { DontCare, Clear, Load }` 与对应的 `clear_value`。
D3D12 后端把它翻译成"是否自动调 ClearRenderTargetView"，
Vulkan 后端用它填 render pass / `VkRenderingAttachmentInfo`。

### 缺陷 3（中等）：`ResourceState` 缺少「呈现」与「通用」之外的语义区分

D3D12 侧 `ToD3D12ResourceState` 是 1:1（13 个值对 13 个常量）。
Vulkan 侧要展开成 `VkPipelineStageFlags` + `VkAccessFlags` **两组**。

**这不是缺陷本身** —— 展开是正常的翻译。**真正的缺陷是 `Present`**：
* D3D12 有 `D3D12_RESOURCE_STATE_PRESENT`
* **Vulkan 没有对应物**。`VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` 是**布局**，
  而它在 stage/access 上的含义是"无访问"。Vulkan 后端必须把它映射成
  `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` + 空 stage/access。

**该不该改**：不改。`Present` 作为一个**语义状态**是合理的（上层需要
表达"这张图要拿去呈现"），后端各自翻译即可。但**要在文档里写清楚
Vulkan 侧没有直接对应物**，免得实现者以为漏了什么。

### 缺陷 4（中等）：`MappedBuffer::row_pitch` 恒为 0，是个哑字段

```cpp
struct MappedBuffer
{
    void*    data;
    uint64_t size;
    uint32_t row_pitch { 0 };   // 由 CopyTextureToBuffer 的 dst_row_pitch 决定
    bool     is_valid;
};
```

D3D12 后端里这个字段**永远是 0**（见 `d3d12_buffer.cpp` 的注释：
"row_pitch 不由缓冲本身决定，而由 CopyTextureToBuffer 的 dst_row_pitch 决定")。

**问题**：一个永远为 0 的字段比没有这个字段更糟 ——
调用方会读它，然后拿到 0，然后按 0 跨行，然后解码出垃圾。
本次审计发现 cube_probe 与 scene 都只能**自己记住**传进去的 row_pitch，
正是因为后端没有回报它。

**这与缺陷 1 是同一个问题的两面**：行距该由后端决定并回报。
修好缺陷 1 之后，这个字段才有真值。

### 缺陷 5（轻微）：`SamplerDesc::max_anisotropy` 与 `address_w` 未被实现使用

D3D12 后端里 `ToFilter` 只处理 `anisotropic` 这个**布尔**（从哪来？
`SamplerDesc::Filter::Anisotropic`），但 `max_anisotropy` 从来没被
写进 `D3D12_SAMPLER_DESC::MaxAnisotropy`。`address_w` 同理。

**为什么仍然值得记**：它说明「接口里有这个字段」不等于「后端实现了它」。
M6 做材质系统时会用到采样器，届时这两个字段不生效的症状是
「各向异性过滤看起来没开」和「3D 纹理的 W 轴寻址不对」——
都属于"不报错、只是效果不对"。**未实现的字段应该在创建时就报出来。**

### 缺陷 6（轻微）：`Device` 缺少只读的状态查询

`BufferHandle` 的 `state` 字段在 D3D12 后端里被维护（供 `Transition`
的 before 校验用），但**公共接口里没有查询它的方法**。
`GetBufferInfo` 只返回 size/usage。

**Vulkan 侧的影响**：Vulkan 的 `vkCmdPipelineBarrier` 要求 `oldLayout`，
同样需要跟踪。两个后端都需要这个状态，但上层拿不到它 ——
于是上层只能自己维护一份影子状态，**而两份状态迟早会不一致**。

**该有的形状**：`GetBufferInfo` / `GetTextureInfo` 里加一个
`ResourceState current_state`。

---

## 第三部分：审计确认**没有问题**的地方

这些是抽象层的真实资产，写下来是为了不反复怀疑它们：

| 设计 | 为什么在后端中立性上是稳的 |
|---|---|
| `Handle{index, generation}` | 纯整数对，不涉及任何后端概念。`Handle<Tag>` 的类型区分在编译期完成 |
| `PipelineLayoutDesc` 用 set + binding | Vulkan 用它做 `VkDescriptorSetLayout`；D3D12 用 `RegisterSpace` + `BaseShaderRegister` 映射。**两边都是原生概念**（D3D12 侧需要一次翻译，但信息无损） |
| `PipelineHandle` 与 `PipelineLayoutHandle` 分离 | Vulkan 的 `VkPipelineLayout` 与 `VkPipeline` 本来也是两个对象 —— 这个分离在两边都成立 |
| `CommandList` 上没有 `Create*` | 与后端无关，是纯粹的职责划分 |
| 没有 immediate/deferred 二分 | 两个后端都只有一个"命令缓冲"概念 |
| `VertexLayout` / `VertexAttribute` 用 location + offset + format | HLSL 与 GLSL 都用 location；`VkVertexInputAttributeDescription` 结构一致 |
| `DeviceCaps` 结构体而不是 `#if` | 与后端无关，纯粹是"能力查询走运行时"的选择 |
| `PushConstantRange` | Vulkan 有原生 `VkPushConstantRange`；D3D12 映射到 root constants。**注意两者的上限差别很大**（Vulkan 至少 128 字节，D3D12 受 64 DWORD root signature 限制） |

---

## 修复状态（第 14 轮更新）

| 缺陷 | 状态 |
|---|---|
| 1. `dst_row_pitch` 泄漏 D3D12 行对齐 | ✅ **已修**：改为 `desired_row_pitch`（可选，0 = 由后端决定），新增 `Device::QueryTextureCopyRequirements` 回报所需大小，行距由后端决定 |
| 4. `MappedBuffer::row_pitch` 恒为 0 | ✅ **已修**：由后端填入最近一次拷贝实际使用的行距 |
| 2. `RenderTargets` 缺 load/store 语义 | ✅ **已修**（第 14 轮）：见下 |
| 6. `BufferInfo` / `TextureInfo` 缺 `current_state` | ✅ **已修**（第 14 轮）：见下 |
| 5. 未实现的采样器字段 | ⏳ 待做（M6 做材质时） |
| 3. `Present` 在 Vulkan 无对应物 | ✅ 确认不改，但已在文档里说明 |

**至此"写 Vulkan 之前必须做"的两条已经清空。** 剩下的缺陷 5 不阻塞后端引入
（它只影响材质路径，而材质是 M6 的事）。

### 缺陷 2 的修法：不是"加两个枚举"，是分清两件不同的事

修之前先要看清一件事：**`LoadOp::Clear` 与 `ClearRenderTarget` 不是同一个操作的
两种写法。** 它们是两个位置不同的东西：

| | `RenderTargets::color_load = LoadOp::Clear` | `CommandList::ClearRenderTarget` |
|---|---|---|
| 语义 | pass **开始时**初始化这个附着点 | **整资源**清除，独立的拷贝类命令 |
| 时机 | 只能在 `SetRenderTargets` 时给出 | 只能在 pass **之外** |
| D3D12 表达 | `ClearRenderTargetView`（绑定后立即清） | `ClearRenderTargetView` |
| Vulkan 表达 | `VkRenderingAttachmentInfo::loadOp = CLEAR` | `vkCmdClearColorImage`（需 GENERAL/TRANSFER_DST 布局） |

把两者混成一个函数，就是让抽象层站在 D3D12 一侧而假装 Vulkan 不存在。
所以修法是：

1. `RenderTargets` 携带 `LoadOp`/`StoreOp`/清屏值（每个附着点独立），
   并提供 `SetColorClear` / `SetDepthClear` 两个便捷函数 ——
   避免"改了 load 忘了填清屏值"这种半成品状态（那会得到一个清成黑色的
   pass，而且不报错）。
2. 新增 `CommandList::EndRenderPass()`。**pass 边界必须显式写出**，因为隐式
   结束的时机只能是"下一次 SetRenderTargets"或 `End()`，那会让拷贝、独立
   清屏这类**不能出现在 pass 里**的操作在错误时刻插进来。
3. `ClearRenderTarget` / `ClearDepth` / `CopyBuffer` / `CopyTextureToBuffer`
   在 pass 内调用时**明确报错**。这不是我们挑剔，而是 Vulkan 表达不了 ——
   与其等到写后端时才发现整个调用模式要重写，不如现在就说清楚。

关于 `StoreOp`：D3D12 上它目前**只被记录、不被使用**（D3D12 没有"DONT_CARE
不写回"的概念）。这是"抽象层描述一个后端做不到的事"的合理情形 ——
Vulkan 的 `VK_ATTACHMENT_STORE_OP_DONT_CARE` 是真实的带宽优化（TBDR 上是
实打实的节省），所以接口必须有它，而 D3D12 后端忽略它是**正确的翻译**，
不是缺陷。这一点在 `EndPassInternal` 里写清楚了，免得后来者以为漏了实现。

### 缺陷 6 的修法：收益不在"多一个字段"，在于让校验成立

`current_state` 加进 `BufferInfo` / `TextureInfo` 只是表象。真正的变化有两处：

**其一：`Transition` 的 before 不匹配从"警告"升级为"硬错误"。**
原来的写法是打印一行提示然后**照样发屏障** —— 那等于把 `StateBefore` 按调用者
的错误声明发出去，是未定义行为。它同时保留了错误的后果和正确的错觉。
现在它拒绝：不发屏障，并说明实际状态是什么。

> 通用规则：**"检查了但不拦"等于没检查，而且比不检查更糟** —— 它让人以为
> 有保护。

**其二：发现缓冲区这条路径此前完全没有校验。** 纹理侧的 `Transition` 一直在核对
before，缓冲区侧却直接发屏障。原因很朴素：纹理状态记在 `D3D12Device`
（`GetTrackedState`），而缓冲区状态只存在 `D3D12BufferEntry::state` 里、
没有公共查询路径。补齐 `GetTrackedBufferState` / `SetTrackedBufferState` 之后，
两条路径的校验强度才一致。

> 这里的教训不是"忘了加校验"，而是 **同一个抽象层里两条对称路径的校验强度
> 不一致，这本身就是缺陷** —— 而且它不会被任何测试发现，因为两条路径都能跑通。

### 新增的验证：`--render-pass-probe`

光加字段不能证明字段生效。新探针断言的是"**只有真正实现了 LoadOp::Clear
才能通过**"的性质：建一张 128×128 离屏纹理，用一个 `LoadOp::Clear` 的 pass
清成 `(0.25, 0.5, 0.75, 1)`，读回 9 个分散采样点（坐标 `{4, 63, 123}`²）
逐个比对。

**可证伪性已用注入验证**：把 `SetRenderTargets` 里的 `ClearRenderTargetView`
调用注释掉，探针报告 `readback 0/9 samples match`、读到全零、退出码 1；
同时 `--triangle-probe` 与 `--cube-probe` **也一起失败** ——
后者顺带证明了这次重构与旧的"独立清屏命令"组合在行为上等价。

**这个探针没有覆盖 `LoadOp::Load`**，这一点在文件注释里写明了：验证 Load
需要"先写一部分、再 Load 并确认其余部分没变"，而"写一部分"需要 scissor /
viewport 控制，当前接口不暴露给调用方。加一个"只写子区域"的接口是 M6
（贴花、UI、阴影）的事。写清楚比写一个"看起来覆盖了 Load"的假测试好 ——
一个测不出问题的测试让人以为覆盖到了，比没有测试更危险。

### 修复过程中的一个额外发现

把查询放在 `CommandList` 上是错的 —— **它是一次纯查询**，放在那里
迫使调用方在 `BeginFrame` 之前调 `GetCommandList()`，而那个调用会创建
命令列表并关联分配器，**随后 `BeginFrame` 重置分配器就失败了**。

症状是 `CommandAllocator::Reset[0] failed`，与"查询尺寸"看起来毫无关系 ——
排查花了不少时间。现在它在 `Device` 上。

顺带还撞到一次循环包含：`Device::QueryTextureCopyRequirements` 需要
`TextureCopy`，而 `CommandList::CopyTextureToBuffer` 也要用同一个结构，
两边都定义就循环。解法是把这两个纯数据结构提到
**`rhi/readback.hpp`** —— 它们本来就不属于任何一方，是"读回一张图"
这件事的输入与输出描述。

> 通用规则：**属于帧生命周期的东西才放在 `CommandList` 上。**

---



审计给出的具体待办，按优先级：

1. ~~**先修缺陷 1 与 4**（行距由后端决定并回报）。~~ ✅ 第 13 轮
2. ~~**修缺陷 2**：`RenderTargets` 加 load/store 语义。~~ ✅ 第 14 轮
3. ~~**修缺陷 6**：把 `current_state` 加进 `BufferInfo` / `TextureInfo`。~~ ✅ 第 14 轮
4. **加缺陷 5 的检查**：未实现的字段在创建时明确报出来。⏳
5. **然后才动 Vulkan 后端**：instance → device → queue → swapchain →
   command buffer → pipeline → 三角形。

**前三项已完成，写 Vulkan 后端的前置条件已经清空。**

第 3 条当初的判断是对的，而且比预想的更重要：状态跟踪如果是等 Vulkan
后端写完再补，两个后端会各有一份几乎相同但不一致的实现。现在是
"后端内部记账 + 公共只读查询 + `Transition` 硬校验"三层结构，
Vulkan 后端照着填 `GetTrackedState` 的等价物即可。

第 4 条不阻塞后端引入（它只影响材质路径，而材质是 M6 的事），
但要记住它的性质：**未实现的字段必须在创建时报出来**，
否则调用方会以为设置生效了 —— 一个静默被忽略的采样器参数会表现为
"画面看起来差不多但就是不对"，这类问题极难归因。

---

## 一个可以复用的判断标准

这轮修缺陷 2 时反复用到一条标准，值得单独写下来，因为它能提前分辨
"这个接口以后要不要改"：

> **问：这个描述，在第二个后端上能不能表达？**

- `ClearRenderTarget` 在 pass 内 → Vulkan 表达不了 → 必须现在改形状
- `StoreOp::DontCare` 在 D3D12 上无行为差异 → Vulkan 能表达且有收益 →
  字段必须留，后端忽略它是正确翻译
- `dst_row_pitch` 必填 → Vulkan 没有这个约束 → 是把 D3D12 的要求
  泄漏到了公共 API → 必须改成可选

注意这三条**结论各不相同**，而判断依据是同一条。区分"必须改"、
"必须留但可以不实现"、"必须删"的能力，比记住任何具体结论都有用 ——
因为后端还没写的时候，能依赖的只有这条标准。

---

## 结构审计（第 17 轮）：接口之外的问题

上面六条是**接口形状**的缺陷。第 17 轮做了一次**类层级**的审计，
发现的问题不在接口里，而在实现的组织方式上。结论与修复分开记。

### 对的部分（值得确认，因为它们是设计决策的验证）

**多态边界完全符合设计决策 2。** 全仓库只有 3 个类继承：

```
D3D12Device    final : public Device
VulkanDevice   final : public Device
D3D12CommandList final : public CommandList
```

只有 **2 个抽象基类**，资源层没有多态对象。这条经得起检验：
写完 6900 行 D3D12 后端与 1100 行 Vulkan 后端的过程中，
一次都不需要新增继承。

**`CommandList` 只有一种实现**，没有 immediate/deferred 二分 ——
设计决策 3 也守住了。

### 缺陷 7（严重）：`ResourcePool<T>` 从未实现 —— 已修

八个 `D3D12Device::Destroy` 全是 `{ (void)handle; }`：

```cpp
void D3D12Device::Destroy(BufferHandle handle)  { (void)handle; }
void D3D12Device::Destroy(TextureHandle handle) { (void)handle; }
// ... 另外六个同样
```

`DestroySwapChain` 是**唯一**真正工作的销毁。而 `texture_probe` 与
`render_pass_probe` 都在调用这些 `Destroy` ——
**一个什么都不做却提示成功的 API，比没有更糟**：
调用方以为资源已释放，实际显存单调增长，且没有任何征兆。

连带三个洞：池只增不减、`generation` 恒为 `1`（**悬垂句柄检测完全失效**）、
`MemoryStats::live_*_count` 无从统计。

**成因值得记下来**：M3 时代留的是**诚实**的脚手架，注释明确写着
"现在不做 generation 校验，所以释放后再用的句柄不会被发现"。
M4 时那套脚手架被删掉、换成了真的 `Create*` 实现，
**却没有把 `Destroy` 那一半补上** —— 而脚手架里那句"这个局限是明确的"，
也一起消失了。

**修复**：新增公共层模板 `rhi/resource_pool.hpp`。它与图形 API 无关
（纯粹的 slot + 空闲链表 + 世代计数），两个后端需求完全一样，
所以放公共层而不是各抄一份 —— 抄两份会产生"一个后端能检测悬垂句柄、
另一个不能"这种极难归因的分叉。

同时把设计注释里早已写明的销毁顺序落实了：
**先让句柄失效（防"释放后再用"），再延迟释放 GPU 资源（防 use-after-free）。**
这两件事必须分开 —— 合成一件事正是 UE 引用计数模型的问题所在。

`--contract` 从 39 项增到 **61** 项，新增的 22 项覆盖池的性质。
**可证伪性已验证**：去掉 `Release` 里的 generation 递增 →
`the recycled slot produces a handle UNEQUAL to the old one` 与
`the old handle still does not resolve after the slot was recycled` 双双失败；
把 `Destroy(TextureHandle)` 退回空实现 → 销毁路径的四条断言全部失败。

### 缺陷 8（中等）：`ToD3D12ResourceState` 放错了头文件 —— 已修

它是纯枚举翻译表，却声明在 `d3d12_command_list.hpp` 里。于是
**8 个后端 `.cpp` 全部包含命令列表头**：

| 文件 | 实际用到的 | 修改前 | 修改后 |
|---|---|---|---|
| `d3d12_buffer.cpp` | 只有 `ToD3D12ResourceState` | 包含命令列表头 | 只包含 `d3d12_translate.hpp` |
| `d3d12_texture.cpp` | 同上 | 同上 | 同上 |
| `d3d12_swapchain.cpp` | **什么都不用** | 同上 | **不包含任何翻译头** |
| `d3d12_pipeline.cpp` | **什么都不用** | 同上 | **去掉了多余包含** |
| `d3d12_command_list.cpp` | 4 处调用 | —— | 补上 `d3d12_translate.hpp` |
| `d3d12_device.cpp` | 需要完整类型（`make_shared<D3D12CommandListState>`） | 同上 | 保留（真需要） |
| `d3d12_resources.cpp` | 需要完整类型（`make_unique<D3D12CommandList>`） | 同上 | 保留（真需要） |
| `d3d12_swapchain.cpp` | 需要完整类型（`unique_ptr::reset()`） | 同上 | 保留（真需要） |

**结果：包含命令列表头的文件从 8 个降到 4 个，而剩下 4 个都逐个核实过。**
翻译表移入独立的 `d3d12_translate.{hpp,cpp}`。

**顺带删掉一处死代码**：同一个头里声明的
`ResolveD3D12Resource(BufferHandle)` 从声明那天起**零调用点**，
实现是 `(void)handle; return nullptr;` 加一句 "TODO(M4)"。
句柄池现在是 `ResourcePool` 了，而解析走 `m_buffers.Get(handle)->resource` ——
这个自由函数从未被需要。**死代码不只是占地方**：它让
"这个后端是怎么解析句柄的"多出一个看起来可能的答案。

**这次修改暴露了一处真实的职责错位**（记下来，暂不改）：
`d3d12_swapchain.cpp` 里有两处 `m_command_list_wrappers[slot].reset()` ——
**交换链在负责销毁命令列表**。那是历史原因（M2 做交换链时命令列表
还是每帧重建的），而职责上它属于帧生命周期管理。
移除这处耦合需要先把命令列表的销毁搬回 `D3D12Device`。

### 缺陷 9（中等）：后备缓冲在独立命名空间 —— 已修

后备缓冲原来不在 `m_textures` 池里，而住在交换链自己的**五个并行数组**里：

```
back_buffers          资源（ComPtr）
rtv_handles           RTV 描述符
current_state         资源状态
back_buffer_handles   RHI 句柄
back_buffer_infos     尺寸/格式
```

五个数组描述的是**同一批对象**，而它们必须手工保持同步。后果有两个：

1. 每个操作都要先问"这是后备缓冲还是纹理" ——
   `ResolveResource` / `GetTextureInfoOf` / `GetTrackedState` /
   `SetTrackedState` / `GetRTV` / `GetDSV` **六处都有同一对分支**
2. 判断"是不是后备缓冲"要靠 `FindBackBufferIndex` ——
   它在每次句柄解析时**线性搜索所有交换链的所有后备缓冲**，
   而这个函数在每次 draw 的路径上（`SetRenderTargets` 解析颜色目标、
   `SetBindGroup` 解析纹理都要用）

**修法**：后备缓冲直接建成纹理池条目，带两个标记
（`is_back_buffer` / `swap_chain_index`）。交换链只保留句柄数组。

| 效果 | 改前 | 改后 |
|---|---|---|
| 六处 `if/else` 分支 | 6 处 | **0** |
| 句柄解析成本 | `O(交换链 × 后备缓冲数)` | **O(1)** |
| `FindBackBufferIndex` | 存在 | **整个删除** |
| 并行数组的活代码引用 | 5 个数组 | **0** |

> **这不是"优化"，是把一个错误的模型改对。**
> 后备缓冲与纹理本来就是同一个概念（一张可被绑定为渲染目标的 2D 图像），
> 只是**所有权**不同（DXGI 拥有 vs 池拥有）。
> **用两套数据结构表达同一个概念，代价就必然是对每个操作都要问"我在处理哪一套"。**

顺带得到一条改前**无法表达**的断言：互换性 ——
"销毁离屏资源不会误伤交换链的资源"。改前后备缓冲不在池里，问都问不到。

**这一处修改让一条旧断言失效，而失效的是断言不是代码**：

```
before destroy: live_buffers=1 live_textures=4   ← 原来是 1，因为交换链的 3 张后备缓冲现在也被计数了
after  destroy: live_buffers=0 live_textures=3
```

原来的断言写的是"销毁后 `live_textures` 必须归零"。它失败了，
但**后备缓冲本来就该活着**（交换链还持有它们）——
在此之前它们**根本没被计数**，那才是问题。
所以正确的断言是"恰好剩 3 张后备缓冲"，它同时验证了
"我们创建的两个资源真的释放了"与"交换链的 3 张还在"。

这条经历与第 8 条"判据必须携带被验证性质的信息"是同一族的：
**断言过时与代码出错，看起来一样。** 判断方法是问
"这条断言假设了什么，那个假设还成立吗"。

### 缺陷 10（轻微）：`D3D12Device` 同时是设备与资源管理器 —— 已修

647 行、33 个成员、**9 个资源池**平铺在设备类里，于是
"设备"与"资源仓库"这两个职责在代码形状上完全混在一起。

**但要先说清它不是"类太大"**：它是设计决策 2 的**直接后果** ——
"资源是句柄 + 结构体，不是多态对象"那句话的实现形式就是
"一堆按类型分的池"，而池必须有人持有；在只有一个多态入口（`Device`）
的设计里，持有者只能是 `Device`。

所以修法**不是**"拆一个 `ResourceManager` 出来" ——
那会引入第二个需要互相引用的对象，而它们的关系是
"设备创建资源、命令列表使用资源"，拆开只会让所有权更模糊。

修法是**让这个职责在代码里有名字**：

```cpp
struct D3D12ResourcePools
{
    ResourcePool<D3D12ShaderEntry, ShaderTag>                 shaders;
    ResourcePool<D3D12PipelineLayoutEntry, PipelineLayoutTag> pipeline_layouts;
    ResourcePool<D3D12PipelineEntry, PipelineTag>             pipelines;
    ResourcePool<D3D12BufferEntry, BufferTag>                 buffers;
    ResourcePool<D3D12BindGroupEntry, BindGroupTag>           bind_groups;
    ResourcePool<D3D12TextureEntry, TextureTag>               textures;   // 含后备缓冲
    ResourcePool<D3D12SamplerEntry, SamplerTag>               samplers;

    D3D12DescriptorAllocator descriptor_allocator;
    std::unordered_map<uint64_t, PipelineHandle> pipeline_cache;
    PipelineStats                                pipeline_stats;
};
D3D12ResourcePools m_resources;
```

加上一组**指回池的引用成员**（`m_buffers { m_resources.buffers }` …），
于是 40 多处既有调用点一个字都不用改，而结构上"这些字段属于资源仓库"
变成了显式事实。

**这里也踩了一次"靠碰巧成立"**：第一版写的是
`#define m_buffers m_resources.buffers` 这样的宏别名。
**宏没有作用域** —— 它会泄漏到每一个包含 `d3d12_device.hpp` 的翻译单元，
把任何地方的 `m_buffers` 都悄悄改写掉，包括别的类里同名的成员。
在只有一个后端时它"能用"，但那只是因为还没有第二个地方用这个标识符。
改成引用成员后既有作用域、又有类型安全，初始化顺序也确定。

**保留别名的理由**：本轮目标是"让职责在结构上有名字"，
不是重写所有调用点。一个 40 处改动的 diff 会让
"到底有没有改到行为"变得无法审查。别名的代价是 10 个引用 = 80 字节。

### 缺陷 11（轻微）：`VulkanDevice` 的"未实现"程度不一致 —— 已修

`CreateSampler` 是真实现的（登记 desc + 分配池槽位），
而 `Destroy(SamplerHandle)` 打印 "NOT IMPLEMENTED"。
于是出现**"创建成功了、销毁时告诉你没实现"**——
一个自相矛盾的信号，读到它的人只能得出
"这个后端的销毁路径整个不可信"这个（错误的）结论。

修法是分清楚**两件不同的事**：

| 措辞 | 含义 |
|---|---|
| `NotImplemented` | 这个功能还没做 |
| `NotCreatedYet` | 功能做了，但本后端还没有创建过这类对象，确实没有东西可释放 |

混在一起说会让真正未实现的报错失去信息量。

同时把 Vulkan 的采样器做完整了：`CreateSampler` / `Destroy` /
`SetObjectName` 三个都真实现。

#### 顺带的收获：`ResourcePool<T>` 在第二个后端上零成本复用

这是上一轮把池放在 `rhi/`（而不是 `rhi/d3d12/`）的回报 ——
Vulkan 侧**没有任何一行是为它特制的**，与 D3D12 侧逐字对应。
两边的关键调用是同一对：

```
D3D12 ：return m_samplers.Allocate(std::move(entry));   /  m_samplers.Release(handle, released)
Vulkan：return m_samplers.Allocate(std::move(entry));   /  m_samplers.Release(handle, released)
```

**"两个后端共用一份实现"是一句可以验证的断言，而不是设计声明。**
`--backend-probe` 现在用同一段代码在两个后端上跑完整的生命周期：
创建两个 → 销毁一个 → 计数减一 → 重复销毁不改变计数 →
再创建 16 个 → 全部销毁 → 计数回到基线。

**可证伪性已验证**：在池的 `Release` 里去掉 `--m_live_count`，
两个后端的断言**同时**失败（`live_sampler_count 2 after destroying one,
expected 1`），`--contract` 也同时报两条失败。注入一次抓到三处 ——
这正是"同一份实现"应有的表现。

> **一处刻意的接口扩展**：为了用**返回值**而不是解析日志来做这些断言，
> `MemoryStats` 增加了 `live_sampler_count`。
> 理由是采样器最早能在两个后端上都跑通，于是成了"池的跨后端一致性"
> 唯一可对照的对象。解析 stderr 也能测，但那是脆弱的判据 ——
> 能让生命周期被返回值检查，就值得多一个字段。

### 缺陷 12（中等）：Vulkan 的 before 校验对**每一次正常启动**都报警 —— 已修

`VulkanCommandList::Transition` 在发现调用者声明的 `before` 与图像
真实 layout 不符时会打印一行警告。这条路径本身没问题，
问题在于**有一类"不符"是不可避免的**：

```
vkAcquireNextImageKHR 拿回一张后备缓冲
    -> 规范里呈现引擎不改变 layout，所以**第一次**用这张图时它是 UNDEFINED
    -> 而抽象层的契约是"GetCurrentBackBuffer 返回的图像状态为 Present"
```

调用者没有办法知道"这是这张图的第一次使用" —— 这个信息只存在于后端。
于是**每一次运行、每一张后备缓冲、第一次使用**都会打一行
"fix the call site"。3 张后备缓冲 = 每次启动 3 行，
而调用点是完全正确的。

**这类"必然触发"的警告比没有警告更糟**：它训练人忽略警告，
于是真正的不一致也被淹没在同一段文本里。

**修法**：把这一个组合（后备缓冲 + 真实 layout 是 UNDEFINED +
调用者声明 Present）识别为"不是错误"，从警告里排除。
它之所以安全，是因为在**转出**这个方向上两者语义相同 ——
UNDEFINED 表示内容不可读、可转到任意 layout，而调用者用 Present
想表达的正是"我不打算读它的旧内容"。屏障用的仍然是真实 layout
（UNDEFINED），`srcAccessMask` 仍然是 0，行为与"图真在 Present"完全一致。

排除条件是**结构性收窄**的，不靠人工审查：

```cpp
resolved.layout == VK_IMAGE_LAYOUT_UNDEFINED  &&  before == Present
```

`tracked` 是从 `resolved.layout` 推出来的，所以只要 layout 是 UNDEFINED，
`tracked` 必然是 `Undefined`（永远不等于 `Present`）——
这个条件**不可能**掩盖任何其它组合。

#### 但"让检查变宽松"这件事必须有测试，否则无法审查

这是本轮真正的教训。排除写对了、写多了、写少了，
**日志上的表现完全一样：没有警告**。

于是新增 `Device::GetTransitionStats()`（与 `PipelineStats` 同一个理由：
把"后端发现了调用者的错误"变成返回值，而不是让人去读日志）：

| 字段 | 含义 |
|---|---|
| `total` | 收到的纹理转换次数 |
| `mismatched_before` | 其中 before 与后端记录不符的**真错误** |
| `first_use_after_acquire` | 其中属于"刚获取图像首次使用"的（**不是错误**） |

`--triangle-probe` 现在断言两条，**缺一不可**：

1. 正常跑完 8 帧，`mismatched_before == 0`
   （删掉上面那处排除，这条在 Vulkan 上变成 3 而失败）
2. 故意声明一个错误的 before，`mismatched_before == 1`
   （证明这个检查**还有能力失败**）

第 1 条单独存在是不够的 —— 一个永远返回 0 的计数器能让它通过。
第 2 条就是为了堵住这一点，而它确实堵住了：把 `GetTransitionStats`
改成永远返回 0（但 `total` 照常计数）时，
**第 1 条与 `total` 那条都通过，只有第 2 条失败**。

#### 顺带暴露的一件事：这个测试本身必须"无副作用"

第 2 条的**第一版**写的是 `Transition(bb, CopyDst, ShaderResource)` ——
一个真的会改变资源的转换。它产生了三条校验层错误：

```
VUID-VkImageMemoryBarrier-oldLayout-01211
    newLayout (SHADER_READ_ONLY_OPTIMAL) 与图像的 usage flags 不兼容
VUID-VkPresentInfoKHR-pImageIndices-01430
    呈现时图像处于 SHADER_READ_ONLY_OPTIMAL，必须是 PRESENT_SRC_KHR
```

**这里差点得出一个错误结论。** 第一反应是"这证明了 Vulkan 的
'报告但照发屏障'策略有害"，但那只是一种听起来合理的解释。
于是做了一次对照实验：把同一次调用的 before 换成**正确**的值
（传 `state_before`，此时 `mismatched_before` 保持 0），
**同样的三条 VUID 一条不少地再次出现**。

所以这三条错误与 before 写错、也与"照发屏障"无关，
它们是这次调用**真正要求的东西**造成的：

| VUID | 真正原因 |
|---|---|
| `oldLayout-01211` | 调用者要求转到 `SHADER_READ_ONLY_OPTIMAL`，而交换链图像只带 `TRANSFER_SRC` + `COLOR_ATTACHMENT` usage |
| `pImageIndices-01430` | 测试忘了在这次转换之后转回 `Present` 就 `EndFrame` 了 |

两条都是**调用者自己的错误**，并且在 before 声明正确时照样会发生 ——
也就是说 Vulkan 的"照发屏障"策略确实把调用者要求的转换做了，
错误由调用者自己承担。**"策略有害"这个解释被实验否掉了。**

> **一条元教训**：一个测试失败时，"它证明了我想证明的那件事"
> 是**假设**而不是结论。这里只要不去做那次对照实验，
> 就会在文档里写下一条把自己的测试 bug 当成后端缺陷的结论 ——
> 而它读起来完全合理。

那真正的问题是什么？是**跨后端可比性**：两个后端在"发现 before 写错"
之后动作不同（D3D12 拒绝、Vulkan 照发），于是同一次误用之后
资源状态不一样了，而抽象层没有任何 API 能把它们调和回来 ——
探针接下来无论声明什么 before，都必然在其中一个后端上是错的。

> **所以"故意写错"的测试本身必须无副作用**，否则它测的不是后端的
> 检测能力，而是两个后端的行为差异。改用 `before == after` 之后：
> D3D12 先校验再拒绝、Vulkan 先校验再因 `before == after` 提前返回 ——
> 两个后端都计数加一，而资源一动不动。
> 探针顺带断言了这一点：`GetTextureInfo().current_state` 调用前后相同。
>
> **这个坑的普遍形式**：一个用于验证"错误检测"的测试，
> 如果它触发的错误在两个被比较的实现上有不同的**善后行为**，
> 那么这个测试就不能用来做跨实现比较。要么让错误无副作用，
> 要么就只能各自断言 —— 而后者会让测试固化实现细节。

---

## 第二批：让立方体探针跑在 Vulkan 上（缺陷 13-16）

这一批的目标只有一个：`--cube-probe --backend vulkan` 通过，
且像素与 D3D12 一致。它一共暴露出四个缺陷，其中三个**都是
"一个后端独有的东西"** 这个主题的变体。

### 缺陷 13（严重）：`--backend` 被四个探针静默忽略 —— 已修

```
.\rhi_probe.exe --cube-probe --backend vulkan
[RHI][D3D12] highest shader model: 6.0     <- 跑了 D3D12
```

只有 triangle / swapchain / backend 三个探针收 `BackendApi` 参数。
另外四个（render-pass / texture / cube / scene）是 D3D12 专属的，
却**默默跑了 D3D12**。

**危害不是"能力缺失"，是"错误的信心"**：读日志的人会得出
"Vulkan 的立方体探针通过了"，而 Vulkan 一次都没被碰过。

修法是显式拒绝并退出 2。判据用**白名单**，而且键是
"这个探针收不收 `BackendApi` 参数" —— 那是"它能不能跑 Vulkan"
唯一的事实来源。白名单而不是黑名单，是因为**新增探针时默认是
"必须显式声明支持"，而不是"默认假装支持"**。

### 缺陷 14（中等）：`pDepthAttachment = nullptr` —— 一个静默少做一件事的占位

Vulkan 的 `SetRenderTargets` 里写着：

```cpp
render_info.pDepthAttachment = nullptr;   // 深度附着点等 CreateTexture 落地
```

注释是诚实的，但它的后果值得记：**深度测试完全不生效，且不报任何错。**
立方体照样画出来（探针按面的顺序绘制且关了剔除），只是遮挡由绘制顺序
而不是几何决定。唯一能发现它的是探针里那条"交换绘制顺序，图像必须不变"
的断言 —— 而那条断言的注释恰好写的是 "depth test works"。

> **一个"等某功能落地"的占位，如果它的失败模式是静默地少做一件事，
> 那它就必须配一条能失败的断言。** 否则它会一直躺着，
> 直到有人恰好去查那条路径。

对照 D3D12：那边从一开始就把 DSV 接上了，因为 D3D12 的
`OMSetRenderTargets` 本来就要 RTV 数组 + 单个 DSV 两个参数 ——
**一个"必须填"的接口不会留下这种占位。**
Vulkan 的 `VkRenderingInfo` 允许 `pDepthAttachment` 为 null（那是合法的
"这次不测深度"），于是少填一个字段不会报错。这是"允许省略"的代价。

### 缺陷 15（中等）：重复的顶点 location —— 被一个后端完全忽略的字段

`cube_probe` 与 `scene` 都把两个顶点属性的 `location` 写成 **0**：

```cpp
pos_attr.location = 0;   // POSITION
col_attr.location = 0;   // COLOR0   <- 应该是 1
```

在 D3D12 上**零症状**，因为 `D3D12_INPUT_ELEMENT_DESC` 用
`SemanticName` + `SemanticIndex`，**根本不看 location**。
在 Vulkan 上直接 PSO 创建失败：

```
VUID-VkPipelineVertexInputStateCreateInfo-pVertexAttributeDescriptions-00617
    location (0) is already in pVertexAttributeDescriptions[0]
VUID-VkGraphicsPipelineCreateInfo-Input-07904
    does not have a Location 1 but vertex shader has an input variable at that Location
```

> **这是本项目那条元教训的第二次实例：**
> **一个被某个后端忽略的字段，看起来与一个没用的字段一模一样。**
> 第一次是 `ShaderDesc::entry_point`（D3D12 忽略、Vulkan 必需）。

修法分两层，第二层才是重点：

1. 把那两处改成 0 / 1（texture_probe 早就写对了 —— 说明这个坑
   踩过一次但只修了踩到的那一处）。
2. **在公共层加 `VertexLayout::ValidateLocationUniqueness()`**，
   理由有三：
   * 它是两个后端要求的**并集**（D3D12 不查，但描述必须两边都能用）；
   * 它不依赖 GPU，能跑在 `--contract` 里 —— 在最便宜的测试里拦住；
   * **它保护的是"抽象层承诺的跨后端一致"，不是 D3D12 的正确性。**
     只有 Vulkan 拒绝的话，调用方会得到"这个描述在 D3D12 上行、
     在 Vulkan 上不行"的结论 —— 那正是抽象层承诺不会发生的事。

**可证伪性已验证**：把 `location` 改回重复，**两个后端都拒绝**
（D3D12 从前是静默通过的），报出同一句原因、各自的上下文说明不同。

### 缺陷 16（轻微）：两张从来没被完整执行过的清单

**第一张：Vulkan 的销毁顺序清单漏了 `m_bind_groups`。**
之所以一直没发现，是因为在此之前**从来没有任何探针在退出前建过 BindGroup** ——
三角形探针的管线布局是空的（0 个 set）。
一建 BindGroup 再走到 `vkDestroyDevice`，校验层立刻报
`VUID-vkDestroyDevice-device-05137`。

> **一张"该销毁哪些东西"的清单，如果从来没有被完整执行过，
> 它与一张不完整的清单看起来完全一样。**

**第二张：资源创建的 usage 位。**
DEVICE_LOCAL 缓冲经 staging 上传时，目标必须带
`VK_BUFFER_USAGE_TRANSFER_DST_BIT`，否则报
`VUID-vkCmdCopyBuffer-dstBuffer-00120`。

这里有一个**边界问题**值得单独说：要不要让调用方传
`BufferUsage::CopyDst`？

不要。因为"这个缓冲会被当作拷贝目标"**不是调用方的意图**，
而是本后端实现上传的方式造成的 —— D3D12 上根本没有这个概念
（`CopyBufferRegion` 对任何缓冲都能用，不需要任何 flag）。

> **判据很简单：这个信息调用方有没有？**
> 有就该他声明（`BufferUsage::Vertex` 是他自己的意图，
> 所以 `SetVertexBuffer` 拦得住他的错）；
> 没有就该后端补（staging 上传的目标位调用方无从知道）。

这与 `SetVertexBuffer` 的 usage 检查不矛盾，而是同一条判据的两面。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `--cube-probe --backend vulkan` | **访问违例崩溃** | 通过，退出 0 |
| Vulkan 校验层错误 | 16 条 | **0** |
| 回读像素 | — | `clear=173756 geometry=56644 all_zero=0`，**与 D3D12 逐字节相同** |
| `--contract` | 61 | **64**（+3 条顶点 location 校验） |
| D3D12 全部探针 | 0 失败 | 0 失败（未回归） |

顺带的结构性改动：**`layout` 从 `SwapChainImage` 搬进 `TextureMapEntry`**，
并把两份手写的 layout→state 映射合并成 `ToResourceState`。
理由与 D3D12 侧删掉 `FindBackBufferIndex` 是同一个：
**同一个事实不能有两个来源。**

### 过程中踩到的一个自己的坑（不是代码缺陷）

用 PowerShell 的 `Get-Content -Raw` + `Set-Content` 往这个文件追加内容，
把整份文档写成了乱码 —— 因为 PowerShell 5.1 按 ANSI 读无 BOM 的 UTF-8 文件。
**这正是本仓库 `engine/cmake/README.md` 里已经记录过的第 2 条坑。**

> 纪律：**中文文本一律用编辑工具改，不要用 PowerShell 做字符串拼接。**
> git 里恢复一次就够了（`git checkout -- <file>`），
> 但如果当时已经提交过，恢复的代价就完全不同。

---

## 第三批：VkSampler —— 描述符模型的最后一块（缺陷 17-18）

补上 `VkSampler` 之后，`--texture-probe` 与 `--scene` 也上了 Vulkan。
它们两个合起来覆盖了 set = 2（每材质）那组绑定的全部内容：
`UniformBuffer` + `SampledTexture` + `Sampler`。**那是 M6 材质系统的前提。**

| | 改前 | 改后 |
|---|---|---|
| `--texture-probe --backend vulkan` | 不存在（`--backend` 被忽略） | 通过，退出 0，0 校验错误 |
| `--scene --backend vulkan` | 同上 | 通过，退出 0，0 校验错误 |
| 采样结果 | — | `A=(b=240 g=30 r=90 a=255)`，**与 D3D12 逐字节相同** |
| 接受 `--backend` 的探针 | 4 个 | **6 个**（只剩 `--render-pass-probe`） |

### VkSampler 本身：四处值得记的翻译细节

`vulkan_sampler.cpp` 里四张表各自只有几行，但每一行都有理由：

| 表 | 容易写错的地方 |
|---|---|
| `Filter` | 抽象层当**一个**枚举，Vulkan 拆成 `VkFilter`（min/mag 共用）与 `VkSamplerMipmapMode`（**没有各向异性这一档**）。所以 Anisotropic 不是"某个枚举值"，是"LINEAR + 另外开 anisotropyEnable" |
| `AddressMode` | **名字不对应**：抽象层 `Wrap` = Vulkan `REPEAT`（而 D3D12 那边正好叫 `WRAP`）。这张表不能靠名字对齐来写 |
| `CompareOp` | 非 None 要开 `compareEnable`，**而它会改变采样返回的东西**（返回比较结果而不是纹素值）。不是"顺手打开的开关"，是另一种语义 |
| LOD | `maxAnisotropy` 在关掉各向异性时**必须**是 1.0（不是"随便填"，校验层会报），`maxLod` 要与 `mipLevels` 匹配 |

顺带处理了一个真实的跨后端能力差异：`samplerAnisotropy` 是**可选**设备特性，
而抽象层的 `Filter::Anisotropic` 让调用方可以合法地要求它。
后端只有两个诚实的选择：支持，或明确拒绝。**偷偷降级成 Linear 是最坏的** ——
调用方会以为各向异性生效了，然后去查"为什么斜视地面的纹理还是糊的"。

所以：`vkGetPhysicalDeviceFeatures` 查到就开，没查到 `CreateSampler` 直接拒绝。

> **一处刻意没有做的事**：它没有进 `DeviceCaps`。
> 按本项目的纪律（能力查询走 `DeviceCaps`），它**应该**进 —— 但进了之后
> `--backend-probe` 会断言两个后端的这一项**相等**，而它们本来就可能不等。
> "不等时上层该怎么做"是材质系统（M6）的问题，现在没想清楚。
> 所以先让后端自己拒绝，信息不丢，**把问题留在它该被解决的那一层**。

### 缺陷 17（中等）：同一个概念有两套下标 —— 而且 D3D12 侧修过一次

`VulkanDevice::CreatePipelineLayout` 里有两个 `set_layouts`：

```cpp
std::vector<VkDescriptorSetLayout> set_layouts(slot_count, VK_NULL_HANDLE);  // 按 set 值索引
...
set_layouts[slot] = set_layout;                    // 对：size = max_set + 1 = 3
layout_entry.set_layouts.push_back(set_layout);    // 错：按**声明顺序**追加，size = 1
```

只声明 `set = 2` 一个 set 时，两者分别是 **size 3** 与 **size 1**。
而 `CreateBindGroup` 写的是 `layout->set_layouts[desc.set]` ——
用 set 值索引一个按顺序排的数组，于是越界，被边界检查拦下，报出：

```
[RHI][Vulkan] CreateBindGroup: set 2 is not declared in this layout
                              (highest declared set is 0).
```

> **报错信息把人指向"布局没声明这个 set"，而布局声明了。**
> 这句话本身是对的（数组里确实没有第 3 格），但它描述的**不是**调用方的问题。

而最值得注意的不是这个 bug，是它的**历史**：D3D12 侧修过同一个东西 ——
`CreateBindGroup` 拿 set 号去索引一个按位置排的 `map.srv`，
症状是 `set 2 is out of range`，修法是"按 set **值**索引 + 一个 `present[]` 数组"。

**两个后端、两个文件、同一种错误。** 所以它不是笔误，而是
"同一个概念有两套下标"这个结构本身的必然产物 —— 只要那个结构还在，
它就会在某个新写的地方再长出来一次。

修法因此不是"把 `push_back` 改成先 `resize` 再赋值"
（那只是让两套下标暂时一致），而是**让成员直接采用局部那份已经正确的数组**：

```cpp
layout_entry.set_layouts = set_layouts;   // 一个概念，一套下标
```

顺手修掉了一处真实泄漏：从前成员里只有"真实声明过的"布局，
**空洞里的空布局只存在于局部变量里，从来没被销毁过。**
现在成员是完整的那份，销毁路径自然覆盖到它们。

### 缺陷 18（探针层面，非代码缺陷）：一个没有鉴别力的数字被当成了证据

`--scene` 在两个后端上跑通之后，第一个念头是"比较一下像素数"：

```
D3D12 : geometry=28387
Vulkan: geometry=28405        <- 差 18
```

看起来"几乎一样，挺好"。但**同一后端连跑三次**是：

```
28344 / 28394 / 28337         <- 同后端内波动范围 57
```

**后端内的波动（57）比跨后端的差（18）还大。**
原因是本探针的场景随时间动（`update_object(object, slot, time)`），
所以这个数字里根本没有"后端"这个变量，只有"采样时刻"。

> 这正是本项目元教训第 8 条（"判据必须携带被验证性质的信息"）
> 在**探针层面**的一次复现 —— 而这次不是检查写错了，
> 是**读检查输出的人选错了判据**。

两个命题都值得验证，但它们不是同一个：

| 想证明 | 用哪个探针 |
|---|---|
| 两个后端**逐像素一致** | `--triangle-probe` / `--cube-probe` / `--texture-probe`（静态场景，实测逐字节相同） |
| 同一套上层代码在两个后端上都能跑出**合理的多物体画面** | `--scene` |

现在 `--scene` 的输出里直接印了这句警告，免得下一个人再读错一次。
**一条容易被误读的判据，应该在判据旁边写明它能证明什么、不能证明什么。**

