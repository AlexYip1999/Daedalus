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

---

## 第四批：缓冲的同步与拷贝（缺陷 19-21）

`Transition(buffer)` 与 `CopyBuffer` 在 Vulkan 上分别是**空实现**与
**未实现**。也就是说"显式同步 + 显式拷贝"这套模型在两个后端上
从来没有被一起跑过 —— 而它是 M7 render graph 的地基。

| | 改前 | 改后 |
|---|---|---|
| `Transition(buffer)` / Vulkan | 空实现（什么都不做） | 真屏障 + before 校验 |
| `CopyBuffer` / Vulkan | `NotImplemented` | 真实现 |
| 缓冲初始状态 | 两个后端**各算各的** | 公共层 `InitialBufferState`，7 个用例全部一致 |
| 拷贝结果 | — | 两个后端搬出**逐字节相同**的 1024 字节，且都等于源 |

### 缺陷 19（中等）：缓冲转换在两个后端上"一个校验、一个什么都不做"

这正是审计文档第 7 条（"同一抽象层里两条对称路径校验强度不一致"）
的**第二次出现**，只是这次跨的是后端而不是纹理/缓冲。

第 7 条的修法是"把缓冲的状态也变成可查询的"（`BufferInfo::current_state`），
D3D12 侧照做了 —— 而 Vulkan 侧的 `Transition(buffer)` 仍然是一句
`NotImplemented`。于是**调用方在 Vulkan 上写错 before 不会有任何反应**，
而在 D3D12 上会被拒绝。

修法照抄 D3D12 的纪律：先校验、不符就拒绝、不静默继续。
另外加了一条 D3D12 没有的检查：**缓冲不接受图像专有的状态**
（`RenderTarget` / `DepthWrite` / `DepthRead` / `Present`）。

> 为什么这一条必须有：从前函数是空实现，这个错误**无从表达**；
> 有了实现之后，`ToVkState(RenderTarget)` 会被翻成
> `COLOR_ATTACHMENT_OPTIMAL` 那一组 stage/access，发出一条
> **看起来合理但毫无意义**的屏障 —— 而缓冲真正的用途（比如它其实是
> 个顶点缓冲）反而没有被同步。**一个能被表达但语义错误的请求，
> 比一个无法表达的请求更危险。**

### 缺陷 20（中等）：缓冲的初始状态，两个后端依据不同的输入

两边各算各的，而且**输入都不一样**：

```
D3D12 ：看堆类型（READBACK 堆 -> CopyDst）
        而堆类型由 `CpuWritable && CopyDst` 决定
Vulkan：看 usage 里的 CopyDst 位
```

分歧出现在"带 `CopyDst` 但不带 `CpuWritable`"（设备本地的拷贝目标，
比如计算着色器写入顶点缓冲、从 staging 拷进设备本地缓冲）：

| 用例 | D3D12（原来） | Vulkan（原来） |
|---|---|---|
| `CopyDst` only | `Common` | `CopyDst` |
| `Vertex \| CopyDst` | `VertexBuffer` | `CopyDst` |

**危害不在状态本身，在于调用方会拿 `GetBufferInfo().current_state`
去写 `Transition` 的 before** —— 同一段代码必然在其中一个后端上被
"before 不符"拒绝，而那个报错指向的是调用方。

【它为什么一直没暴露】因为当前所有探针的回读缓冲都恰好同时设了
`CpuWritable | CopyDst`，而那个组合两边恰好一致。
**"两个后端碰巧一致"和"两个后端必然一致"是两件事** ——
后者需要把规则收进公共层，见 `types.hpp` 的 `InitialBufferState`。

【它为什么现在暴露】因为缺陷 19 的修法让 Vulkan 开始**真的校验**。
一个让检查生效的改动，会把它周围所有潜伏的不一致一起照出来 ——
这是修检查类缺陷的常见副作用，也是它的价值。

**可证伪性已验证**：把两个后端同时还原成原来的判据，
`--backend-probe` 的 7 个用例里**恰好 2 个**报 DISAGREE ——
正是上面表格里那两行，不多不少。

> 这里返工过一次，值得记：第一次只还原了 Vulkan 一侧，
> 看到 3 个 DISAGREE 就以为验证完了。但 D3D12 那时**已经改成
> 统一规则**了，所以那个实验根本没重现"修复前"的状态。
> **要重现一个分歧，必须把构成分歧的**双方**都还原。**
> 只改一边得到的数字看着像证据，其实是另一回事。

### 缺陷 21（严重）：没有交换链时 `EndFrame` 直接崩

`--backend-probe` 只建缓冲、不建交换链（它比的是能力，不需要窗口）。
在 D3D12 上完全正常，在 Vulkan 上访问违例，校验层报两条：

```
VUID-VkSubmitInfo-pSignalSemaphores-parameter   invalid VkSemaphore 0x0
VUID-vkQueueSubmit-pWaitSemaphores-03238        no way to be signaled
```

根因：`EndFrame` **无条件**等 `slot.image_available`、无条件发
`render_finished`。而这两个信号量都只在有交换链时存在 ——
没有交换链就没有 acquire，`image_available` 永远不会被 signal，
`GetRenderFinishedSemaphore()` 也取不到东西。

**这是一个中立性缺口，不只是"少了点健壮性"**：
同一段上层代码在 D3D12 上跑得好好的，在 Vulkan 上崩 ——
而"帧生命周期"这个概念本身并不隐含"必须有交换链"
（纯计算/传输工作、无窗口的工具都是合法用法）。

修法的关键在于**判据摆在哪一侧**：

```cpp
const bool acquired_this_frame = m_image_acquired && GetRenderFinishedSemaphore() != VK_NULL_HANDLE;
```

`EndFrame` 里那段注释本来就写着"**同步原语的消费不能条件化**"，
而那条教训针对的是"已经 acquire 了却因为没录命令就跳过提交"。
现在的条件是**"有没有 acquire 过"** —— acquire 了就一定提交并呈现，
没 acquire 就没有信号量需要消费。**条件摆在"获取"那一侧，
而不是"有没有命令"那一侧。**

### 顺带修掉的一处：staging 上传后没有"可见性"屏障

D3D12 的 `UploadBufferInitialData` 收一个"最终状态"，在拷贝之后发一条
`COPY_DEST -> 最终状态` 的屏障。Vulkan 侧**没有对应的一步**。

缺它的症状是"看起来完全正常"：`vkWaitForFences` 只保证写入对
**主机**可见（它是 host 侧的同步点），而后续提交里着色器读是
**设备侧**的读取，两者之间没有建立内存依赖。多数时候驱动会兜住，
压力大时就是花屏。

现在在同一次提交里补了一条 `TRANSFER_WRITE -> ALL_COMMANDS` 的屏障。

> **为什么必须发生在同一次提交里**：放到外面（靠调用方的 Transition）
> 不行 —— 调用方拿到句柄时上传早已完成，它无从知道要补这样一条屏障。
> **后端自己的实现细节造成的同步需求，必须由后端自己满足。**
> 这一条与上一批"TRANSFER_DST 由后端自己加"是同一条判据的两面。

### 一处"注释必须随实现更新"的实例

`TransitionStats::total` 的注释原本写着"**不含缓冲**"，理由是
"Transition(buffer) 还是 NotImplemented，计进来会让分母混进不做检查的那一半"。
那个判断在当时是对的，现在过期了 —— 所以注释改写成"含缓冲"，
并**保留了那段历史**：它记录了一个判断在什么时候成立、又因为什么
不再成立。删掉它，下一个人就不知道"为什么当初只数纹理"，
也就无从判断现在该不该改回来。

---

## 第五批：能力字段说的必须是"能用"（缺陷 22-23）

### 缺陷 22（严重）：`DeviceCaps` 里有两个字段在撒谎

```
Vulkan 报 max_push_constant_size = 256，而 SetPushConstants 是 NotImplemented
两个后端都报 timeline_fence = true，而 CreateFence 在**两个后端上**都是 NotImplemented
```

而 `--backend-probe` 当时的两条断言是：

```cpp
Step(ca.max_push_constant_size > 0 && cb.max_push_constant_size > 0, ...)
Step(ca.timeline_fence && cb.timeline_fence, ...)
```

**两条都通过了。**

> **一条只读字段的断言，检查的是"后端填了什么数字"，
>   而不是"后端能不能做那件事"。**
> 两者在"字段填对、实现缺失"时完全脱节 —— 而那正是最危险的情形，
> 因为数字看起来是对的。

这个结构体的语义从头就没定死。倒回去看，`timeline_fence` 报 true 的
两种心态都"有道理"：
* Vulkan 侧写的是 `= true; // Vulkan 1.2 起是核心` —— 回答的是
  "**设备有没有**"
* D3D12 侧**连赋值语句都没有** —— 它吃的是结构体的默认值 `true`。
  一条默认为"能"的能力字段，就是**一条没人做过的声明**。

而渲染层读这个结构体是为了**做决定**（头部注释写明的）。所以它必须
回答"**我能不能用**"，否则它诱导渲染层去调用一个没有实现的东西。

**修法分三处：**

1. `timeline_fence` 的默认值改成 `false`（顺带修掉 D3D12 那个"没人做过的声明"）
2. Vulkan 侧显式写 `false`，并把"什么情况下它会变回 true"写在旁边：
   **接口上出现 `SignalFence` / `WaitFence` 且两个后端都实现。**
   因为现在的问题不止是 `CreateFence` 没实现 —— 抽象层
   **根本没有等/发 fence 的操作**，所以即使实现了它，拿到的句柄也无从使用。
3. 探针的两条断言改成**去用一次**（见下）

### 缺陷 23（严重）：探针里那两条"验证能力"的断言，改了三次才对

这一节记的是**我自己写检查时踩的三个坑**，因为它们的形态各不相同。

**第一坑：用错了输入。**

第一版写的是"按 `ca.max_push_constant_size` 建一个布局，两个后端都建"。
`ca` 是 **D3D12** 的 caps。于是这条断言测的是
"D3D12 的数字（64）在两个后端上都能用"，**Vulkan 自己报的数字从来没被测过**。

改成"各自用自己的数字"之后才对。

**第二坑：验证被别的东西覆盖了。**

为了确认断言能失败，我把 Vulkan 的上限谎报成 100000。断言照样通过。
查下来是：那个赋值写在 `FillCaps` 早期，而后面还有一行
`m_caps.max_push_constant_size = props.limits.maxPushConstantsSize;`
**把谎覆盖回真值了**。也就是说那次"注入"根本没有生效。

**第三坑：断言能抓的东西比它看起来少。**

即使把谎写对位置，这条断言**仍然抓不到**它 —— 因为后端自己的守卫
读的就是同一个被改过的字段（100000 不大于 100000），而
`vkCreatePipelineLayout` 在校验层报 VUID 之后**依然返回成功**，
于是 `IsValid()` 为真。

所以最终把它诚实地写成两句话：

| | |
|---|---|
| **能抓** | 布局路径整个坏掉（返回空句柄）。实测方式：在 Vulkan 上改成"有 push constant range 就返回空"，断言立刻失败 |
| **抓不到** | 后端谎报一个比自己真实上限更大的数字 |

> **一条只能证明"没坏"的检查，不能拿来证明"数字是对的"。**
> 要真正验证它，需要一条读 push constant 的着色器：推一个值进去，
> 让它影响可见输出。**那件事没有做** —— 而这段话就写在断言旁边，
> 不让上面那句 `ok` 冒充它。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `SetPushConstants` / Vulkan | `NotImplemented` | 真实现（含 4 字节对齐、布局未声明、超长三种检查） |
| `timeline_fence` | 两个后端都 `true`（一个是默认值） | 两个后端都 `false`，并写明何时变回 true |
| 能力断言 | 读字段 | 去调用 API，并按各自报的数字 |
| `--backend-probe` | 通过（在撒谎的同时） | 能抓到其中一类谎 |

【`SetPushConstants` 的一个设计点】抽象层签名是
`SetPushConstants(data, size)` —— **没有 stageFlags**。而
`vkCmdPushConstants` 必须要它。这个参数由后端从布局里取
（`VulkanPipelineLayoutEntry::push_constant_stages`），
因为 **D3D12 没有这个概念**（那边按 b 寄存器的使用决定可见性，
不由调用方声明）。把它加进接口就等于把一个只有一个后端需要的字段
推给所有后端 —— 而那正是抽象层要挡掉的东西。

---

## 第六批：把 push constant 从"layout 能建"验到"值真的到了"

上一批的结尾写着这样一句：

> 判据只能证明"没坏"，不能拿来证明"数字是对的"。要真正验证它，
> 需要一条读 push constant 的着色器：推一个值进去，让它影响可见输出。
> **那件事没有做。**

这一批就是去把它做掉。

### 手法：用"移出视口"作为判据

`triangle.vert.hlsl` 本来就把顶点位置写死在一个表里、不读任何资源。
加一个 push constant 偏移之后，三角形的位置**完全由它决定** ——
于是推一个足够大的偏移（`(10, 10)`，远在 NDC 之外）就能让它整块
离开视口。

```
推 (0,0)：  readback: clear=173952  triangle=52004
推 (10,10)：geometry pixels = 0  (was 52004)
```

**为什么用全有/全无，而不是"移动了多少然后比对位置"**：
后者需要一个容差，而容差是可调的 —— 一个可调松紧的判据容易被调松到
永远通过。全有/全无没有这个问题。

**为什么基线数字也必须断言**：`52004 -> 0` 里的 `52004` 是判据的一部分。
少了它，"偏移之后是 0"读起来像"什么都没画"，而有了它才读得出
"本来在那里，推了偏移之后不见了"。

### 可证伪性：把 Vulkan 的 `SetPushConstants` 改回空实现

```
push constant offset (10.0, 10.0): geometry pixels = 52004 (was 52004 ...)
a pushed offset actually reached the shader (triangle left the viewport)  FAILED
```

**两个数相等** —— 这正是"推了但没生效"的正确签名。断言失败，退出码 1。

### 顺带修掉的一处：我自己写的两个数用了两把尺子

第一次跑负例时打印的是：

```
geometry pixels = 56448 (was 52004 before the offset)
```

而当时 push constant 是空实现，**正确结果本应是两个数相等**。
差 4444 让我去查"为什么推了偏移几何反而变多" —— 那是条错的路。

根因：第一处计数用的是原判据（`brightest > 90 && 饱和度 > 40`），
我在第二处写的是另一个（`任一通道 > 40`）。**两个数不是同一个量。**

> **凡是要放在一起比较的两个数，必须来自同一段代码。**
> 复制一份表达式"看起来一样"是靠不住的 —— 改一处就会分叉。

修法是把判据提成一个 `IsGeometryPixel(r, g, b)`，两处都调它。
修完之后负例打印的就是 `52004 (was 52004)`。

### 一个前提失效时，唯一能指向根因的是当初写下的那句话

给 triangle 着色器加上 `register(b0)` 之后，`--shader-probe` 立刻红了：

```
[shader-probe] FAILED: CreateGraphicsPipelineState returned hr=0x80070057
```

它用的是**一个完全空的根签名**，而那段代码的注释写着：

> 一个完全空的 root signature：没有任何参数、没有静态采样器。
> **之所以能是空的，是因为 triangle 着色器不引用任何资源** ——
> 这是 M3 刻意设计的。

前提变了，那句话就是唯一指向根因的线索。修法是把根签名改成
"一个 b0 的 32 位常量参数"，**按 `d3d12_pipeline.cpp` 里
`CreatePipelineLayout` 的同一套写法构造** —— 探针不该用与引擎
不同的方式表达同一个东西，否则它验证的就不再是引擎会走的那条路径。

> **把前提写下来，前提失效时才有东西可查。**
> 这也解释了为什么本仓库的注释里到处是"之所以…是因为…"。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| push constant / 两个后端 | 只验到"布局能建" | **值真的到达着色器**（52004 → 0，两个后端数字相同） |
| `--shader-probe` | 空根签名（前提已失效） | 一个 b0 常量参数，与引擎同一套写法 |
| `IsGeometryPixel` | 两处各写一遍判据 | 一处，两处共用 |

---

## 第七批：并行数组的第二次出现（缺陷 24）

### 缺陷 24（中等）：D3D12 侧有**五个**按 frame slot 对齐的并行数组

```cpp
std::vector<ComPtr<ID3D12CommandAllocator>>         m_command_allocators;
std::vector<ComPtr<ID3D12GraphicsCommandList>>      m_command_lists;
std::vector<std::unique_ptr<D3D12CommandList>>      m_command_list_wrappers;
std::vector<std::shared_ptr<D3D12CommandListState>> m_command_list_states;
std::vector<uint64_t>                               m_frame_fence_values;
```

**这与缺陷 9（后备缓冲的五个并行数组）是同一个形状。** 那次修法是把它们
并进池条目，顺手删掉了 `FindBackBufferIndex` —— 而同一形状在帧槽这里
一直留着。

**危害与缺陷 9 相同、也相同地不显眼**：五个数组必须保持下标对齐，
而"必须一起改"的地方有五处（创建 / 两处清理 / `BeginFrame` / `EndFrame`）。
漏掉一处的症状**不报错** —— 某个 slot 的包装对象还是上一帧的。

> 判据不是"现在对不对"，而是"**加第六个字段时会不会漏**"。

修法是并成一个 `D3D12FrameSlot`。Vulkan 侧的 `FrameSlot` 早就是这个形状，
两个后端现在用同一种方式表达同一个概念。

### 这次修的价值立刻就显形了：编译器抓到了 grep 漏掉的两个文件

我改之前 grep 的是 `d3d12_device.cpp`，以为使用点都在那里。
编译立刻报了另外**两个文件**：

```
d3d12_swapchain.cpp(314)  m_command_allocators: undeclared identifier
d3d12_resources.cpp(410)  m_command_allocators: undeclared identifier
```

`d3d12_swapchain.cpp` 在 `ResizeSwapChain` 与设备销毁路径里也要走
同一套"关列表 → Reset 分配器"的序列；`d3d12_resources.cpp` 的
`GetCommandList()` 要用分配器创建列表。

**这就是这次重构真正买到的东西**：从前"还有哪些地方碰这五个数组"
要靠人 grep（而人 grep 会漏，比如我这次就漏了两个文件）；
现在它是编译错误。

> **grep 找的是"我记得要找的名字"，编译器找的是"所有真实存在的引用"。**
> 把一个隐式约定（"这五个数组要一起改"）变成一个类型之后，
> 那个约定就再也无法被违反 —— 不是因为它被记住了，是因为它不可能被写出来。

### 另一处顺带消失的写法陷阱

原来是 `std::vector<ComPtr<T>>`，注释里提醒过：

> 注意这一行必须写成 `vector<ComPtr<T>>`，**不能**写成 `ComPtr<vector<T>>`。
> ComPtr 删除了拷贝赋值，而 `std::vector` 需要它。

`ComPtr` 变成结构体成员之后，那个陷阱**连可以写错的形状都没有了** ——
写不出 `std::vector<D3D12FrameSlot>` 之外的任何东西。

> **附带的好处往往比主要的那个更耐用。**

### 验证方式

这是一次纯重构，所以判据是"行为逐字节不变"：

| 检查 | 结果 |
|---|---|
| `--cube-probe` 两个后端 | `clear=173756 geometry=56644 all_zero=0`，与重构前相同 |
| `--triangle-probe` 两个后端 | `clear=173952 triangle=52004`，与重构前相同 |
| `--texture-probe` 两个后端 | `A=(b=240 g=30 r=90 a=255)`，与上传纹素相同 |
| `--selftest`（专测帧生命周期误用） | 三个误用用例仍被检出，退出 0 |
| 验收脚本 `no allocator reset failure` | 通过 —— **这正是本次最可能弄坏的那条** |
| 五个旧数组名 | 全仓库只剩注释里的历史说明 |

最后一条值得单独说：`--selftest` 与验收里那条"分配器重置没有失败"
是这次重构**唯一真正可能弄坏的东西**（分配器与命令列表的生命周期
被搬动了），而它们都专门覆盖那条路径。

---

## 第八批：把最后一个 D3D12 专属探针搬上双后端（缺陷 25-28）

这一批的起点是一个小改动：给 `--render-pass-probe` 加 `BackendApi`
参数（它是最后一个 D3D12 专属的渲染类探针，而且全程不用着色器，
最容易跨后端）。

**然后它一次报出四个互不相关的问题。** 这正是"证伪点"该有的产出 ——
把同一段上层代码跑在第二个后端上，是发现"两个后端的约束不一致"
唯一可靠的手段（这一批里有两处就是这么来的）。

### 缺陷 25（中等）：`CopyTextureToBuffer` 的 pass 内守卫，Vulkan 侧缺失

D3D12 侧的 `CopyTextureToBuffer` **一直有** `m_in_pass` 守卫；
Vulkan 侧没有。于是同一段误用代码在 D3D12 上被正确拒绝、
在 Vulkan 上照发命令 —— 而这个函数内部会发**两条屏障 + 一条拷贝**，
三条都不允许出现在 render pass 内。一次误用产出 **6 条校验层错误**：

```
VUID-vkCmdPipelineBarrier-None-09553        can not be called inside
                                            a dynamic rendering instance
VUID-vkCmdPipelineBarrier-None-09554        只能含 memory barrier
VUID-vkCmdPipelineBarrier-srcStageMask-09556
VUID-vkCmdCopyImageToBuffer-renderpass      must only be called outside
（两条屏障各三条，加上拷贝一条）
```

**它是被 `--render-pass-probe` 上双后端抓到的** —— 那条探针里本来就
有一节专门在 pass 内调这三个命令验证它们被拒绝，而那一节在 Vulkan 上
从来没跑过。

### 缺陷 26（中等）：Vulkan 的 `GetMemoryStats` 有两处硬编码的谎

```cpp
stats.live_buffer_count  = 0;  // 缓冲池尚未实现，所以确实是 0
stats.live_texture_count = 0;  // 同上
```

那句注释在写下时是对的，但**缓冲池与纹理池此后都实现了**，而这两行
没有跟着改 —— 于是它们变成了一条谎：池里明明有活的缓冲与纹理，
查询却报 0。

抓它的正是同一条探针：它断言
`live_*_count is non-zero while resources exist`，在 D3D12 上一直通过，
在 Vulkan 上第一次跑就失败：`before destroy: live_buffers=0 live_textures=0`
—— 而那时池里确实有 2 个缓冲、2 张纹理。

> **探针是对的，后端是错的。**

这是"能力/统计字段说'能用'不说'硬件有'"那条规矩的第二次实例
（第一次是缺陷 22 的 `timeline_fence` 与 `max_push_constant_size`）。

### 缺陷 27（严重）：两个探针的 `ok` 是覆盖式赋值 —— 打了 FAILED 却退出 0

`render_pass_probe.cpp` 15 处、`texture_probe.cpp` 16 处，全都是：

```cpp
ok = Step(condition, "message");     // 覆盖
```

而不是：

```cpp
ok = ok && Step(condition, "message");   // 累加
```

后果是**一个靠后的断言只要通过，就会把前面失败的记录擦掉**。
它立刻显形了 —— 注入缺陷 26 之后：

```
live_*_count is non-zero while resources exist            FAILED
live_*_count decreases by exactly one per Destroy          FAILED
exactly the swap chain's 3 back buffers remain             FAILED
=== render pass probe FAILED ===
（而进程退出码 = 0）
```

**三行 FAILED，退出码 0。** 任何按退出码判断的脚本都会把它当成通过。

【为什么修成 `&=` 而不是与 cube_probe 一致的 `ok = ok && Step(...)`】
后者**短路**：一旦 ok 变假，后面的 Step 调用整个不执行。而 Step 的条件
里可能有副作用（如 `Step(device->CreateTexture(...).IsValid(), ...)`），
于是"一个断言失败"会级联成"后面什么都没做"。

`&=` 无条件求值，所以它是一次**纯粹**的累加修复 ——
除了 ok 不再被擦掉，执行路径一个字节都没变。附带好处是一次运行
能看到全部失败，而不是修一个跑一次。

修完立刻验证：注入同一个缺陷，退出码从 0 变成 1。

> **判据**：一个"报告了 FAILED 却退出 0"的检查，与一个从不失败的检查
> 在脚本眼里完全一样。这与元教训第 10 条同源 ——
> 检查的结论必须真的能到达做决定的那一处。

### 缺陷 28（轻微）：验收脚本按**断言原文**匹配

验收脚本里有一条：

```powershell
if ($rpOut -match 'current_state reflects the real tracked state\s+ok')
```

它匹配的是探针里那条**断言消息的原文**。本轮把那条断言的措辞改了
（改成"两者之一"，理由见下），于是这一条红了 —— **而失败的是检查，
不是代码**。

改成匹配一条**稳定的打印**（`target current_state = \w+`）：它的作用是
"这一节确实跑了"，而"那条断言是否通过"由上面那句 `$rpFailed` 扫描覆盖。

> 按断言原文匹配是脆的：改措辞是一次合法重构，却会静默地让检查失效，
> 或者像这次一样红在一个与它无关的改动上。

### 顺带：两条只在 D3D12 上成立的断言被改成断言"性质"

**① `current_state` 的具体值。** 探针在那之前做了一次**故意的** before
误用，而两个后端的善后动作不同：

| | 动作 | 结果状态 |
|---|---|---|
| D3D12 | 拒绝 | 仍是 `RenderTarget` |
| Vulkan | 报告但仍发屏障 | 变成 `ShaderResource` |

所以断言某个具体值等于断言某个后端。改成"两者之一"——
仍能抓到"状态变成垃圾"，又不会让探针只在一个后端上成立。
**断言越具体，能覆盖的后端越少。**

**② `pending_retire_count >= 2`。** 契约是"销毁的资源不会在 GPU 还可能
用到它时被释放"，而两个后端用不同手段达成：D3D12 交给按 frame slot
分槽的退役队列，Vulkan 直接 `WaitIdle` 之后立即释放。
断言"被排队"等于**把一个实现手段当成了契约**。

它降级成了打印。这不是"懒得断言"，而是承认：剩下的"资源何时真正释放"
在单队列 + 无退役队列的后端上**没有跨后端的可观测量** ——
写成断言只能写成 `pending_retire >= 0`，那是一个恒真的检查。

契约的两个可观测后果探针里都已经有了：句柄立刻失效、跑够帧数后一切归位。

### 顺带：给 Vulkan 补上最后一个**能工作**的缺口

`ClearRenderTarget` / `ClearDepth` 在 D3D12 上有实现、Vulkan 是
`NotImplemented`。而 Vulkan 侧的注释把它记成"抽象层尚未解决的裂缝"：

> 它需要把图像转到 TRANSFER_DST、调用 vkCmdClearColorImage、再转回
> 调用者想要的状态 —— 而"调用者想要的状态"它不知道。

**前半句是对的，但它选错了手段。** `vkCmdClearColorImage` 确实要求
GENERAL / TRANSFER_DST，而且执行完布局**留在 TRANSFER_DST** ——
所以它天生会改变状态，与 D3D12 的"清屏不改变状态"对不上。

Vulkan 还有另一条路：**一个 `loadOp = CLEAR`、没有任何绘制的
render pass**。附着点在 pass 开始时被清除，然后 pass 立刻结束 ——
图像留在**附着点布局**，也就是它进来时的布局。

| | 要求 | 出去时 |
|---|---|---|
| `vkCmdClearColorImage` | TRANSFER_DST | 还是 TRANSFER_DST |
| `loadOp = CLEAR` 的空 pass | COLOR_ATTACHMENT_OPTIMAL | 还是 COLOR_ATTACHMENT_OPTIMAL |

后者与 D3D12 的语义**逐字对应**。

> **教训**：在下结论说"两个 API 语义不等价"之前，先把那个 API 里
> 所有能达成同一效果的路径列一遍。空 pass 这条路一直在那儿，
> 只是第一版没想到。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `--render-pass-probe` | D3D12 专属 | **两个后端**（`--backend` 白名单因此空了） |
| Vulkan 校验层错误 | 16 条 | **0** |
| `ClearRenderTarget` / Vulkan | `NotImplemented` | 真实现（空 pass） |
| pass 外的独立清屏 | **两个后端都没有测试** | 有正向测试：清颜色 B，回读 9/9 |
| `live_*_count` / Vulkan | 硬编码 0 | 真实值，且与 D3D12 口径一致 |
| 探针 `ok` 累加 | 两处文件共 31 处覆盖式 | `&=`，退出码可信 |

**一个此前从未被验证的行为**：pass 外的独立清屏。本探针原来只用它做过
一件事 —— 在 pass 内调用、验证被拒绝。也就是说一个**什么都不做直接
return** 的实现能让此前每一处断言都通过。新加的判据是"清一个与 A 明显
不同的颜色 B，回读必须全部是 B"，两个颜色互相钉住。

### 一个重复踩到的坑

改验收脚本时给 `.ps1` 加了中文注释，脚本**直接解析失败**：

```
Unexpected token '}' in expression or statement.
```

原因是 PowerShell 5.1 把无 BOM 的文件按 ANSI 读，中文的 UTF-8 字节
被误解码，产出打乱括号/引号的垃圾。**这正是 `engine/cmake/README.md`
里第 2 条已经记过的坑，而我又踩了一次。**

现在文件里非 ASCII 字节回到原来的 12 个（只在第 1 行），
并且在那段注释旁写明了"这个文件按 ANSI 读，保持 ASCII"。

---

## 第九批：把"失败进不了退出码"这一类堵死（缺陷 29）

### 缺陷 29（严重）：上一批只治了症，没有断根

上一批把 `render_pass_probe` 与 `texture_probe` 里 31 处 `ok = Step(...)`
改成了 `ok &= Step(...)`。那修好了**当前这份代码**，但没让这类错误
不可能再发生 —— 下一个人新写一行 `ok = Step(...)` 就复发。

而且"失败进不了 ok"其实有**两个**机制，改 `&=` 只堵住了一个：

| 机制 | 形态 | 上一批之后 |
|---|---|---|
| ① 覆盖 | `ok = Step(...)` —— 擦掉之前的失败 | 已修（31 处） |
| ② 丢弃 | `Step(...)` —— 返回值根本没接 | **没查过** |

② 在本仓库里**真实存在**：`scene.cpp` 有三处
`Probe::Step("scene", ...)` 丢掉了返回值。它们恰好被
`scene_ok = not_blank && has_geometry && many_colors;` 覆盖了，所以没出事 ——
但那是"碰巧"，与缺陷 9/24 那两次是同一句话。

### 修法：把记账从 `ok` 里搬出来

六个探针的 `Step` 现在自己累计失败次数，**退出码由计数决定**：

```cpp
// 退出码不看 ok，看这个计数
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok) { ++g_step_failures; }
    ...
    return ok;
}
...
const bool all_passed = ok && g_step_failures == 0;
std::fprintf(stderr, "\n=== x probe %s ===\n", all_passed ? "DONE" : "FAILED");
return all_passed ? 0 : 1;
```

于是上面两个机制**同时失效**：不管 `ok` 怎么写，失败都进过计数器。

这不是新发明的形状 —— `contract_test.cpp` 从第一天起就用
`g_failures` 计数，从来没这个毛病。**现在六个探针都是那个形状了。**

### 可证伪性：把覆盖式写法和一个真失败同时放回去

注入两处：
1. 把最后一条断言改回 `ok = Step(...)`（覆盖式）
2. 把 Vulkan 的 `GetMemoryStats` 还原成硬编码 0（制造 3 个真失败）

结果：

```
live_*_count is non-zero while resources exist          FAILED
live_*_count decreases by exactly one per Destroy        FAILED
exactly the swap chain's 3 back buffers remain           FAILED
=== render pass probe DONE ===        <- ok 被最后那条覆盖回了 true
（退出码 = 1）
```

**退出码对了，而总结行错了。** 这暴露出一处新的不一致：总结行还在看 `ok`。
所以顺带把两者统一成同一个值（`all_passed`）——
**一个程序里同一个判断有两处来源，就迟早会给出两个答案。**

### 顺带：我自己在批量替换时改错了一处

把六个探针的最终返回改成看计数时，我用了一个**过于通用的模式**：

```
替换 "return ok;"  ->  "return (ok && g_step_failures == 0) ? 0 : 1;"
```

而 `swapchain_probe.cpp` 里 `return ok;` **只出现一次** ——
它是 **`Step` 函数自己的返回**，不是探针的最终返回（那个是 `return 0;`）。
替换之后：

```cpp
bool Step(bool ok, const char* what) { ...; return (ok && g_step_failures == 0) ? 0 : 1; }
```

`Step` 返回 `int` 被转成 `bool`，而**含义反了**：断言通过时返回 0（false），
于是每个 `if (!Step(...))` 都触发早退。症状是探针在第一条断言之后
就静默返回，退出码 1，而**一行 FAILED 都没有**。

抓到它的是全量回归里那条反常的记录：

```
--swapchain-probe    exit=1     failed=0      <- 退出 1 却没有失败
```

> **"退出 1 但没有失败"和"退出 0 但有失败"是同一类问题的两面：
> 退出码与失败记录不一致。** 上一批修的是后者，这一批自己造出了前者，
> 而两者都是靠**同时看这两个数**发现的。

教训：**批量替换的模式要匹配"它是什么"，不是"它长什么样"。**
`return ok;` 与 `return ok ? 0 : 1;` 长得完全不同，而前者是 `Step` 的、
后者才是探针的 —— 用文本模式去区分它们，就是在赌它只出现一次。
（同一族的历史：`push_back` → `Allocate` 的批量替换曾让 PSO 缓存注册
变成不可达的死代码，编译器只说"index 未声明"。）

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 失败进退出码的机制 | 靠每处 `ok` 写对 | **由计数决定**，两种机制都失效 |
| 总结行与退出码 | 两处各自看 `ok` | 同一个 `all_passed` |
| 六个探针 | 形状不一（3 种写法） | 与 `contract_test` 同一种形状 |

---

## 第十批：调试命名与调试标记（缺陷 30、31）

这一批的起点是一个很窄的观察：

> `Device::SetObjectName` 有三个重载，两个后端全是桩，而且**全仓库零调用点**。

顺着它查下去，发现的不是"少写了一个函数"，而是**一个跨后端分歧**，
外加一个把项目纪律写在注释里、然后第三次违反它的例子。

### 缺陷 30（严重）：同一个 `debug_name`，D3D12 上是名字，Vulkan 上是空气

事实清单（每一条都查过，不是推断）：

| | D3D12 | Vulkan |
|---|---|---|
| 创建时把 `desc.debug_name` 存进池条目 | 是 | 是 |
| 创建时把名字交给调试工具 | 是（`ID3D12Object::SetName`） | **否** |
| 唯一一处交给调试工具的代码 | —— | `SetObjectName(sampler)`，**没人调** |
| `SetObjectName` 三个重载 | 桩 | 桩 |

净结果：**同一份上层代码，抓一份 D3D12 的帧每个对象都有名字，
抓一份 Vulkan 的帧每个缓冲、纹理、管线都叫 unnamed ——
而名字就躺在内存里没人用。**

【为什么这算缺陷而不是"待办"】
因为它的症状是**两个后端表现不一致**，而不是"功能缺失"。
功能缺失会有人报错；不一致不会 —— 它只是让调试变难，
而"调试变难"是最不容易被归因到某一行代码的那类问题。

**修法**：Vulkan 侧加一个 `ApplyObjectName(type, handle, name)`，
把"函数指针可能是 nullptr"这个判断**收进一处**，然后在六种对象
创建成功的那一刻各调一次（buffer / image / shader module /
pipeline layout / pipeline / sampler / descriptor set）。
D3D12 侧本来就对，只是把四处重复的转换写法收进 `WidenDebugName`。

### 缺陷 30 附带发现：那四处的 UTF-8 → UTF-16 转换是错的

原写法在四个地方各出现一次：

```cpp
entry.resource->SetName(std::wstring(entry.name.begin(), entry.name.end()).c_str());
```

`std::wstring(it, it)` 是**逐字节**把每个 `char` 提升成一个 `wchar_t`。
对纯 ASCII 它碰巧正确 —— 所以它一直没被发现、也永远不会被测试发现，
因为项目里所有对象名都是英文的。

**这是一个"所有测试都通过但它就是错的"的典型。** 要让它现形，
必须有一个**非 ASCII**的输入，外加一处**把名字读回来比一比**的地方。

### 缺陷 31（中等）：能力说明第三次与代码不符，而它自己写着"要小心这个"

`vulkan_device.cpp` 打印一行手写的能力清单，结尾是
`NOT implemented = ...`。它这次写着三项：

```
user-level fences, standalone clear outside a pass, debug markers
```

按它自己上一轮定下的纪律去查（`grep NotImplemented vulkan/*.cpp`），
真实剩下的只有**一项**：`CreateFence`。

也就是说 `standalone clear outside a pass`（`ClearRenderTarget` /
`ClearDepth`，早已实现）和 `debug markers`（本批刚实现）**都是假的未实现项**。
一条把"能用"说成"不能用的"说明，与把"不能用"说成"能用"一样有害 ——
两者都让读的人做出错误决定。

**并且这已经是第三次。** 上一轮它把 `CopyTextureToBuffer` 列在未实现里，
而那个功能当时已经被 triangle 探针用了很久。而它上面那段注释里
**已经写着**"唯一的事实来源是 grep 的结果，不是这段文字"。

> **教训不是"下次记得改"，而是：一个必须靠人记住的规矩，等于没有规矩。**
> 那句话写在那里，前两次也没能阻止它出错。

**修法**：把规矩做成机械检查。这一行的格式固定为
`NOT implemented = <N> item(s): ...`，验收脚本数这个 `N`，
再数 `rhi/vulkan/*.cpp` 里 `NotImplemented("<字母>` 的真实出现次数，
不等就报错。（模式带上字符串字面量的开头，才能把声明、定义、
和所有"提到它"的注释排除掉。）

### 可证伪性：三次注入，三处报错

新加的检查全部按"先破坏、确认它报错"的顺序验过：

| 注入 | 期望 | 实测 |
|---|---|---|
| `WidenDebugName` 换回逐字节提升 | 名字往返失败 | **2 处** `NAME_ROUNDTRIP_FAILED`，报出 `"回读缓冲"` → `"￥ﾛﾞ￨ﾯﾻ…"` |
| Vulkan `BeginEvent` 去掉 `++m_debug_label_depth` | 记账差一 | `saw 3`（配对的也被算进误用）、`saw 0`（未关闭的反而没人报） |
| 能力清单 `1 item` 改成 `3 items` | 清单与代码不符 | `claims 3 ... the code has 1` |

第二行那对数字值得多看一眼：**同一个注入同时让两个方向都错**，
一个变成 3、一个变成 0。这正是"记账差一"的指纹，
而只看"有没有报错"的检查是看不出这个的。

### 三个新教训

**① 自洽的往返不是验证。**

第一版的核对写的是 `if (read_back != wide)`，而 `wide` 由
`WidenDebugName` 算出。看起来是往返校验，实际上**它在拿一个值和自己比**：
`WidenDebugName` 若是错的，`SetName` 存的就是那个错的值，
`GetPrivateData` 读回来自然还是它 —— 两边相等，校验通过。

实测：把 `WidenDebugName` 换回逐字节提升，第一版检查的失败数是 **0**。
一句永远不会失败的断言。

修法是让比较的一端**走一条独立的转换路径**：读回来的宽字符经系统的
`WideCharToMultiByte` 转回 UTF-8，再与原始字节比。同一个注入实验的
失败数从 0 变成 2。

> **只有往返回到了一个不由被测函数产生的值时，它才携带信息。**

**② 按自然语言匹配的检查，迟早会匹配到"关于这句话的说明"。**

验收脚本第一版匹配 `read-back mismatch` —— 而探针里那句说明写的是
"后端会在转换出错时打印 read-back mismatch"。于是**脚本匹配到了
这段说明本身**，在转换完全正确的情况下报了一次失败。

这与第八批那条（按断言原文匹配，改写措辞就误报）同族，但方向相反：
那次是"改了措辞导致检查失效"，这次是"检查吃到自己的影子"。
共同点是**两者都在匹配自然语言**。

修法：失败路径给一个 token（`NAME_ROUNDTRIP_FAILED`），
并且**任何描述它的地方都不写这个 token 本身**。

**③ `Copy-Item` 会保留时间戳，于是"还原源码"可以不生效。**

做注入实验时用 `Copy-Item` 备份和还原，源码看起来完全正确
（`grep INJECTED` 什么都没有），但 **MSBuild 认为文件比它的 `.obj` 旧，
于是不重新编译** —— 链接进去的还是注入版本的目标文件。

症状极具欺骗性：**源码是干净的，二进制是脏的**，而跑出来的失败
看起来像是"新代码有 bug"。本轮为此白查了一轮。

修法：还原之后必须显式更新时间戳（或 `touch`）再构建。

> 一般化：**一次实验的可信度取决于"跑的是不是我以为的那份代码"。**
> 这一点在注入实验里尤其要紧，因为注入实验的全部价值就在于
> "改动确实生效了"。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| Vulkan 对象名到达调试工具 | **从不** | 六种对象在创建时命名 |
| `SetObjectName` 三个重载 | 两个后端都是桩，零调用点 | 两后端实现 + 探针真的调 |
| 名字的读回验证 | 没有 | 只有 D3D12 能（Vulkan 无读回路径，已在注释里说明） |
| 调试标记 | 两后端 `NotImplemented` | Vulkan 真发标记；D3D12 记账 + 报误用 |
| 标记配对纪律 | 没有 | 两后端同措辞、同行为，验收脚本查**条数** |
| UTF-8 → UTF-16 | 四处逐字节提升 | 一处 `WidenDebugName` + 往返核对 |
| 能力说明 | 手写，已错三次 | 手写 + **机械核对** |
| 验收脚本覆盖 Vulkan 的 render-pass 探针 | 没有 | 有（含验证层零错误） |

【一处真实的不对称，必须留在明面上】
D3D12 的 `BeginEvent` **不发标记**。原因是查证过的，不是偷懒：
官方文档写明它 "Not intended to be called directly… support method used
internally by the PIX event runtime"，三个参数全标 "Internal"。
绕过它要么依赖 WinPIXEventRuntime（本项目没有这个依赖），
要么自己构造那段 blob —— 那是在猜一个文档称为 Internal 的 ABI，
猜错的后果是抓帧里显示乱码或什么都不显示，**而我们没有任何自动手段
能发现**。

所以选了"不发，但明确说一次"，并保留那一半真的能验证的东西
（配对记账 + 误用报错）。**这是唯一一个不会让代码看起来比实际更能干的选项。**

---

## 第十一批：录制状态守卫，与五张会漂移的表（缺陷 32–36）

这一批不是从一个缺陷开始的，而是从**审计一类从没被审计过的行为**开始的：
每个入口点在**收到无效输入 / 在错误状态被调用**时，两个后端是不是反应一致。

四十多个虚函数两两对照太多，所以先用最省的判据定位：
`grep` 两边的守卫条件。第一次对照就出来了。

### 缺陷 32（严重）：录制状态守卫的覆盖度是 16 vs 2

| | 检查了"必须在录制中"的操作数 |
|---|---|
| Vulkan | 14（外加 `End()` 自己的状态机 = 15 处 `m_recording`） |
| D3D12 | **2**（`SetRenderTargets`、`BeginEvent`） |

也就是说同一段忘了 `Begin()` 的上层代码：

* 在 Vulkan 上得到 **14 条指名道姓的报错**
* 在 D3D12 上最多得到一条调试层的泛泛提示 —— **而关掉调试层之后一条都没有**

**方向不是二选一。** Vulkan 不可能在没开始录制的命令缓冲上发命令
（`vkCmd*` 全都要求 recording 状态），所以抽象层只能取严的那一边。
这与项目里其他几处"抽象层比 D3D12 更严"同源。

**修法：两个后端各收出一个 `RequireRecording(what)`。**

收成一个函数的收益不只是少写几行 —— 它让**覆盖度变成可以被机器数出来的东西**：
两边各 16 个调用点，`grep` 出来的操作名集合必须完全相同。
16 处各写一遍的写法下，"第 17 个操作会不会被漏掉"只能靠人记住；
而现在漏掉一个，两个后端的集合就对不上。

顺带统一了措辞：**`<操作名> outside Begin/End`**，两个后端逐字相同。
（改之前 Vulkan 的 `Transition` 纹理重载说的是 `Transition outside Begin/End`、
缓冲重载说的是 `Transition(buffer) outside Begin/End`，还有 `BeginEvent`
用的是第三种说法。**一条匹配覆盖不了它，这条检查就写不出来。**）

### 缺陷 32b（严重）：Vulkan 的独立清屏根本没有录制守卫

`ClearRenderTarget` / `ClearDepth` 检查了 `m_in_pass`、句柄、画面布局，
**唯独没检查是否在录制中** —— 而它们下面会发出
`vkCmdBeginRendering` / `vkCmdEndRendering`。在没开始录制的命令缓冲上
发这两条命令本身就是校验错误。

以前没暴露，是因为所有探针的独立清屏都发生在 `Begin()` 之后。
**这个洞只在你忘了 `Begin` 的时候才走到，而那时校验层报的错跟调用点对不上。**

### 缺陷 33（严重）：D3D12 的顶点/索引缓冲偏移没有下界检查

```cpp
view.SizeInBytes = static_cast<UINT>(entry->size - offset);   // offset > size 时下溢
```

一个无符号下溢，`SizeInBytes` 变成一个接近 4GB 的数。Vulkan 侧**本来就有**
这个检查，所以**同一段越界代码只在 D3D12 上静默** ——
这一类"出问题的那一边是安静的那一边"是最难发现的。

### 缺陷 34（中等）：`usage` 不匹配在两个后端上是两种行为

绑定一个没有 `BufferUsage::Vertex` 的缓冲：

* D3D12：**只提示一句，照样绑上去**（然后画出乱七八糟的形状）
* Vulkan：**硬错误，拒绝绑定**

两个后端给出**两张不同的图**。方向同样不是二选一：Vulkan 侧的 `VkBuffer`
缺 `VK_BUFFER_USAGE_VERTEX_BUFFER_BIT` 时 `vkCmdBindVertexBuffers`
本身就是校验错误，它**做不到**宽松。所以 D3D12 改成一致地拒绝。

### 缺陷 35（严重）：五张会漂移的表，其中一张恒为 4

审计入口点的过程中撞到的，比上面三条都大。

全项目有**五份**独立的"`TextureFormat` → 每像素字节数"实现，
**每一份都在不同的格式上算错**：

| `TextureFormat` | d3d12_device | d3d12_cmd | vk_buffer | vk_upload | vk_cmd |
|---|---|---|---|---|---|
| R16_FLOAT (2) | 2 | 2 | 2 | 2 | **4** |
| R16G16_FLOAT (4) | 4 | **报错** | 4 | **0 → 拒绝上传** | **4** |
| R16G16B16A16_FLOAT (8) | **4** | 8 | 8 | 8 | **4** |
| R32G32_FLOAT (8) | **4** | 8 | 8 | 8 | **4** |
| R32G32B32_FLOAT (12) | **4** | **报错** | **4** | 12 | **4** |
| R32G32B32A32_FLOAT (16) | **4** | 16 | 16 | 16 | **4** |

而公共层**早就有** `GetFormatByteSize(TextureFormat)`，覆盖每一个枚举值，
**零调用点**。

后果按严重程度排：

1. `d3d12_device.cpp`（纹理上传的行距）：四种格式全按 4 字节算 →
   逐行拷贝按错的行距写进 staging → **纹理创建成功、能采样、内容错位**。
   不报错。
2. `vulkan_command_list.cpp`（回读行距）：**恒为 4** →
   读回任何非 4 字节纹理，像素整体错位。
3. `vulkan_upload.cpp`：`R16G16_FLOAT` 落到 `default: return 0u` →
   一张**能创建、能画**的纹理被判成"不支持的格式"，拒绝上传。
4. `d3d12_command_list.cpp`：`R16G16_FLOAT` 与 `R32G32B32_FLOAT`
   没有 case → 直接报错返回。格式是 D3D12 支持的，只是我们算不出来。

**修法**：五处全部改调 `GetFormatByteSize`。三个 D3D12/Vulkan 站点原本
工作在 `DXGI_FORMAT` 空间，改为把 RHI 的 `TextureFormat` 传下去 ——
用 DXGI 反查回 RHI 只会再引入一张反向表，那是同一个缺陷的第二次机会。

### 缺陷 36（中等）：编译器为缺陷 35 报了 **C4065**，而它被当成背景噪音

`vulkan_command_list.cpp` 里那张表长这样：

```cpp
const uint32_t bytes_per_pixel = [&]
{
    switch (resolved.is_back_buffer ? TextureFormat::B8G8R8A8_UNORM : TextureFormat::Unknown)
    {
        default: return 4u;
    }
}();
```

那个 `switch` **只有 `default`**，所以恒等于 4 —— 它长得像"按格式分派"，
实际什么都没分派。编译器每一轮都在报：

```
warning C4065: switch statement contains 'default' but no 'case' labels
```

被过滤掉了，报了至少十几轮。

> 这正是项目里第 10 条教训的**复发**：
> **一条被过滤掉的警告，与一条不存在的警告，后果完全一样。**
> 而这次它不是"少看了一眼"，是"看习惯了" —— 一条每轮都出现的警告
> 会自动变成背景。

### 可证伪性：五处注入，五处报错

新增的 `--format-probe` 用 **R8_UNORM(1) / R16_FLOAT(2) /
R32G32B32A32_FLOAT(16)** 三个非 4 字节格式做上传 + 回读的逐字节往返。

| 注入 | 实测 |
|---|---|
| `vulkan_command_list` 的 bpp 改回 4 | Vulkan 三个格式全错位（R8 224/256、R16 447/512、RGBA32F 3584/4096），exit 1 |
| `d3d12_device` 的 bpp 改回 4 | D3D12 R8 222/256、R16 448/512 错位，exit 1 |
| `vulkan_upload` 的 bpp 改成 4 | RGBA32F 3060/4096 错位，`row 2 byte 0: got 0 want 77`（第 2 行起根本没写进去） |
| `d3d12_command_list` 的 bpp 改成 4 | `row_pitch` 512 而要求 256 —— **逐字节比较却是通过的** |
| `vulkan_buffer` 的 bpp 改成 4 | `row_pitch` 越界 **且** RGBA32F 12240/16384 错位 |

诊断信息的形状也值得记一笔：`first mismatch at row 1 byte 0` ——
**第 0 行是对的、从第 1 行起整体错位**，这正是"行距算错"的指纹。

### 两个新教训

**① 判据写对了还不够，喂给它的数据也得有鉴别力。**

第一版的判据是 `req.row_pitch >= width * bpp`。它对**所有**注入都通过 ——
因为 D3D12 的行距要向上对齐到 256，宽度取 32 时：

```
R16_FLOAT 正确 32*2 =  64 -> 对齐 256
R16_FLOAT 错误 32*4 = 128 -> 对齐 256     <-- 一模一样
```

改成宽度 128、并把上界卡成 `row_pitch < tight_pitch + 256` 之后，
错的才掉到区间外面。

上面第 4 行注入就是这条的证据：**逐字节比较完全通过**，
只有卡紧的行距判据抓到了它。如果当时只写了下界，
那次注入会静默通过 —— 而我会以为它被覆盖了。

> **同一个判据，输入选得不够狠，就等于没有判据。**

**② 两个后端"都能跑"不等于"都一致"，要专门去找不一致。**

缺陷 32 不是任何一次功能开发撞出来的。它是**把两边的守卫条件放在一起数**
数出来的：16 vs 2。这类缺陷不会让任何测试变红 ——
它只让其中一个后端的报错更难用。所以它需要一种专门的审计动作：
**拿同一份清单，在两个后端上逐项对照。**

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 录制状态守卫覆盖度 | Vulkan 16 / D3D12 2 | **两边各 16，操作名集合完全相同** |
| 守卫措辞 | Vulkan 三种说法 | 两边统一为 `<操作名> outside Begin/End` |
| 独立清屏的录制守卫 | 两个后端都没有（Vulkan 会发非法命令） | 都有 |
| 顶点/索引偏移越界 | D3D12 无符号下溢 | 两边一致拒绝 |
| `BufferUsage` 不匹配 | D3D12 提示后照绑 / Vulkan 硬拒绝 | 两边一致拒绝 |
| 每像素字节数 | **五份会漂移的表**，每份都有错 | 一处 `GetFormatByteSize` |
| C4065 警告 | 每轮出现、被当噪音 | **消失**（假 switch 没了） |
| 新增探针 | —— | `--format-probe`（三个非 4 字节格式的往返） |

---

## 第十二批：交换链 resize —— 一句永远为真的断言，与一次二分实验（缺陷 37–39）

这一批的起点是一行读起来很正常的代码：

```cpp
if (!Step(true, "ResizeSwapChain returned without crashing"))
```

**`Step` 的第一个参数恒为 `true`。** 所以这不是断言 —— 即使
`ResizeSwapChain` 的函数体是空的，这一行也照样报 `ok`。
而它守着的，是整个项目里**测试覆盖为零**的一个操作：交换链 resize。

（同一段里还有第二处：`Step(true, "rendered a frame after resize")`。）

### 缺陷 37（严重）：resize 从来没有被测过

三重失效叠在一起：

1. 唯一的"断言"恒为真（上面那行）
2. 整段被 `Daedalus_RESIZE` 环境变量挡着，**默认不跑**
3. 于是"resize 之后交换链还能不能用"、"旧的后备缓冲有没有释放"
   这两件最该问的事，从来没有任何东西检验过

### 缺陷 38（严重）：已知崩溃的调查方向是错的，而且猜了五次

文件里有一段很长的注释记录着"D3D12 渲染后 resize 会崩"：
`ResizeBuffers` 内部 `TerminateProcess`，退出码 `0x0000087D`，
没有任何可读信息。注释列了**五种已排除的尝试**，结论是
"**大概率出在我们自己的对象持有后备缓冲引用这一侧**"。

本轮没有再猜第六次，而是换了手段：**把引用数直接量出来**。

```cpp
ComPtr<ID3D12Resource> probe;
chain.swap_chain->GetBuffer(i, IID_PPV_ARGS(&probe));
const ULONG refs = probe->AddRef();   // 量
probe->Release();
```

同时做了一次**二分实验**：

| 时机 | D3D12 | Vulkan |
|---|---|---|
| 渲染**之前** resize | **成功** | **成功** |
| 渲染**之后** resize | 崩在 `ResizeBuffers` 内部 | （未测到崩溃） |

把两件事合起来看：

* 渲染**之前** resize 时 refcount = **2**，而且**它不崩**
  → 2 就是干净基线
* 渲染**之后** resize 时 refcount 也是 **2**，一样不干净不了
  → **渲染前后引用计数没有任何差别**

**"引用没释放"这个方向是错的。** 关掉调试层一样崩，
换可见窗口一样崩，都是 2173。

> 这一段的价值不在于"修好了"，而在于**把一个追了五轮的方向证伪了**：
> 猜错五次之后该换手段，而不是猜第六次。

### 缺陷 39（中等）：`0x87D` 不是"拆卸崩溃"专属的

`0x87D`（2173）是 **DXGI 调用 `TerminateProcess` 时的退出码**，
它对**任何** corruption 都会出现，不只有那个已知的拆卸崩溃。

本轮就撞到了：渲染后 resize 崩出来的**也是 2173**。
也就是说验收脚本里那张 `$knownCrashes = @(2173, ...)` 的白名单，
原则上可以把一个真实的崩溃当成"已知问题"放过去。

【为什么它现在还不是漏洞】验收脚本在放行 2173 之前，
要求已经看到 `rendered all frames without a hard failure  ok`
以及本轮新加的两条 resize 断言。**判据不是"退出码是多少"，
而是"崩溃之前该发生的都发生了没有"。**
本轮把 resize 断言补进去，正是为了堵住"渲染之后、断言之前"那个窗口。

### 顺带发现：`ResizeSwapChain(w,h)` 的契约在两个后端上不一样

把 resize 纳入默认路径之后，同一行输出在两个后端上不同：

```
D3D12 : after resize: back buffer 800x450, live_textures=3
Vulkan: after resize: back buffer 640x360, live_textures=3
```

原因是 API 决定的，而且 Vulkan 侧**自己报了**：

```
[RHI][Vulkan] ResizeSwapChain: requested 800x450 but the surface's currentExtent
is 640x360 -- using the surface's value. On Vulkan the window system owns the
swap chain size (D3D12 does not work this way).
```

* **Vulkan**：交换链尺寸归窗口系统所有，请求的 `w/h` 只是建议
* **D3D12**：`ResizeBuffers(800,450)` 真的把后备缓冲改成 800x450，
  哪怕窗口还是 640x360

**同一次抽象调用，两个后端的结果不同。** 这是一个**契约问题**，
不是一个可以顺手改掉的 bug：要两个后端一致，就得先有一个"改窗口尺寸"
的接口（本项目的 `GlfwWindow` 目前**没有** `SetWindowSize`），
然后用窗口尺寸驱动两边。

【本轮的处置】把它**量出来并打印**（每次运行都看得到），
验收脚本只断言两个后端**都必须成立**的那两条（还能用、不泄漏），
**不**去钉死那个尺寸 —— 钉死它等于把"未解决的契约问题"当成正确答案。
要修的话是新增窗口接口的事，那是接口决策，记在这里等定。

### 可证伪性

| 注入 | 实测 |
|---|---|
| resize 时不释放旧的后备缓冲 | refcount 2→**5**；`live_textures` 泄漏；探针 exit 1，3 条 FAILED |

而且这次注入意外地多给了一个数据点：
**refcount=5 时 DXGI 返回 `0x887A0001`（INVALID_CALL）而不是崩溃**；
refcount=2 时成功；渲染之后则直接杀进程。
同一个 API 在三种状态下给出三种反应 —— 也正因为这样，
"引用计数"这个量是值得留在代码里的。

### 一个我自己又踩了一次的坑

注入实验之后，我 `Copy-Item` 还原了源码**但没有重新构建**，
于是接下来几轮跑的都是**注入版本**的二进制。
症状是 `ResizeBuffers failed (hr=0x887A0001)` —— 看起来像新代码有 bug。

上一轮刚记过第 13 条（`Copy-Item` 保留时间戳导致还原不生效），
这一轮换了个形式又中了一次：**上次是时间戳，这次是根本没构建。**

> **注入实验有三个必做步骤，缺一不可：注入 → 构建 → 跑；
> 还原 → 构建 → 再跑一遍确认它变绿。**
> 少了"还原后重新构建"这一步，你会拿注入版本的失败去怀疑刚写的代码。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| resize 测试覆盖 | **零**（`Step(true, ...)`，且默认不跑） | 两个后端默认跑，两条真断言 |
| `Step(true, ...)` | 2 处 | 0 处 |
| 泄漏判据 | 没有 | `live_textures` 必须留 3（不是 6） |
| 渲染后 resize 崩溃 | 靠猜，五个方向已排除 | **量出引用数，证伪"引用未释放"** |
| resize 尺寸契约差异 | 无人知道 | **每次运行都打印**，验收脚本明确不钉死 |
| 验收脚本的 2173 放行 | 只要求"渲染完了" | 还要求 resize 两条断言已通过 |

---

## 第十三批：把"跨后端一致"从口头变成数字（缺陷 40–41）

这一批换了个方向：不再找缺陷，而是去补**验收脚本覆盖不到的探针**。

事实是：cube / texture / scene 三个探针早就是双后端可跑的，
手工跑也都通过 —— 但**验收脚本只在 D3D12 上跑它们**。
而"手工跑过一次"不是检查，是轶事。

四类探针里只有 triangle 做了跨后端数字比较。补上之后，
`--cube-probe` / `--texture-probe` / `--scene` / `--triangle-probe`
四个探针的**回读数字必须完全相等** —— 这是本项能拿到的最强判据：
回读就是渲染出来的图像，数字相等即图像相同。

补完立刻撞到两个问题，而且**两个都不是后端的错**。

### 缺陷 40（严重）：scene 探针每次运行的图像都不一样

补完比较，第一次跑就报：

```
[FAIL] scene differs across backends: D3D12 28450,893150,0,6
                                     Vulkan 28503,893097,0,6
```

差 53 个像素。看起来像一个真实的跨后端光栅化差异。

**但先做对照实验**（同一个后端连跑三次）：

```
d3d12 run1: 28337    run2: 28414    run3: 28394
```

**同一个后端三次都不一样。** 于是那个"53 像素的跨后端差异"
根本不是在比两个后端，而是在比**两张不同角度的图**。

根因在 `scene.cpp`：动画的时间取的是墙上时钟

```cpp
const double elapsed = duration(now - start_time).count();
update_object(object, frame_slot, elapsed);
```

600 帧跑多久取决于机器负载，所以每次回读到的是动画的不同时刻。

**后果不是"画面有点抖"，而是这个探针的图像不可复现：**

* 两个后端没法逐像素比较
* 出现回归也测不出来 —— **每次的基线都不一样**

> 一个每次输出都不同的探针，等于没有基线。

**修法**：动画改由帧号驱动（`frame_index * kSimulatedFrameSeconds`），
墙上时钟只留做 FPS 报告。修完六次运行（两后端 × 三次）全部是
`43699,877901,0,7`。

### 缺陷 41（中等）：阈值恰好等于实际值，等于零余量

改完之后回读时刻变成了固定的 t = 10.0 s，而那一刻只有 4 种颜色可见 ——
断言的阈值恰好也是 `distinct_hues >= 4`。

**实际值等于阈值意味着零余量**：动画稍微一改就翻红，
而那种翻红指向的是阈值，不是被测的东西。

把步长改成 1/200（t = 3.0 s）之后是 **7 种颜色**，阈值 4，留有余量。

这一条是**量出来的，不是调的**：先量出 4，才发现它压在线上。

### 这一批的方法论收获：先做对照，再下结论

缺陷 40 是这一轮最有价值的一条，而它的价值**恰恰在于它差点被当成后端的 bug**。
"两个后端数字不同"这个观察是**真的**，从它推出的结论却是**错的** ——
中间只差一次对照实验。

> **"两个东西输出不同"还不是结论，"同一个东西两次输出不同"才是分界线。**
> 没有这条对照，你会去查后端；有了它，你查的是探针。

这与项目里已有的那条"判据必须携带被检验性质的信息"是同一族的：
跨后端比较的**前提**是被比较的两边都必须是确定的。

### 可证伪性

| 探针 | 三次运行是否一致 | 跨后端是否相等 |
|---|---|---|
| triangle | 是 | 是（clear=173952, triangle=52004） |
| cube | 是（测了 3+3 次） | **是**（clear=173756, cube=56644） |
| texture | 是（测了 2+2 次） | **是**（b,g,r,a = 240,30,90,255） |
| scene | 是（修完 3+3 次） | **是**（43699,877901,0,7） |

【先验证再断言】cube 与 texture 是在**确认过它们运行间稳定**之后
才敢用"完全相等"做判据的 —— 否则那两条会是间歇性误报的检查。
这一步不能省：scene 就是反例，它看起来同样稳定，其实并不。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 验收脚本跑 Vulkan 的探针数 | 2（swapchain、triangle） | **5**（+ cube、texture、scene） |
| 跨后端数字比较 | 只有 triangle | **四个探针全部比较** |
| scene 的复现性 | **每次运行都不同** | 逐次完全一致 |
| `distinct_hues` 断言余量 | 实际 4 / 阈值 4（零余量） | 实际 7 / 阈值 4 |
| 渲染后 resize 的"Present 时序"假设 | 未验证 | **已证伪**（1 秒等待无效） |

---

## 第十四批：回读路径上两条只写了一遍的检查（缺陷 42–44）

起点是一次 grep：**全项目的拷贝区域，`x`/`y`/`z` 全是 0，
`width`/`height` 全是整张图的尺寸。**

也就是说"盒子的原点 + 部分宽度"这条路径**一次都没被执行过** ——
而它恰好是两个 API 形状差别最大的地方：

| | D3D12 | Vulkan |
|---|---|---|
| 区域表达 | `D3D12_BOX{left,top,front,right,bottom,back}`，右/下/后**开区间** | `VkBufferImageCopy{imageOffset, imageExtent}`，偏移 + 尺寸 |

顺着这条线读两个后端的 `CopyTextureToBuffer`，发现了三处问题。

### 缺陷 42（严重）：Vulkan 侧没有"目标缓冲够不够大"这条检查

D3D12 侧一直有：

```cpp
const uint64_t needed = row_pitch * region.height * region.depth;
if (region.dst_offset + needed > dst_entry->size) { 报错并拒绝 }
```

Vulkan 侧**没有**。后果是同一段"缓冲开小了"的调用代码：

* D3D12：拒绝执行，并报出需要多少字节
* Vulkan：**照发拷贝命令** —— GPU 往缓冲末尾之外写

装校验层会得到一句与调用点对不上的 VUID，没装校验层就是静默的内存破坏。

> **这一条的形态值得单独记：同一个检查在两个后端上只写了一遍。**
> 写第二个后端时，脑子里想的是"这个 API 的拷贝怎么写"，
> 而不是"上一个后端还检查了什么"。

### 缺陷 43（中等）：`dst_offset` 的对齐要求差了 128 倍，两边都不检查

| | 要求 | 出处 |
|---|---|---|
| D3D12 | **512** 的倍数 | `D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT` |
| Vulkan | **4** 的倍数 | `VkBufferImageCopy::bufferOffset` |

也就是说 `dst_offset = 256` 在 Vulkan 上完全合法、在 D3D12 上非法 ——
而**两个后端都没有检查**。不检查的后果是同一段调用代码
"在一个后端上能跑"，而报错来自调试层（release 下连那句都没有）。

**修法是两侧各自按自己的规则拒绝，并把数字写进报错。**
没做成公共层常量，因为那要给 `TextureCopyRequirements` 加字段 ——
那是接口改动，记在未决项里。

### 缺陷 44（中等）：一条检查掩盖了另一条，而测试标记指向了错的那条

给两个后端各加了对齐检查之后，我在探针里主动传 `dst_offset = 2`
想让它被拒绝。结果：

```
d3d12 : alignment-refusals=0
vulkan : alignment-refusals=0
```

**一条都没有。** 原因是缓冲正好按 `total_bytes` 分配，
于是 `dst_offset=2` 先被**"缓冲太小"**那条拦下了 ——
对齐检查根本走不到。而日志里**确实有一条拒绝**，
看起来像"对齐检查生效了"。

把缓冲多给 512 字节之后，才真正走到对齐检查，两个后端各拒绝一次。

> **两条检查的顺序会让前一条掩盖后一条。**
> 判断"我的检查真的被走过了吗"，不能看"有没有报错"，
> 要看**报的是不是那一条**。

这与项目里第 9 条（必然触发的检查）是镜像：
那条是"不该触发时触发了"，这条是"该触发时被另一条抢先了"。

### 新覆盖：子区域拷贝

三个格式的往返 + 子区域，现在都在 `--format-probe` 里。

子区域用例：只拷 `x=16, y=3` 处 `32x4` 的一块，逐字节比对它是否等于
源数据的**同一块**。它同时断言行距来自**区域宽度**而不是**整张图宽度**
（`row_pitch >= 32` 且 `< 32 + 256`）。

实测（两个后端都通过）：

```
D3D12  sub-region x=16 y=3 32x4: row_pitch=256 compared=128 mismatched=0
Vulkan sub-region x=16 y=3 32x4: row_pitch=32  compared=128 mismatched=0
```

**盒子数学本来就是对的** —— 这条的价值不是"修好了什么"，
而是把一个从来没跑过的路径变成**被检验过**的。

### 可证伪性

| 注入 | 实测 |
|---|---|
| Vulkan 的 `imageOffset` 改成 `{0,0,0}`（忽略盒子原点） | `mismatched=128`（128 字节全错）、断言 FAILED、exit 1；还原并**重新构建**后回到 0 |
| 对齐检查去掉"缓冲留余地"（即回到被掩盖的状态） | 对齐拒绝数从 1 变 **0** —— 这正是缺陷 44 被发现的方式 |

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| Vulkan 的"缓冲太小"检查 | **没有** | 有，与 D3D12 同措辞 |
| `dst_offset` 对齐 | 两边都不检查 | 两边各自检查并报出数字 |
| 子区域拷贝 | **零覆盖** | 两个后端逐字节验证 |
| 对齐检查的调用点 | —— | 探针每个后端主动触发一次（否则是零调用点） |
| 探测到"检查被掩盖" | —— | 记录为缺陷 44 |

---

## 第十五批：把"逐个检查对一遍"做成一次扫描（缺陷 45–47）

上一批在 `CopyTextureToBuffer` 上撞到一个缺陷类：
**同一个检查只在两个后端中的一个上写了。**
既然如此，就不该等下一次撞上 —— 这一批把它做成一次**系统性扫描**。

### 做法：数每个同名函数里的"提前返回条件"

对两个后端的每一个同名 `CommandList` 方法，提取函数体内所有
`if (...)` / `||` / `&&` 条件行，按函数逐对比较条数：

```
CopyBuffer             D3D12=6   Vulkan=5
CopyTextureToBuffer    D3D12=8   Vulkan=11
SetPushConstants       D3D12=3   Vulkan=7      <== 本次最大的一个
SetBindGroup           D3D12=8   Vulkan=4      <== 反向的一个
```

【这个扫描本身有一个重要的局限，必须写下来】
条数相同**不代表**检查相同，条数不同**也不都**是缺陷 ——
`BindAttachments` / `EndPassInternal` / `ValidateAttachmentStates`
这类**后端私有的分解函数**天然只存在于一边（扫描把它们也标了出来，
是噪音）。所以它的作用是**指出该去看哪一对**，不是给出结论。
真正下结论仍然要逐条读。

### 缺陷 45（严重）：`CopyBuffer` 的范围检查只在 Vulkan 上

D3D12 侧当时的全部检查是：录制中、pass 外、句柄有效 —— 然后就
`CopyBufferRegion` 发出去。而 Vulkan 侧还有两条：

* `region.size == 0` → 拒绝
* `src_offset + size > src_size || dst_offset + size > dst_size` → 拒绝

后果：同一段越界拷贝，Vulkan 拒绝并指出**是哪个缓冲、越界多少**，
D3D12 直接发给驱动（调试层会报，release 下不会）。

两条已补到 D3D12，措辞与 Vulkan 一致。

### 缺陷 46（中等）：注释声称了一条不存在的检查 —— 出现两次

这是本批最值得记的一点，因为它在**两个不同的函数**里各出现一次：

**① `CopyBuffer`**：Vulkan 侧的注释写着
"【与 D3D12 侧同一个判断：零字节拷贝是调用方的错误】"，
而 D3D12 侧**根本没有那个判断**。

**② `SetPushConstants`**：D3D12 侧写着

```cpp
    // root constants 以 32 位为单位。size 必须是 4 的倍数 ——
    // CreatePipelineLayout 已经校验过，这里再兜一次底。
    const uint32_t num32 = size / 4;
```

"**这里再兜一次底**"——而这里没有任何检查，`size / 4` 是整数除法，
**静默截断**。传 6 字节会写进 1 个常量，剩下 2 字节无声无息地消失。

> **一句"这里已经校验过"，比没有注释更坏。**
> 它不产生信息，只**终止怀疑** —— 读的人本来会去看代码，
> 看到这句话就不看了。这与"一条被过滤掉的警告"是同一族：
> 都是让本该发生的检查没有发生，而且都不留痕迹。

判据上的区别是：注释**不会失败**。所以凡是"某处已经检查了"这类断言，
要么给出检查的位置，要么就当它不存在。

### 缺陷 47（中等）：`SetPushConstants` 的超长推送只在 Vulkan 上拦

Vulkan 有 `size > layout->push_constant_size`，D3D12 没有。
往 root parameter 里塞比它声明更多的常量，调试层会报（release 下不会），
Vulkan 是硬错误。已补上，两侧措辞对齐。

### 顺带查到但没有改的

* **`SetBindGroup`：D3D12 侧没有 `entry->set != set`**（Vulkan 有）。
  把它为 set 2 创建的 BindGroup 绑到 set 0，D3D12 会把 set 2 的描述符表
  地址填进 set 0 的 root parameter —— 每一步都合法，所以不报错，
  着色器从错误的表取数据。
  **这个函数结尾的注释自己写着"绑错 set 的表现都是'着色器读到垃圾'"** ——
  也就是说这条失效模式是已知的，只是安全网缺了一格。
  已补上检查（见下）。
* **`EndRenderPass` 调两次**：Vulkan 报 `!m_in_pass`，D3D12 静默
  （它的守卫在 `EndPassInternal` 里，且那一处是有意不报错的）。
  低严重度，**没有改**，因为"忘记 EndRenderPass 只是风格问题"是
  两边都写下的判断。

### 可证伪性

新增的四条 D3D12 检查（size 非 4 的倍数、size 超长、绑错 set）里，
前两条由 `--triangle-probe` 在**两个后端上各主动触发一次**
（传 6 字节和 64 字节），验收脚本数拒绝条数。

| 注入 | 实测 |
|---|---|
| 去掉 D3D12 的 `(size % 4) != 0` | 日志里 `not a multiple of 4` 从 1 条掉到 **0 条**；还原**并重新构建**后回到 1 条 |

【为什么必须主动触发】这四条检查**没有任何调用方会走到** ——
不主动打的话它们就是零调用点的检查，写错了也没有东西能发现。
这与上一批给对齐检查补调用点是同一条纪律。

### 一个我自己刚破的规矩

写验收脚本的注释时，我在里面引了一句中文（"这里再兜一次底"），
于是脚本的非 ASCII 字节从 **12 变成 33**。

而那个文件自己的文件头就写着：**必须保持 ASCII** ——
Windows PowerShell 5.1 会把无 BOM 的文件按 ANSI 读，
非 ASCII 注释可能吞掉下一行。这一批这次侥幸没出事（解析通过、运行通过），
但"这次没炸"不是理由。已改回纯 ASCII 并复核字节数回到 12。

> 记这一条是因为**规矩写在被违反的那个文件的头部**，
> 而违反它的人（我）当时正在改那个文件。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `CopyBuffer` 的范围检查 | 只在 Vulkan | 两个后端都有，措辞一致 |
| `CopyBuffer` 的 `size == 0` | 只在 Vulkan | 两个后端都有 |
| `SetPushConstants` 的 4 字节对齐 | 只在 Vulkan（D3D12 静默截断） | 两个后端都拒绝 |
| `SetPushConstants` 的超长推送 | 只在 Vulkan | 两个后端都拒绝 |
| `SetBindGroup` 的 set 号匹配 | 只在 Vulkan | 两个后端都拒绝 |
| 检查顺序（录制守卫 vs pass 守卫） | 两个后端相反 | 统一为录制在前 |
| 声称存在但不存在的注释 | 2 处 | 0 处（并把历史写在注释里） |
| 新检查的调用点 | —— | 探针每后端主动触发 2 次 + 验收计数 |

---

## 第十六批：把上一次扫描扫到另一半（`Device`），并补上一个已知的覆盖缺口

上一批扫的是 `CommandList` 的同名函数对。这一批把同一个方法用到
**`Device`** 上 —— 那一半有 60 多个方法，同样是"同一个检查
只写在一个后端上"的高风险区。

### 结果：`Device` 层基本是干净的（这是一个有用的否定结果）

分歧列表里绝大多数是**噪音**：`AddBuffer` / `EnsureOneTimeResources` /
`ChooseMemoryType` 这类后端私有的分解函数天然只存在于一边。

把范围收窄到**真正的公共入口点**之后，逐条读下来：

| 方法 | D3D12 | Vulkan | 结论 |
|---|---|---|---|
| `UnmapBuffer` | 1 | 2 | Vulkan 多一条 `!coherent` 检查 —— **合法的后端差异**（非一致内存要显式 flush） |
| `CreateShader` | 2 | 5 | 各自校验**自己的容器格式**：D3D12 查 DXIL/DXBC，Vulkan 查 SPIR-V magic + 4 字节倍数。**对称的** |
| `BeginFrame` / `EndFrame` | 4 / 4 | 3 / 3 | 各自检查自己的设备状态。**对称的** |

> **没有发现新缺陷。** 这一条值得写下来，因为它让"上一批那三个"
> 更可信：如果扫描到处都是问题，那说明方法本身没有分辨力；
> 而它在 `CommandList` 上报了三个、在 `Device` 上报了零个，
> 说明**它区分得开**。

同时它也标出了方法的边界：`Device` 层那些差异里真正需要人读的只有
几对，其余是结构不同的必然结果。**扫描给的是"该看哪里"，不是"有问题"。**

### 顺带补上：一个自己标出来的覆盖缺口

上一批给 D3D12 补的三条检查里，有一条**没有任何调用方**：
`SetBindGroup` 的 `entry->set != set`。我在上一批的文档里把它
标成了"已补上检查"，但没有给它调用点 —— 而"零调用点的检查"
正是前面反复记过的那件事。

这一批补上了：`--texture-probe` 在**第一趟**把为 set 2 创建的
BindGroup 绑到 set 0，两个后端各拒绝一次。

```
D3D12  SetBindGroup: this bind group was created for set 2 but is being
       bound as set 0. Its descriptor tables would land in the wrong root
       parameter, which D3D12 accepts without complaint.
Vulkan SetBindGroup: binding group 'BindGroupA' was created for set 2 but
       is being bound at set 0.
```

【为什么这一条值得专门补】它守的失效模式**按设计就是无声的**：
描述符表落进错误的 root parameter，每一步都合法，着色器从错误的表读数据。
`SetBindGroup` 结尾的注释自己就写着"绑错 set 的表现都是'着色器读到垃圾'，
而不是报错" —— 一条已知的无声失效模式，它的安全网不该再有洞。

### 可证伪性

| 注入 | 实测 |
|---|---|
| 去掉 D3D12 的 `entry->set != set` | 探针日志里 `was created for set` 从 1 条掉到 **0 条**；还原**并重新构建**后回到 1 条，且 `FAILED=0` |

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `Device` 层同名函数检查对照 | 没做过 | 做过，**零新缺陷**（并把噪音与真差异分开写清） |
| `SetBindGroup` 的 set 匹配检查 | 有检查、**零调用点** | 探针两个后端各触发一次 + 验收计数 |
| 扫描方法的可信度 | 只在 `CommandList` 上验证过 | 在 `Device` 上给出**否定结果**，说明它有分辨力 |

---

## 第十七批：三类"不可失败的断言"扫描，与 renderer 层唯一组件的另一半

上一批的 `Device` 扫描是干净的。这一批换一个面，去扫**同一类失效**
在别处的形态：断言本身是不是可能失败。

### 扫描一：条件是字面量的断言

全项目七个探针里 `Step(true, ...)` / `Step(false, ...)` / `Step(0, ...)`：

**零处。**（命中的四行全是注释 —— 那正是第 34 轮修掉的两处留下的说明。）

### 扫描二：累加型变量是否真的被赋值过

`Step(a_ok, ...)` 这种写法里，如果 `a_ok` 声明成 `true` 之后再没被写过，
它和字面量 `true` 等价。逐个查 13 个这样的变量：

**全部都有真实赋值。** 唯一一个报"零次赋值"的 `b_matches`
是**扫描脚本自己的 bug**（它的赋值跨了两行，正则没跨行匹配）——
`texture_probe.cpp:604` 写得好好的。

> 两次扫描都是干净的，这是**有用的否定结果**：
> 它说明"不可失败的断言"这一类在当前代码里已经被清掉了，
> 而不是"我这次没找到"。

### 扫描三：renderer 层唯一一个组件，只走了一半

`MeshPool` 在 `--cube-probe` 里只被**顺路**用到：

| 成员 | 改前 | 改后 |
|---|---|---|
| `Create` | 断言过 | 不变 |
| `Get` | 返回值**从未断言**（三元表达式拿不到就悄悄换成无效句柄） | 断言非空 |
| `live_count` | **零调用** | 断言 1 → 0 |
| `Destroy` | **零调用** | 断言"句柄立刻失效" |
| `DestroyAll` | **零调用** | 断言在空池上安全 |

**销毁路径零覆盖的后果不是崩溃**，而是"Destroy 忘了调 RHI 的 Destroy"，
表现为每创建一个网格漏两个缓冲 —— 不会报错，只在长跑里慢慢涨。

四条断言已加（放在渲染全部结束之后，因为上面所有渲染都依赖这个网格）。

### 可证伪性

| 注入 | 实测 |
|---|---|
| `MeshPool::Destroy` 改成 `return;`（不释放池条目） | **恰好两条**断言失败：`a destroyed MeshHandle stops resolving IMMEDIATELY`、`MeshPool::live_count() drops back to zero`；还原**并重新构建**后回到 0 |

顺带撞到一件值得记的事：**注入状态下 `exit=2173`，与通过时一模一样。**
因为进程死在拆卸阶段，根本没走到 `return (ok && ...) ? 0 : 1`。

> **退出码在 D3D12 上不能用来判成败。**
> 验收脚本查的是日志里的 `FAILED` 行 —— 这一点它一直是对的，
> 但"为什么必须这样"到这里才有了一次干净的实测证据。

### 顺带：把 resize 崩溃的调查整理成一份文档

那个问题攒了三轮（第十二、十四批 + 本轮的时序实验），散在注释和审计里。
现在收成 `docs/known-issue-d3d12-resize.md`：症状、崩溃栈、二分结果、
引用计数的实测数字、**五条已证伪的假设（含各自的实验）**、
以及还没试过的三个方向。`swapchain_probe.cpp` 的注释里加了指向它的链接。

它的价值主要在"**不要再试这些**"那一节 —— 那五条里
每一条都有人会自然地想去试一遍。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 字面量断言 | 0 处（第 34 轮已清） | 0 处，且**已扫描确认** |
| 累加变量的真实性 | 未核对 | 13 个全部核对 |
| `MeshPool` 覆盖 | 只走 Create + Get | += Get 断言、live_count、Destroy、DestroyAll |
| resize 崩溃的调查 | 散在注释与三批审计里 | 一份已知问题文档 + 代码里的链接 |
| "D3D12 退出码不可信" | 只有推理 | 一次干净的实测（失败时也是 2173） |

---

## 第十八批：把 Device 扫描里没读完的那几对读完（缺陷 48–49）

上一批（第十六批）的 `Device` 扫描报告了十几对检查条数不同的函数，
但我当时只**读了四对**（`UnmapBuffer` / `CreateShader` / `BeginFrame` / `EndFrame`），
其余按"大概是后端私有差异"放过了。这一批把剩下的读完。

**结论：放过的那些里有一个严重的。**

### 先记两条扫过去的

* `CreateBuffer` D3D12=8 / Vulkan=18 —— 多出来的十条是
  `HasFlag(desc.usage, BufferUsage::X)` 到 `VkBufferUsageFlagBits` 的映射，
  D3D12 本来就不需要。**不是缺陷。**
* `CreateTexture` 的差异同理（内存类型选择、格式布局）。**不是缺陷。**

### 缺陷 48（严重）：D3D12 的 PSO 缓存键漏了两个它自己会用的字段

`CreateRenderPipeline` 里，哈希构建之后是：

```cpp
const auto cached = m_pipeline_cache.find(hash);
if (cached != m_pipeline_cache.end()) { ++cache_hit; return cached->second; }
```

**只按哈希查表，命中即返回，不做完整描述符比对。**
（Vulkan 侧多一层 `m_pipelines.Matches(...)`，D3D12 侧没有。）

而那个哈希里**没有**这些字段 —— 它们在同一个函数下面**确实被写进了 PSO**：

| 字段 | D3D12 用它做什么 | 在哈希里？ |
|---|---|---|
| `raster.depth_bias` | `RasterizerState.DepthBias` | **否**（Vulkan 有） |
| `raster.depth_bias_clamp` | `RasterizerState.DepthBiasClamp` | **否** |
| `raster.slope_scaled_depth_bias` | `RasterizerState.SlopeScaledDepthBias` | **否** |
| `depth_stencil.stencil_enable` | `DepthStencilState.StencilEnable` | **否**（Vulkan 有） |

后果：两个**只差 depth_bias** 的管线算出同一个键 → 第二次请求拿回第一个的
PSO → 深度偏移静默失效。症状是阴影贴图失去偏移（阴影痤疮），
而且**全程不报任何错**，缓存命中时也没有比对能发现。

四个字：**参数不同的 PSO 被错误复用** —— 正是这个文件里早就写下过的那类
"最难查的 bug"。

### 那处注释其实预言了它，只是承认没测

`triangle_probe.cpp` 的 PSO 缓存那一节写着：

> "如果哪天新增了影响 PSO 的字段却忘了加进 hash，症状会是
> '参数不同的 PSO 被错误复用'（最难查的一类 bug），
> 而这条测试至少能确认'完全相同的描述确实会命中'。"

**那不是"哪天"，是当时就已经发生了。** 而那段注释准确地说明了
为什么当时测不出来：它只测了"相同描述命中"，没测"不同描述不该命中"。

补上缺的那一半（判据：**只改一个字段的描述必须建出第二个 PSO**），
并给出一条独立判据（`created_count` 必须 +1，防止"返回新句柄但不建 PSO"
这种假修法）。

### 缺陷 49（中等）：`sample_count` 与 `stencil_enable` 在两个后端上都不对

真实情况比"只在 Vulkan 上有检查"更麻烦：

| | MSAA / 模板 |
|---|---|
| Vulkan | 打印一句 "ignored" 然后**继续** —— 返回一个可用的管线句柄，而它是 1x / 无模板的 |
| D3D12 | **照单全收**：`SampleDesc = {sample_count, 0}`、`StencilEnable = ...`，建出一个用不了的 PSO |

两个后端**一个忽略、一个接受，没有一个是明确拒绝**。

取严的那一边：这个引擎里所有纹理与后备缓冲都是单采样的，
深度格式只有 `D32_FLOAT`（没有模板分量）—— 也就是说一个 2x 的 PSO
**谁也画不出来**。所以两个后端现在一致地拒绝。

### 一个我自己犯的读表错误（值得单独记）

发现这一条的过程是这样的：我写了个新断言
`!msaa.IsValid() && !stencil.IsValid()`，预期两个后端都返回无效句柄。

**D3D12 通过，Vulkan 失败。**

原因是 Vulkan 那两条 `if` 里**只有 fprintf，没有 return**；
而我的检查清单扫描**只看了 `if (...)` 存不存在，没看里面有没有 return** ——
于是它把"打印一句"读成了"拒绝"。

> 这个仓库的第 6 条元教训写的就是：
> **一条只打印、不改变控制流的检查，等于没检查。**
> 而我在读自己扫描结果的时候没有应用它。

教训不是"扫描没用"，而是：**扫描的输出是"这里有个 if"，
不是"这里有个检查"。** 下结论仍然要打开看。

### 可证伪性

| 注入 | 实测 |
|---|---|
| 把 `depth_bias` 从 D3D12 的哈希里去掉（还原原缺陷） | 新断言在 **D3D12 上 FAILED=1**、在 **Vulkan 上 FAILED=0** —— 既证明断言可失败，也证明这个缺陷是 D3D12 独有的；还原并重新构建后回到 0 |

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| PSO 缓存键 | 漏 4 个会被写进 PSO 的字段 | 补齐 |
| "不同描述不该命中缓存" | **没有任何测试** | 有两后端各一条判据 + 探针主动触发 |
| `sample_count != 1` | Vulkan 忽略 / D3D12 接受 | 两个后端都拒绝 |
| `stencil_enable` | 同上 | 两个后端都拒绝 |
| Device 扫描未读完的对 | 4 对已读 | 全部读完（两对确认无缺陷，一对查出严重缺陷） |

---

## 第十九批：把"条数相同"的那些也读一遍（缺陷 50）

第十七批的教训刚写完 —— "扫描报的是'这里有个 if'，不是'这里有个检查'" ——
这一批就去处理那条更早写下、却一直没执行的限制：

> 第八批的扫描说明里写着："**条数相同不代表检查相同**，
> 条数不同也不都是缺陷。它的作用是**指出该去看哪一对**。"
> 而我只看了条数不同的那些。**条数相同的十四对，一对都没读。**

读完的结果：**大部分确实相同，但有一对不是。**

### 先记两处虚惊

* `SetVertexBuffer` 的 usage 检查：我的 `[X]`（会不会 return）探测器报了
  "不 return"，而实际代码第 1520 行就是 `return;`。
  **探测器自己有假阴性** —— 它的窗口太窄。
  凡是探测器的输出，都要回到源码确认一次。
* `ClearRenderTarget` / `ClearDepth`：两边的检查措辞完全不同
  （D3D12 查 `GetTrackedState` / `GetRTV`，Vulkan 查 `ResolveImage` /
  画面布局），但**是同一件事的两种 API 表达**。不是缺陷。

### 缺陷 50（中等）：`SetPipeline` 在两个后端上检查的是**两件不同的事**

| | 检查 |
|---|---|
| D3D12 | `entry->first_used_frame == 0` → 记首次使用帧（纯诊断，给 `--dump-psos` 用） |
| Vulkan | `m_current_layout.IsValid() && entry->layout_handle != m_current_layout` → **报"换了 PSO 但 layout 不同"** |

两边条数都是 3，**所以条数扫描永远发现不了它**。

D3D12 侧为什么也需要这条：命令列表上设的 root signature 来自 **layout**，
而 draw 时生效的是 **PSO 自带的那个**。两者不一致时，之前按旧 layout 下标
设的 root 参数会被**按 PSO 的 layout 重新解释** —— 描述符落进错误的槽位，
画面是错的，而每一步都合法。调试层会报 "the root signature does not match
the PSO"，**release 下不会**。

而 `D3D12PipelineEntry` **本来就有 `PipelineLayoutHandle layout{}` 字段** ——
数据一直都在，只是没人比。

### 修法：与 Vulkan 同一条提示，不拒绝

Vulkan 那条是**提示而非拒绝**，理由写得很清楚："多数情况下调用方是成对设的，
报出来是为了让人发现'我换了 PSO 却忘了重设 layout'"。D3D12 侧照抄这个判断 ——
把一个能跑的组合拦死不是这里想要的。

### 覆盖：给提示一个调用点

这条提示需要"两个不同的 layout + 一个 PSO"才造得出来，而探针里原来只有一个
layout。所以 `--triangle-probe` 现在建**第二个 layout**（内容相同、句柄不同），
先绑它再绑老 layout 的 PSO：

```
[triangle-probe] CreatePipelineLayout returns a DISTINCT handle for a separate call  ok
[RHI][D3D12]  SetPipeline: this PSO uses a different pipeline layout than the one currently bound...
[RHI][Vulkan] SetPipeline: this PSO uses a different pipeline layout than the one currently bound...
```

顺带这一句也成了一条判据：`CreatePipelineLayout` 两次调用必须给出**不同的句柄**
（相同描述复用句柄本身没错，但会让上面那个条件永远是空的 ——
这一条防的是"测试自己把自己变成空跑"）。

### 可证伪性

| 注入 | 实测 |
|---|---|
| 把 D3D12 的 `entry->layout != m_current_layout` 去掉 | 提示数从 1 条掉到 **0 条**；还原**并重新构建**后回到 1 条且 `FAILED=0` |

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| "条数相同"的 14 对 | **一对都没读** | 全部读过；13 对确认等价，1 对查出缺陷 |
| `SetPipeline` 的 layout 一致性 | 只有 Vulkan 报 | 两个后端都报 |
| 这条提示的调用点 | —— | 探针每后端触发一次 + 验收计数 |
| 探测器输出的可信度 | 当成结论用 | 明确记下**有假阴性**，必须回源码确认 |

---

## 第二十批：把 Device 扫描剩下的那几对也读完（缺陷 51）

第十九批刚把 `CommandList` 的"条数相同"读完，这一批继续清上一次扫描
留下的尾巴 —— 第十六批的 `Device` 扫描里，我在第四十一批读完了
`CreateBuffer` / `CreateTexture` / `CreatePipelineLayout` / `CreateRenderPipeline`，
但 `CreateBindGroup` / `CreateSwapChain` / `DestroySwapChain` 与各 `Destroy`
重载**一直没读**。这一批读了 `CreateBindGroup`。

### 缺陷 51（严重）：D3D12 的 `CreateBindGroup` 让描述符槽位"留着上一帧的内容"

D3D12 侧有四个分支是**打印 + `continue`**（跳过这一项，继续建别的）：

| 分支 | D3D12 行为 | Vulkan 行为 |
|---|---|---|
| 无效纹理句柄 | 打印 + `continue` | **整个调用失败** |
| 未实现的绑定类型 | 打印 + `continue` | **整个调用失败**（`MAX_ENUM`） |
| 无效缓冲句柄 | 打印 + `continue` | **整个调用失败** |
| 无效采样器句柄 | 打印 + `continue` | **整个调用失败** |

**`continue` 的后果比"少写一个描述符"严重得多**：

* 描述符堆的内存**不会清零**
* 每帧的分配区是**复用的**

于是那个没被写入的槽位里，留着的是**上一帧某个别的资源**的描述符。
着色器会稳定地采样到一张完全无关的纹理 —— 画面"有内容，但不对"。

而 D3D12 侧自己的注释在两处都写着"空描述符会让着色器读到 0，
那看起来像'纹理是黑的'，指向完全错误的方向" —— 也就是说
**"留空"这件事的害处是被想清楚过的，只是没意识到 `continue` 连"留空"都不是。**

### 修法：让整个调用失败（与 Vulkan 一致，且取严）

四处 `continue` 全部改成 `return {}`。这也让"这个绑定没建起来"
变成一个调用方**立刻能看到**的事实（无效句柄），而不是一个
看起来正常、画面却不对的句柄。

### 一处**故意**保留的差异

`tex->state != ResourceState::ShaderResource` 那一条 D3D12 仍是
"打印但**照样写入描述符**"，注释里给了理由："一个'状态可能不对但内容正确'
的 SRV 比一个空描述符更容易看出问题"。这条**不改** —— 它写的是**正确内容的**
描述符，只是状态可能不对，与上面四条"根本没写"是两件事。

### 可证伪性

| 注入 | 实测 |
|---|---|
| 把"无效纹理"那一条改回 `handle.ptr += increment; continue;` | 新断言 `FAILED`（探针 `FAILED=2`，并触发 `setup failed, aborting`）；还原**并重新构建**后回到 0 |

覆盖：`--texture-probe` 用同一个 layout 建一个**引用无效纹理句柄**的
BindGroup，断言两个后端都返回无效句柄 —— 否则这四处改动没有调用点。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| D3D12 绑定组里的无效句柄 | 打印后继续，槽位留着上一帧的描述符 | **整个调用失败**（与 Vulkan 一致） |
| 未实现的绑定类型 | 同上 | 同上 |
| `tex->state` 那条 | 打印但写入正确描述符 | **保持不变**（有意为之，理由见上） |
| 这四条改动的调用点 | —— | 探针每后端触发一次 + 验收计数 |
| Device 扫描的尾巴 | `CreateBindGroup` / `CreateSwapChain` / `DestroySwapChain` / `Destroy` 重载未读 | `CreateBindGroup` 已读**（查出缺陷）**；其余三项仍待读 —— 明确记在这里，不假装扫完了 |

---

## 第二十一批：把 `Destroy` 的八个重载逐对读一遍（缺陷 52）

继续清第十六批 `Device` 扫描的尾巴。这一批读了**八个 `Destroy` 重载**
（八种资源 × 两个后端）。

（扫描器把它们合并成一个键 `Destroy`，所以"14 vs 26"那个数字本身没有意义 ——
这一批是按**重载逐个**读的。）

### 先说结论：十六个里十五个完全一致

每一个（两个后端、除 fence 外的七种资源）都是同一个形状：

```cpp
if (!m_pool.Release(handle, released))
{
    if (handle.IsValid() && handle.index < m_pool.slot_count())   // 悬垂
    { 报出 idx/gen }
    return;   // 重复销毁：静默
}
```

理由也写在每一处：**重复销毁是上层的常见写法**（"路径 A 和路径 B 都负责
清理"），报错只会刷屏；而**悬垂句柄**意味着这次 Destroy 释放的是
**此刻住在那个槽位里的另一个资源** —— 那是真正的 bug。

### 缺陷 52（中等）：Vulkan 的 `Destroy(texture)` 是那唯一的一个例外

```cpp
if (!m_textures.Release(handle, released))
{
    std::fprintf(stderr, "Destroy(texture): invalid or already-destroyed handle\n");
    return;
}
```

**两种情况共用一句无条件的话。** 于是它两头都错：

* 把**无害**的那半报了（违反"重复销毁静默"的约定，只会刷屏）
* 把**危险**的那半和它混成同一句话（真出问题时，和刷屏的那句长得一样，
  分不出来）

而现在两种句柄的区别恰好就是"世代有没有变" —— 池子里一直记着这个信息，
只是这一处没用。

已改成与另外十五个重载逐字一致。

### 顺带确认：`DestroySwapChain` 的差异不是缺陷

D3D12 侧有 4 条检查、Vulkan 侧只有 1 条。读完发现 D3D12 那三条是
"关闭还开着的命令列表"与"清掉 `m_active_swap_chain`" ——
而 grep 显示 **Vulkan 侧根本没有 `m_active_swap_chain` 这个成员**。
那是 D3D12 自己缓存的一个指针（让 `EndFrame` 不必被塞一个句柄就能 Present），
Vulkan 用别的方式找交换链。**结构不同，不是漏检查。**

### 覆盖：悬垂句柄需要一个调用点

没有任何正常调用方会拿悬垂句柄去销毁，所以主动造一次：
`--format-probe` 现在建一张纹理 → 销毁 → **再建一张（池复用同一槽位、世代 +1）**
→ 拿**旧句柄**再销毁一次。

实测两个后端的报告完全对称（同一槽位、同一世代）：

```
D3D12  Destroy(texture): stale handle (idx=3 gen=5).
Vulkan Destroy(texture): stale handle (idx=3 gen=5) -- the slot was already released
       and possibly reused. Destroying with a stale handle releases whatever now
       lives in that slot.
```

顺带这一句也成了一条判据：**销毁后重建必须拿到不同的句柄**（世代 +1）——
它同时验证了池的世代机制，也防止上面那个条件永远为空。

### 可证伪性

| 注入 | 实测 |
|---|---|
| 把 Vulkan 那条 `handle.IsValid() && ...` 去掉（还原原来的合并写法） | 悬垂报告从 1 条掉到 **0 条**；还原**并重新构建**后回到 1 条且 `FAILED=0` |

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `Destroy(texture)`（Vulkan） | 重复销毁刷屏、悬垂句柄分不出来 | 与另外十五个重载逐字一致 |
| `DestroySwapChain` 的 4 vs 1 | 疑似漏检查 | 读完确认是结构差异，**不改** |
| 悬垂句柄路径的调用点 | —— | 探针每后端触发一次 + 验收计数 |
| `Destroy` 八个重载 | 合并成一个键，从未逐对读过 | **已逐对读完**（一处缺陷，其余一致） |
| Device 扫描剩余未读 | `CreateSwapChain` / `DestroySwapChain` / `Destroy` 重载 | **只剩 `CreateSwapChain`**（13 vs 21）—— 明确记下 |

---

## 第二十二批：Device 扫描的最后一项，与一次"我差点把不可证伪的断言当成验证"（缺陷 53）

这一批读完第十六批 `Device` 扫描的**最后一项**：`CreateSwapChain`（13 vs 21）。

### 读完的结果：只有一处不对称

21 vs 13 的差距绝大部分是**合法的后端差异**：Vulkan 那边要查 surface 支持、
present 队列族、`currentExtent`、格式与 present mode 选择、图像数量、
每张图的信号量；D3D12 那边是 factory / tearing 支持、堆创建、`GetBuffer`。
**这些都不是缺陷。**

真正的一处不对称：

| | 零尺寸 `CreateSwapChain` |
|---|---|
| Vulkan | `if (desc.width == 0 \|\| desc.height == 0)` → **拒绝** |
| D3D12 | **没有这条检查** |

而 D3D12 **自己的 resize 路径早就有**（"窗口最小化时尺寸会是 0，
交换链不允许 0 尺寸"）—— 只有创建路径漏了。

### 缺陷 53（轻微，且**收益与原因都与我最初写的不一样**）

我最初写下的理由是：

> "DXGI 的 `CreateSwapChainForHwnd` 把 Width/Height = 0 解释成'用窗口客户区
> 的大小'，于是交换链按窗口尺寸建出来，而我们记录 0，下游 viewport 变成
> 1x1 —— 什么都没画出来且不报错。"

**注入验证的时候发现这是错的。** 把新加的检查去掉之后实测：

```
[RHI][D3D12] CreateSwapChainForHwnd failed (hr=0x80070005).
```

DXGI **自己就拒绝了**（`E_ACCESSDENIED`），进程根本没走到记录尺寸那一步。

所以真实收益小得多，但仍然是真实的：调用方原来看到的是一句
**方向完全错误**的 `E_ACCESSDENIED`（它指向窗口所有权 / 权限），
现在是一句 `zero extent (0x0)`。两者之间没有任何提示关系 ——
而"报错把人带向错误的方向"正是这个项目一直在处理的那类问题。

### 更值得记的：我在同一批里差点把一条**不可证伪的断言**当成验证

探针里我加了这一条：

```cpp
ok &= Step(!zero_chain.IsValid(), "a zero-extent swap chain is refused on BOTH backends");
```

注入实验的结果是 **探针的 Step 失败数 = 0** —— 也就是说
**把被测的检查整个删掉，这条断言照样通过**，因为 DXGI 自己也会拒绝。

那它就是一条不可证伪的断言，与项目里已经记过的 `Step(true, ...)` 同类，
只是更隐蔽：它看起来是在断言一个真实性质。

【处置】两件事都做了：

1. 断言**保留**（它确实在守"两个后端都返回无效句柄"这个语义），
   但在探针里和审计里都写明**它在本机不可证伪**。
2. **真正的判据换成"日志里有没有那句 `zero extent`"** ——
   这一条是**可证伪的**：注入掉检查之后，`zero extent` 的出现次数
   从 1 掉到 **0**，验收脚本随即报错。

> 一条断言"跑得过"，和一条断言"能失败"，是两件事。
> 这一批的价值有一半在于：**在声称它被验证之前，先做了那个注入。**

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 零尺寸 `CreateSwapChain`（D3D12） | 靠 DXGI 报 E_ACCESSDENIED | 自己报 `zero extent (0x0)` |
| 该检查的判据 | —— | 日志里的 `zero extent`（**可证伪**，注入后 1→0） |
| 那条 `!IsValid()` 断言 | 我以为是验证 | 明确标注**本机不可证伪** |
| 第十六批 `Device` 扫描 | `CreateSwapChain` 未读 | **全部读完**；累计从这里查出 4 个缺陷（48/51/52/53） |

---

## 第二十三批：复查我自己声称验证过的断言（一条更正）

上一批（第二十二批）差点把一条**不可证伪的断言**当成验证。既然如此，
就该回头查一遍自己最近加的那些断言 —— **"我跑过注入实验"和
"那条断言真的失败了"是两件事**，而第二十二批刚刚证明了这一点。

这一批复查了第十二批（交换链 resize）那两条，因为那次的验证记录最粗：
当时的记录是"注入后 `exit=1`，`FAILED=3`"—— **查的是总数，不是那一条**。

### 复查结果：那两条断言**没有被证明可证伪**，而且我当时的说法是错的

复现当时的注入（resize 时不释放旧的后备缓冲条目），用**精确到探针行**的
计数重跑：

```
[swapchain-probe] FAILED: GetCurrentBackBuffer invalid at frame 0
[swapchain-probe] rendered all frames without a hard failure     FAILED
```

**探针在渲染循环里就死了，根本没有走到 resize 那两条断言。**

也就是说当年那次注入证明的是"渲染循环断言会失败"，而我把它读成了
"泄漏断言会失败"。两条 resize 断言（`a frame renders after resize`、
`resize released the old back buffers`）至今**没有任何一次实验让它们翻红**。

### 为什么这一条没能像其它那样证伪

那个注入的破坏力太大：不释放旧条目会让 resize 之后的交换链整个不可用，
于是**前面那条硬失败把后面两条盖住**了。这与第二十二批那条
（DXGI 自己也会拒绝，于是断言恒真）是同一族问题：
**判据的位置在另一条判据的下游，而下游永远走不到。**

要单独证伪它们，需要一个"resize 成功但泄漏"的注入 ——
我这一轮没有找到；不释放会连渲染一起弄坏，只释放一半又不是被测代码的行为。

### 处置

**不假装它们被验证过了。** 记在这里，说明：

* 这两条断言**不是没用** —— 如果哪天真出现"resize 成功但泄漏"，
  它们会抓到；而且验收脚本要求它们出现并报 ok，"被跳过"仍然是失败。
* 但它们的**可证伪性未经证明**，而"跑得过"不等于"能失败"。
* 需要它们的下一步不是"再跑一次同样的注入"，而是
  **造一个只违反那一条、不违反上游的注入** —— 那才是这类断言的正确验证方式。

### 顺带：其余断言的复查结论

按"当时是否精确到那一条"分类，逐条回看：

| 批次 | 断言 | 当时的判据 | 结论 |
|---|---|---|---|
| 17 (MeshPool) | 销毁后句柄失效 / live_count 归零 | 打印出了**具体哪两条** FAILED | 精确 |
| 18 (PSO 缓存键) | 只差 depth_bias 的描述不命中缓存 | 具体断言在 D3D12 上 FAILED、Vulkan 上未 FAILED | 精确 |
| 19 (`SetPipeline` 提示) | 提示条数 | 1 → 0 | 精确 |
| 20 (无效纹理) | 整个调用失败 | 具体断言 FAILED（+`setup failed`） | 精确 |
| 21 (悬垂句柄) | 报告条数 | 1 → 0 | 精确 |
| 22 (零尺寸) | 日志文本 | 1 → 0（且**发现 `!IsValid()` 那条不可证伪**） | 精确 |
| **12 (resize)** | **`exit` + 总数** | **查的是 `FAILED=3` 这个总数** | **不精确 —— 本批更正** |

> 这一栏的价值不在于"其它都对"，而在于**它给出了一个可以判定的问题**：
> 我当时查的是"有没有失败"，还是"**那一条**有没有失败"？
> 只要答不上来，那次的验证就不算数。

---

## 第二十四批：把上一批说要造的注入造出来（那条断言确实可证伪）

上一批的结论里留了一句具体的话：

> "需要它们的下一步不是'再跑一次同样的注入'，而是
> **造一个只违反那一条、不违反上游的注入**。"

这一批就做这件事。

### 为什么第一次的注入证伪不了它 —— 想清楚了原因

第一次的注入是"resize 时不释放旧的后备缓冲条目"。它证伪不了这一条，
根因不是"破坏力太大"这么含糊，而是一个很具体的事实：

**不释放条目，DXGI 就仍然看得到后备缓冲的引用**，于是
`ResizeBuffers` **自己就失败了**。resize 失败 → 交换链没有后备缓冲 →
探针在渲染循环里报 `GetCurrentBackBuffer invalid at frame 0` 并中止。

也就是说那次实验证明的是"**不释放会把 resize 本身弄坏**"，
而不是"泄漏计数那条断言会失败"。**它检验的其实是相反的方向。**

### 只违反那一条的注入

要让 resize **成功**、同时又**泄漏**，就得把两件事分开：

```cpp
D3D12TextureEntry* e = m_textures.Get(back_buffer);
if (e != nullptr) { e->resource.Reset(); }   // 丢引用，但保留槽位
```

——**引用放了（`ResizeBuffers` 能成功），槽位没放（于是泄漏）**。

实测结果正是想要的形状：

```
[swapchain-probe] rendered all frames without a hard failure     ok      <- 上游没坏
[swapchain-probe] after resize: back buffer 800x450, live_textures=6     <- 泄漏了
[swapchain-probe] a frame renders after resize (the swap chain is still usable) ok
[swapchain-probe] resize released the old back buffers (live_textures stays 3, not 6) FAILED
```

**上游两条都 ok，只有被测的那一条 FAILED，`live_textures` 正好是 6。**
还原并重新构建后回到 0 条失败。

### 这一批真正值得记的：一类断言的正确验证方式

> **当一条断言位于另一条的下游时，破坏性的注入只会证明上游会失败。
> 要证明下游那条，注入必须只碰它。**

第一次的注入破坏了"resize 能成功"这个前提，于是下游的断言永远走不到 ——
**而当时的记录里我把"有失败"读成了"那一条失败了"。**

这与第二十二批（DXGI 自己也会拒绝，于是断言恒真）是同一族的两面：

| | 症状 | 断言看起来 |
|---|---|---|
| 第二十二批 | 被测的检查删掉，行为也没变（另有一层替它兜住） | **恒真** |
| 第二十三批 | 注入太狠，上游先炸 | **走不到** |

两种情况下"跑得过"都不等于"能失败"。区别在于：
前者要去掉替它兜底的那一层，后者要把注入收窄到只碰它。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| resize 泄漏断言的可证伪性 | **未经证明**（我上一批刚更正过） | **已证明**：只碰它的注入让它 FAILED，且上游全绿 |
| 那两条断言的记录 | "未经证明" | 实测结论 + 注入代码片段，写在断言旁边 |
| 一类断言的验证方式 | 没有成文的说法 | **"注入必须只碰被测的那一条"** —— 记进探针与审计 |

---

## 第二十五批：换个方向扫 —— 按**字段**查谁在读它（缺陷 54）

前二十四批扫的都是"同一个函数在两个后端上写了什么检查"。
这一批换一个轴：**公共描述结构体里的每一个字段，两个后端到底读不读它。**

这个轴对应的是项目里已经踩过两次的那一类：
`ShaderDesc::entry_point`（D3D12 忽略、Vulkan 必需）、
`VertexAttribute::location`（同样）。**"一个被后端忽略的字段，
看起来与一个没用的字段一模一样。"**

### 做法

解析公共层的 23 个结构体，取出每个字段名，然后在两个后端的 `.cpp` 里
数 `.<字段名>` 的出现次数。次数为 0 = 那个后端根本不读它。

### 缺陷 54（中等）：`BindingDesc::visibility` 与 `PushConstantRange::visibility` 谁也不读

而 D3D12 侧**有现成的翻译函数**：

```cpp
D3D12_SHADER_VISIBILITY ToShaderVisibility(ShaderVisibility visibility)
{
    case ShaderVisibility::Vertex:  return D3D12_SHADER_VISIBILITY_VERTEX;
    case ShaderVisibility::Pixel:   return D3D12_SHADER_VISIBILITY_PIXEL;
    ...
}
```

**它从定义那天起零调用点** —— 三处 root parameter 全部硬编码
`D3D12_SHADER_VISIBILITY_ALL`。实测确认：`grep ToShaderVisibility` 只返回定义那一行。

而 `d3d12_resources.cpp` 里还留着一条注释：
"3. ShaderVisibility 必须正确填。填 All 能用但会降低驱动优化空间；"
—— **也就是说"该填"这件事是知道的，只是没人填。**

Vulkan 侧同样硬编码 `VK_SHADER_STAGE_ALL`，但那边注释写明是
"刻意的保守选择"。

### 为什么这一批**只标注、不接上**

因为三个字段的处境不同，而其中一个是**不能只改一边**的：

| 字段 | 处境 | 该怎么做 |
|---|---|---|
| `visibility` | 两边都硬编码 ALL；D3D12 的翻译函数是死代码 | **必须两边一起接** |
| `has_counter` | 依赖计算着色器（M6） | 有意推迟 |
| `is_bindless` | `vulkan_bind_group.cpp` 注明"M6 才启用" | 有意推迟 |

`visibility` 如果只让 D3D12 生效，就制造出一个**新的跨后端分歧** ——
那比两边都不生效更糟（一边按声明收窄、另一边仍然 ALL）。
**这类"只改一边"的诱惑正是这个项目一直在防的东西。**

所以处置是：把"**这一组字段两个后端都不读，设了没有效果**"写在
字段旁边（`descriptors.hpp`），并写清每个字段为什么是这个状态、
以及 `visibility` 的正确改法。**先不让下一个人以为它生效。**

### 另外两项确认无问题

* `DeviceDesc::api` / `enable_validation` 显示"只有一个后端读"，
  是因为它们由**公共层**的 `Device::Create` 读 —— 扫描没算公共层的 `.cpp`。
  **扫描的假阳性。**
* `DeviceCaps::timeline_fence` 在 D3D12 侧从不出现：它从不被赋值，
  于是始终是默认值 `false`。而"两个后端都不做用户级 fence"是真的
  （`CreateFence` 是唯一的 `NotImplemented`），**所以这个 false 是诚实的**。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| 按字段查"谁在读它" | 从没做过 | 扫过 23 个结构体 |
| `BindingDesc::visibility` 等五个字段 | 看起来会生效 | **字段旁边写明"设了没用"及原因** |
| `ToShaderVisibility` 零调用 | 无人知道 | **已记录**（含"必须两边一起接"的理由） |
| 一类诱人的错修法 | —— | 明确写下"不要只改一边" |

---

## 第二十六批：把"`visibility` 为什么接不上"想清楚（一条比上一批更准确的结论）

上一批对 `visibility` 的结论是"**必须两边一起接**"。这一批准备动手时，
把三个硬约束查清楚了 —— 结论要更准确一层：
**接不上的原因不在"接几边"，而在那个类型本身表达不了。**

### 三条硬约束

**① `ShaderVisibility` 是扁平枚举，不是位掩码**

```cpp
enum class ShaderVisibility : uint8_t { All = 0, Vertex, Pixel, Compute };
```

于是"这个绑定 **VS 和 PS 都要用**"这句最基本的话，**它根本说不出来**。
而两个 API 那边恰好一个能、一个不能：

| | 形状 | 能否表达"VS 和 PS 都要用" |
|---|---|---|
| Vulkan `VkShaderStageFlags` | **位掩码** | 能 |
| D3D12 `D3D12_SHADER_VISIBILITY` | **互斥枚举**（VERTEX / PIXEL / … / ALL） | **不能**（只有 ALL 这一种"多阶段"） |

**② 两边的粒度不同**

D3D12 的可见性是**每个 root parameter 一个** —— 而我们的 `param` 是**每个 set 一个**
（一个 set 聚合成一张描述符表）。我们的 `visibility` 却是**每个 binding 一个**。

所以同一个 set 里两个 binding 声明了不同可见性时，D3D12 上没有
"既正确又更窄"的取值：只能取**并集**，而并集本身也可能落回 ① 那个坑
（Vertex|Pixel 在 D3D12 上没有对应常量，只能退到 ALL）。

**③ Vulkan 侧是可以精确表达的**（逐 binding 的位掩码）

也就是说，**两个后端能表达的精度本来就不同** —— 这不是谁写漏了，
是两种 API 的形状差异，与 `ResourceState` 展开成五元组是同一类。

### 结论：正确的修法是先改类型，而那是接口改动

修法按顺序是：

1. 把 `ShaderVisibility` 从扁平枚举改成**位掩码**（公共层，接口改动）
2. Vulkan：直接映射到位掩码
3. D3D12：取该 set 内所有 binding 的并集；不可表示时退到 ALL，
   并**在退化时报出来**（否则就是又一次"静默放宽"）

**第 1 步是接口改动，归接口所有者决定。** 上一批我只说了"要两边一起接"，
那会让人以为这是个可以顺手做完的实现活 —— 而它其实卡在一个类型设计上。
这一批把这一点写清楚，写在字段旁边（`descriptors.hpp`）。

> 一条经验：**"这个字段没人读"有两种原因** ——
> 一种是"忘了接"（那是一个实现任务），
> 另一种是"**这个类型接不上**"（那是一个设计任务）。
> 只看"有没有人读"是分不出这两种的，要看**读它需要什么类型**。

### 这一批的净结果

| | 改前 | 改后 |
|---|---|---|
| `visibility` 接不上的原因 | "要两边一起接"（像是实现活） | **类型表达不了 + 粒度不同**（是设计活） |
| `ShaderVisibility` 的形状问题 | 无人知道 | 记在字段旁边，并写明三步修法 |
| 这类扫描的结论粒度 | "有没有人读它" | 加上"**读它需要什么类型**"这一问 |

