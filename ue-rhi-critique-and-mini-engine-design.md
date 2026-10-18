# UE RHI 架构批判 & 小型教学引擎的设计取舍

> 读者前提：已有 Vulkan instance / physical device / logical device 打底，想看的是"机制"而不是"入门"。
> 凡标注 **常见观点/未证实** 的段落，我找到了现象证据但没有找到权威一手来源。

---

## 1. Unreal Engine RHI 的具体技术批评

### 1.1 `FRHIResource` 与引用计数：生命周期被外包给一条全局"收尸队列"

- `FRHIResource` 是所有 RHI 资源的基类，提供 `AddRef()` / `Release()` / `GetRefCount()`；析构函数是 **protected**，Epic 官方 API 文档给的备注原文是：*"RHI resources should only be destructed via the deletion queue, so this is protected to prevent others from 'delete'ing these directly."*（[FRHIResource API](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI/FRHIResource)）
- 同一页还列出了 `bAllowExtendLifetime`、`DisableLifetimeExtension()`、`static void GatherResourcesToDelete(TArray<FRHIResource*>&, bool bIncludeExtendedLifetimeResources)`、`static void DeleteResources(...)`。这意味着 RHI 内部有**两级**延迟删除容器。
- 这不是纸面设计，是可测量的开销。Epic 论坛上有一个完整案例帖：*"The 'Gather Deleted Resources' is taking more than 5 ms per frame every frame."* 提问者贴出的源码显示 `PendingDeletesWithLifetimeExtension.ConsumeAllLifo(...)` 与 `PendingDeletes.ConsumeAllLifo(...)` 两个 MPMC 队列，并且 profile 显示耗时集中在 `AllocatorType::Free(Node)` 与 emplace；官方回复给出的缓解手段是 `r.SceneRender.CleanUpMode`（0=当帧 render thread 立即清、1=异步 task、2=延迟到下一帧 scene render）。（[论坛帖](https://forums.unrealengine.com/t/render-thread-gathering-deleted-resources/2718044)）

**机制层的批评**：`Release()` 递减到 0 不等于对象被销毁，只是把它塞进一个跨线程队列；真正的析构由 render thread **每帧**批量收割。后果有三：(a) 释放时机与帧边界强耦合，与 C++ RAII 语义脱节；(b) 全局单点队列 + 通用分配器成为热点（上面那个 5ms 就是证据）；(c) 为了覆盖"GPU 还在用"的窗口，必须额外引入 lifetime extension 机制——一个纯粹为了弥补抽象缝隙而存在的概念。

### 1.2 为什么资源创建必须在 RenderThread：命令列表是"数据"，不是"调用"

Epic 官方《Parallel Rendering Overview》把架构讲得很清楚（[文档](https://dev.epicgames.com/documentation/en-us/unreal-engine/parallel-rendering-overview-for-unreal-engine)）：

- RenderThread 是 **frontend**，把平台无关命令入队到 renderer command list；
- RHIThread 是 **backend**，翻译并执行；
- 命令是 **`FRHICommand` 模板的派生结构体**，重写 `Execute()`，在翻译期调用 `IRHICommandContext`；
- *"There is a derived `RHICommandContext` for each platform and API... The command's context is responsible for state-shadowing, validation, and any API-specific details."*

关键推论：**凡是不能被表达成一个 `FRHICommand` 结构体的操作，都走不了这条流水线**。资源创建/销毁、PSO 创建、texture Lock/Unlock 都属于这类。文档自己承认：Lock/Unlock *"are issued by the Render Thread directly. In these cases, the Engine will either flush the RHI Thread and wait for the operations to finish, or it will copy the data and queue it."*

所以"资源只能在 render thread 创建"不是洁癖，而是 **`FRHICommandList`（记录器）/ `IRHICommandContext`（执行器）二分**的直接后果：创建操作既有返回值、又直接触碰驱动对象表，在"先记录后翻译"的模型里无处安放。

`FRHICommandListImmediate` 就是为此存在的逃生舱，RDG 文档明确警告：*"Avoid using `FRHICommandListImmediate` unless strictly necessary, as it disqualifies the pass from executing in parallel."*（[RDG 文档](https://dev.epicgames.com/documentation/en-us/unreal-engine/render-dependency-graph-in-unreal-engine)）

同步模型上，UE4/5 默认是 "single frame behind" 渲染器，由 `FFrameEndSync` 与 `FRHICommandListImmediate::RHIThreadFence` 仲裁（同上文档）。一整套降级开关的存在本身就是复杂度证据：`r.rhithread.enable`、`r.rhicmdbypass`、`r.rhicmdusedeferredcontexts`、`r.rhicmduseparallelalgorithms`。

### 1.3 Immediate / Deferred 与 `RHICmdList` 批处理

从 [RHI 模块 API 索引](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI) 可以还原出类型分层：

- `FRHICommandListBase` —— 命令数据的真正载体（文档备注：*"All command list members should be contained within `FRHICommandListBase`. The Immediate/Compute/regular types are just interfaces."*）
- `FRHICommandListImmediate` —— 立即模式逃生舱
- `FRHICommandList` —— 可并行录制的 deferred 列表
- `FRHIComputeCommandList` —— graphics/compute 共享接口（async compute 的前提）
- `FRHICommandList_RecursiveHazardous` —— 备注直言是 *"Helper to enable the use of graphics RHI command lists from within platform RHI implementations"*，即**在后端实现里复用命令列表是危险行为**。

**批评**：deferred 录制意味着录制期无法知道最终状态，需要 state shadowing；而 `IRHICommandContext` 的注释把 "state-shadowing, validation" 和 "API-specific details" 并列，说明后端要自己维护一份影子状态机。

### 1.4 "太厚 / 太薄"：RHI 抽象了什么，漏了什么

RHI 抽象了**绘制/派发/资源/状态设置**这一层——约 60 个 `FRHICommand*` 结构体就是它的 ABI 面（`FRHICommandDrawIndexedPrimitive`、`FRHICommandSetGraphicsPipelineState`、`FRHICommandResourceTransition`、`FRHICommandSetShaderParameters`、`FRHICommandSetStaticUniformBuffer` …）。它**没有**抽象掉的有：

- **绑定模型粒度不匹配（最尖锐的一条）**。RDG 文档解释 static uniform buffer 槽位的由来：*"Mesh Draw Commands in the renderer are cached and shared between multiple passes and views... the Mesh Draw Command would also need to know the pass / view uniform buffer resources in order to properly bind them. To solve this, a Static binding model is used for Uniform Buffers."* 即 UE 的 draw command 缓存粒度（pass 级）与 PSO 绑定粒度对不上，只能发明 `IMPLEMENT_STATIC_UNIFORM_BUFFER_SLOT` / `SetStaticUniformBuffers` 这套"后门槽位"来绕开下面这条规则。
- **PSO 绑定会作废所有 shader binding**。RDG 文档白纸黑字：*"Binding a pipeline state on the command list invalidates all shader bindings. You are required to bind all shader parameters after setting the PSO."* 这在 Vulkan/D3D12 上等于放弃 descriptor set 复用语义，退化成"每次换 PSO 重设全部描述符"。
- **PSO 数量与缓存**。UE 侧存在一整套机制：`FGraphicsPipelineStateInitializer`、`TPsoLruCache`（LRU）、`FPipelineFileCacheManager`、`FPSOPrecacheRequestID`、`FPSORuntimeCreationStats`、`FPipelineCacheFileFormatPSO`，以及 `FRHIGraphicsPipelineStateFallBack`（备注：*"used as a fallback for RHIs that dont support PSOs"*）——全在 [RHI 索引](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI) 里。vkguide 作者给的量级对比很刺眼：*"A engine like the Doom Eternal one has ~200 total pipelines for the game, while unreal engine projects often end up at 100.000+ pipelines, and compiling that many pipelines causes lots of stutters, uses lots of space, and prevents advanced render functionality like draw-indirect."*（[vkguide Engine Architecture](https://vkguide.dev/docs/new_chapter_4/engine_arch/)）——这是教程作者的观察，**不是 Epic 的官方数据**，但方向与 UE 自带的 precache/LRU/file-cache 机器互相印证。
- **资源状态与屏障**。UE 确实有抽象：`FRHITransitionInfo`、`FRHITransition`、`FRHITrackedAccess`、`FRHICommandResourceTransition`（[FRHITransitionInfo API](https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/RHI/FRHITransitionInfo/__ctor)）。但它是**必须被人为/框架显式驱动**的；UE4 时代这活由渲染器手写，UE5 上移到图编译期。
- **平台分支**。RHI 的实例化走的是 `PlatformCreateDynamicRHI()` 这类"每平台一个 `PlatformDynamicRHI.cpp`、靠条件编译选入"的路子，而不是统一的抽象工厂（第三方源码笔记：[UE4 RHI与条件式编译](https://www.shuzhiduo.com/A/qVdelwr15P/)）。再叠加 `RHISupportsRayTracing`、`FRHIGlobals::SupportsRHIThread`、`TRHIGlobal` 这些 `GRHI*` 全局能力开关，渲染器代码里出现能力分支几乎是必然。**常见观点/未证实**：我找到了 `GRHI*` 能力开关与逐平台条件编译的存在证据，但没找到 Epic 官方承认"渲染器代码里有大量 `#if PLATFORM_` 分支"的一手文档。

### 1.5 RDG 为什么必须加在 RHI 之上

把 RDG 官方能力清单反过来读，就是 RHI 没做到的事（[RDG 文档](https://dev.epicgames.com/documentation/en-us/unreal-engine/render-dependency-graph-in-unreal-engine)）：

- *"Allocation of transient resources with optimal lifetimes and memory aliasing"*
- *"Transitioning of sub-resources using split-barriers to hide latency and improve overlap on the GPU"*
- *"Parallel command list recording"*
- *"Culling of unused resources and passes in the graph"*
- *"Validation of API usage and resource dependencies"*

一句话：**RHI 把"怎么把一条命令发给驱动"做对了，但把"什么顺序、什么内存、什么屏障"整个推给了上层手写。** vkguide 作者在实现自己的简化 render graph 时描述了完全相同的痛点：*"keeping track of all the barriers needed for everything gets out of hand very quickly... even at that scale the barriers were already annoying and a common source of mistakes."*（[vkguide Framegraph 章节](https://vkguide.dev/docs/ascendant/ascendant_light/)）

而且 RDG 自己也在妥协：`FRDGBuilder` 是 *"single-threaded and only one instance may be instantiated at a time, precluding hierarchical or side-by-side graphs"*；RDG uniform buffer *"may not null resource parameters, and it is not possible for a shader to reflect and cull unused parameters."*（同上）

### 1.6 新增一个 RHI 后端有多难

- **硬指标**：一个新后端要实现 `FDynamicRHI`（文档定义：*"The interface which is implemented by the dynamically bound RHI"*）、一个 `IRHICommandContext` 派生类（要覆盖约 60 个 `FRHICommand*` 对应的操作）、全套 `FRHI*` 资源类、以及默认静态状态。参考 [RHI 模块索引](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI)。
- **官方架构不是插件化的**：是"每平台/API 一个 `PlatformDynamicRHI.cpp` + 条件编译"。
- **历史证据**：Epic 与 NVIDIA 在 GDC 2014 做过整场 *"Bringing Unreal Engine 4 to OpenGL"* 的移植经验分享（[PDF](https://d29g4g2dyqv443.cloudfront.net/sites/default/files/akamai/gameworks%2Fevents%2Fgdc14%2FGDC_14_Bringing%20Unreal%20Engine%204%20to%20OpenGL.pdf)，检索结果可见，未逐页核对）。

---

## 2. 其他现代引擎 / RHI 层的设计经验

### 2.1 WebGPU：不变量前置 + 零屏障（这是最终决定，不是妥协）

- **不可变管线对象**：W3C 规范原文：*"Most of the state of a pipeline is defined by a `GPURenderPipeline` or a `GPUComputePipeline` object. The state not included in these pipeline objects is set during encoding."*（[WebGPU spec](https://www.w3.org/TR/webgpu/)）
- **显式 bind group**：`GPUBindGroupLayout` / `GPUBindGroup` / `GPUPipelineLayout` 三层，规范里专门有 "Bind Group Compatibility" 一节。显式 layout 的收益是可验证的：*"If any `@group` in the shaders doesn't have a matching entry in the pipeline layout... pipeline creation will fail with an error."* 而 `layout: "auto"` 生成的 layout *"can only be used with the pipeline that generated the layout"*（[toji.dev: Bind Groups](https://toji.dev/webgpu-best-practices/bind-groups)，作者 Brandon Jones）。
- **校验确实是"创建时"，但要分清**：多数 WebGPU 校验其实是**异步的 device-timeline 校验**——对象在 content timeline 上立即创建，失败则被标记 invalid（invalidity 是"传染性"的），调用变成 no-op。真正在创建期完成校验的是**管线**（bind group layout 不匹配 → `createRenderPipeline` 直接失败）和 **render bundle**；而 bundle 的校验之所以能前移，正是因为*"doing so allows the render bundle commands to be completely validated at creation time, which in turn allows the validation to be skipped when executing the bundle"*（[渲染错误模型](https://gpuweb.github.io/gpuweb/explainer/)、[toji.dev: Render Bundles](https://toji.dev/webgpu-best-practices/render-bundles)）。
- **同步：WebGPU 最终选择了「零屏障」**。这经历过一场真实争论。2017 年 Corentin Wallez 在 public-gpu 邮件列表里是**反对**纯隐式模型的：若 API 在每个 pass 边界自动插 transition，D3D12/Vulkan 驱动会把每次 buffer transition 变成一次 global memory barrier——*"While one global memory barrier would be enough, the code above produces N."*（[邮件列表原文](https://lists.w3.org/Archives/Public/public-gpu/2017Oct/0003.html)）同期 kvark 的对话体博文记录了各方立场：隐式屏障难以跟踪 layout/access、显式 render pass 声明 *"is a challenge"*（[low-level gpu web](https://kvark.github.io/web/gpu/2018/02/10/low-level-gpu-web.html)）。
  **但结论是反方向的。** kvark（WebGPU 规范编辑之一）后来写道：*"half of the members, including myself, were trying to get the low-level explicitness into it, like the pipeline barriers. But in the end, it didn't make sense to do."* 同一篇还指出这套 API *"appeared to be a mix of Metal with the binding model of Vulkan"*，而 Vulkan 的 `VkDescriptorPool` / swapchain *"were not layering well"*（[Vulkan alignment](https://kvark.github.io/3d/api/vulkan/2021/06/20/vulkan-alignment.html)）。
  → **修正后的结论**：WebGPU 的"好抽象"来自**把同步问题整体删除**（应用不可见、不可指定屏障），而非"把屏障暴露得更优雅"。它换来的是可移植性与可实现性，代价是放弃了 Vulkan 级的手工同步控制。

### 2.2 Flax：把"槽位"变成引擎的稳定 ABI，并且**不隐藏**同步

Flax 官方文档（[Graphics API](https://docs.flaxengine.com/manual/graphics/shaders/graphics-api.html)）：*"thin abstraction layer"*；*"GPU pipeline uses **slot-based binding model** which is explicit and has low-overhead characteristic"*；*"The binding slots are **global to all shader stages**"*；`GPUPipelineState` *"wrap[s] the whole graphics pipeline state into a single descriptor representation"*。后端：D3D11 / D3D12 / Vulkan / WebGPU / Null / 平台原生。

读头文件（`Source/Engine/Graphics/GPUContext.h`、`GPUDevice.h`、`GPUPipelineState.h`）可以看到两个关键细节：

- 绑定是**按整数槽位**、不是按名字：`BindSR(int32 slot, GPUResourceView*)` / `BindUA` / `BindCB` / `BindSampler` / `BindVB` / `BindIB`，状态用 `SetState(GPUPipelineState*)` 应用。
- **Flax 并不隐藏同步**：它有 `SetResourceState(GPUResource*, uint64 state, int32 subresource)`、`Transition(GPUResource*, GPUResourceAccess)`、`MemoryBarrier()`、`OverlapUA(bool)`。
- `GPUDevice` 是 sealed 单例，资源创建是纯虚后端工厂（`CreateTexture` / `CreateShader` / `CreatePipelineState` / …）+ 活资源跟踪 + `WaitForGPU()`。

**关键设计选择**：Flax 没有假装隐藏"槽位"或"状态过渡"，而是把它们定义成引擎的稳定接口——与 UE 试图用 static slot / unique slot 两套语义模拟不同后端绑定行为形成对比。

### 2.3 Diligent Engine：唯一把"变更频率"写进 API 的抽象层

Diligent 的绑定模型（[2016 设计文](http://diligentgraphics.com/2016/03/23/resource-binding-model-in-diligent-engine-2-0/)、[2017 设计文](http://diligentgraphics.com/2017/11/23/designing-a-modern-cross-platform-graphics-library/)）：

- 用 `ShaderResourceVariableDesc` 数组声明变量，并**按变更频率分三类**：**Static**（每个 PSO 设一次）/ **Mutable**（每个 `IShaderResourceBinding` 设一次，"per-material frequency"）/ **Dynamic**（可反复设）。这个分类**直接决定该描述符放进哪张 descriptor table**——这是我在所有对比引擎里唯一看到的、"变更频率"作为一等 API 属性的设计。
- `IPipelineState` 的动机写得很直接：*"One big Pipeline State Object (PSO) encompasses all required states… maps directly to Direct3D12/Vulkan, but is also beneficial for older APIs as it eliminates pipeline misconfiguration errors."*
- `ResourceBinding` → `PipelineResourceSignature`（[2.5 release note](http://diligentgraphics.com/2021/06/07/diligent-engine-2-5-is-out/)）：*"Pipeline resource signatures enable applications to define explicit shader resource layouts that allow sharing shader resource binding objects between different pipeline states."* 兼容规则：*"Two signatures are compatible if they contain identical resources and immutable samplers, defined in the same order disregarding their names."*
- 状态过渡是**显式且可选**的：`RESOURCE_STATE_TRANSITION_MODE_NONE / _TRANSITION / _VERIFY` + `IDeviceContext::TransitionResourceStates(Uint32 BarrierCount, StateTransitionDesc*)`，并给出完整的 Diligent ↔ D3D12 ↔ Vulkan 状态映射表；**自动模式的已知限制**是 per-whole-resource、全局共享、*"not thread safe"*（[Resource state management](http://diligentgraphics.com/2018/12/09/resource-state-management/)）。
- 定位声明：*"one monolithic pipeline state object vs numerous fine-grain states"*、*"Explicit control of resource state transitions"*、*"Efficient shader resource binding model… that takes advantage of descriptor tables in Direct3D12 and descriptor sets in Vulkan"*（[官网](https://diligentgraphics.com/diligent-engine/)）。

### 2.4 The-Forge：**没有**统一 RootSignature，也**没有** RenderGraph（含一条重要反例）

我在初稿里写"The-Forge 走 `RootSignature` + `RenderGraph` 一套"，**这是错的**。逐文件核对 `Common_3/Graphics/Interfaces/IGraphics.h` 后的实际情况（该文件 95KB 全文读取）：

- **RHI 层没有统一的 RootSignature 类型，也没有 `addRootSignature`。** root signature 是**创作侧**概念：`Common_3/Graphics/FSL/defaults.h` 里就是字面 D3D12 字符串（`DescriptorTable(SRV t0, CBV b0, UAV u0, numDescriptors = unbounded, space = N)` 等）。`IResourceLoader.h` 只暴露 `RootSignatureDesc { pGraphicsFileName; pComputeFileName; pStaticSamplers; }`；Vulkan 侧由它派生 `DescriptorSetLayoutDesc*[4]`。**Metal 完全没有 root signature**（`INIT_RS_DESC` 是 no-op），改走 `id<MTLArgumentEncoder>` + argument buffer（*"Buffers 0 to 3 are reserved for Argument buffers"*）。
- **没有 RenderGraph**。对 `Common_3/Graphics/RenderGraph/RenderGraph.h`、`Common_3/RenderGraph/RenderGraph.h`、`Common_3/Renderer/RenderGraph/RenderGraph.h`、`Common_3/Graphics/Interfaces/IRenderGraph.h` 四个路径查 `api.github.com` commits 均返回 `[]`（同法查 `IGraphics.h` 有结果，方法有效）。README 亦写明 *"This repository only holds the PC / DirectX 12 runtime."* 帧内同步靠手动 `cmdBindRenderTargets` + `cmdResourceBarrier(cmd, bufferBarriers, textureBarriers, rtBarriers)`。
- **没有 `gImageCount` / `NUM_BUFFERED_FRAMES`**（全文 0 命中）。真实机制是 per-app 的 `gDataBufferCount` 驱动 `GpuCmdRingDesc::mPoolCount`，`gFrameIndex = (gFrameIndex + 1) % gDataBufferCount`；单元测试里 `gDataBufferCount = 2`，注释是 *"one in flight and one being used on CPU"*。
- **确实存在且值得抄的部分**：`DescriptorSetDesc{mIndex, mMaxSets, mDescriptorCount, pDescriptors}`（每 API 各自实现体）、`PipelineCache{mDx: ID3D12PipelineLibrary*; mVk: VkPipelineCache}` 带 `getPipelineCacheData()` 与落盘、`Cmd` 64 字节对齐、`Common_3/Utilities/RingBuffer.h` 的 `GpuCmdRing`（pool + fence + semaphore 的环形结构）。

**这条反例很有价值**：The-Forge 是一个成熟的跨平台框架，却**既没有统一 root signature 抽象，也没有 render graph**。说明这两样都不是"跨平台引擎的必需品"——它们是**当上层渲染器复杂度达到某个阈值后**才划算的投资。

### 2.5 Godot 4 RenderingDevice：**官方承认抽象设计失误**，并且 render graph 已经落地

这是全部材料里最直接的一手批评。Godot 2024-02-16 的官方博文《Rendering an acyclic graph》（作者 Darío Banini / DarioSamo，W4 Games；[原文](https://godotengine.org/article/rendering-acyclic-graph/)）原文：

> *"Flaws introduced in the early stages of design can have long-term effects… This was very much the case with some of the key decisions taken for the RenderingDevice abstraction, **its coupling to Vulkan** and the negative results on the rest of the codebase."*

具体点名的机制问题：
- draw list 的 CONTINUE action *"doesn't actually exist in Vulkan"*，且 *"proved to be a maintenance nightmare"*；
- draw/compute 重叠标志的效果 *"essentially meant 'turn it on and hope for the best'"*；
- *"While RenderingDevice does not provide explicit access to barriers, a lot of methods would allow specifying a bit mask… probably **one of the most misused masks** in the existing rendering code as **its implementation wasn't even consistent in most methods**."*

结果是 4.3 落地的 **Acyclic Render Graph**（PR [#84976](https://github.com/godotengine/godot/pull/84976)），官方 PR 描述：*"RenderingDevice's complexity has been drastically reduced as it no longer needs to solve pipeline barriers or layout transitions… delegated to a new class called RenderingDeviceGraph"*，`vkCmdPipelineBarrier` 调用数下降 **60–80%**，RenderingDevice + Forward+ + Mobile 共删掉约 2500 行；代价是 *"Debugging is the weak point of this approach."* 从 [rendering_device.h](https://docs.godotengine.org/en/stable/classes/class_renderingdevice.html) 可以看到，`BarrierMask` / `barrier()` 等 API 如今已被移进 `#ifndef DISABLE_DEPRECATED`，显式 `initial_color_action` / `final_color_action` 形式已被移除。

其余三项仍在补的（[Godot Rendering Priorities: September 2024](https://godotengine.org/article/rendering-priorities-september-2024/)）：
- **`RenderingDeviceDriver` 重构**（[GH-83452](https://github.com/godotengine/godot/pull/83452)）：*"very important foundational work that has allowed us to simplify our rendering code and ease the future maintenance burden as we port to more rendering backends."* → 原 `RenderingDevice` 抽象层次不对，必须再切一层 Driver。
- **后台管线编译 + ubershader**（[GH-90400](https://github.com/godotengine/godot/pull/90400)）：*"instead of freezing and waiting for the pipeline to compile, we fallback on the ubershader and compile the specialized shader in the background."*
- **CompositorEffects API**：让用户 *"insert custom RenderingDevice commands in the middle of the render frame"*。

**渲染器层的重复**（4.3-stable tag 实测）：`servers/rendering/renderer_rd/` 下并存 `forward_clustered/` 与 `forward_mobile/` 两套平行目录，各自带 `render_forward_*.cpp`、`scene_shader_forward_*.{h,cpp}`；`drivers/gles3/` 是一整棵**完全不使用 RenderingDevice** 的平行实现。即"有了薄 RHI，上层仍然分裂成多份"。

**另一类批评（RID 工效学）**：[godot-proposals#11784](https://github.com/godotengine/godot-proposals/issues/11784)：*"The current interface for RenderingDevice uses RIDs, which make type checking impossible… many of the RIDs need to be manually freed using `rd.free_rid()`. This again can lead to memory leaks."* —— 这正是句柄化的代价，见下节。

**需要澄清的两点**：Godot 的 render graph **不是**社区 proposal（`godot-proposals` 里 `render graph` 标题检索 `total_count` 为 0），是引擎团队自己做的；且**没有** reduz 署名关于 RenderingDevice 复杂度的博文——那篇是 Darío Banini 写的。**未证实**：GDScript 层 `RenderingDevice.BARRIER_MASK_*` 的现行命名与 stable 版 `draw_list_begin` 签名（docs.godotengine.org 正文在本会话读不到）。

**综合结论**：Godot 的三条（RHI 之上加 render graph、PSO 编译另开线程、抽象层再切一刀）几乎是 UE 的翻版。**这说明它们不是 UE 特有的历史包袱，而是"薄 RHI + 手写 pass"范式的结构性后果。**

### 2.6 bgfx / sokol_gfx：句柄带世代号，且 bgfx 是"声明式"而非"立即式"

- **句柄设计（两个库独立收敛到同一方案）**。bgfx：`#define BGFX_HANDLE(_name) struct _name { uint16_t idx; }`，`kInvalidHandle = UINT16_MAX`（[bgfx.h](https://cdn.jsdelivr.net/gh/bkaradzic/bgfx/include/bgfx/bgfx.h)）。sokol_gfx：32 位 id = **16 位池索引 + 16 位 generation counter**，且包装成互不兼容的结构体类型，**传错类型是编译错误**（[sokol_gfx.h](https://cdn.jsdelivr.net/gh/floooh/sokol/sokol_gfx.h)）。→ 直接回答了 Godot 那条"RID 无法做类型检查 + 容易泄漏"的批评：**世代号解决悬垂，强类型句柄解决误用。**
- **bgfx 是声明式 API，不是立即式**：*"the user declares views, their render targets, clear parameters, and transforms up front, then submits draw calls in any order"*，随后按 64 位 sort key 做 radix sort 执行——*"the order in which draw calls are submitted does not necessarily match the order in which they are rendered."* 资源创建也是**延迟**的：句柄立即返回、可立刻用于 draw call，*"even though the GPU resource may not yet exist. The render thread will process the creation command before it processes any draw calls that reference the handle."*（[bgfx internals](https://bkaradzic.github.io/bgfx/internals.html)）
  → 这恰好是 UE RHIThread 想解决的问题的**另一种解法**：不引入显式命令列表 API，而是把"提交顺序 ≠ 执行顺序"变成语义的一部分。**注意**：*"bgfx 不暴露屏障"* 是我的推断（internals 页从未出现 "barrier"/"resource state transition"，头文件里也没有 barrier 命名调用），**不是文档声明——标注为 未证实**。
- **sokol_gfx 的"薄"是字面意义上的**：头文件里有一段 `sokol_gfx DOES NOT:` 清单——不做窗口/swapchain/device 创建、不做呈现、不做统一 shader 语言。绑定是**独立一次调用**：`sg_make_pipeline()` / `sg_apply_pipeline()` 之后填 `sg_bindings` 再 `sg_apply_bindings()`。**注意**：sokol 文档里的 "immutable" 指的是**buffer/image 内容**，不是管线对象——"不可变管线"是我的措辞，不是来源的措辞，已修正。

### 2.7 值得记住的机制名词（附一手链接）

- **descriptor indexing / bindless**：`VK_EXT_descriptor_indexing`，extension number 162，已提升进 Vulkan 1.2（[Vulkan 参考页](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_descriptor_indexing.html)、[指南](https://docs.vulkan.org/guide/latest/extensions/VK_EXT_descriptor_indexing.html)）；D3D12 对应 SM 6.6 的 `ResourceDescriptorHeap[uint]` / `SamplerDescriptorHeap[uint]` + `..._HEAP_DIRECTLY_INDEXED` 标志，需要 binding tier 3（[DirectX-Specs](https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_DynamicResources.html)）。
- **root signature vs descriptor set**：D3D12 root signature 的官方定义是 *"similar to an API function signature… determines the types of data the shaders should expect, but does not define the actual memory or data"*（[Microsoft](https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signatures-overview)）；Vulkan `VkPipelineLayout` 把 *"zero or more descriptor set layouts and zero or more push constant ranges"* 组合起来（[Vulkan 参考页](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineLayout.html)）。**注意**：我**没有**找到任何官方文档**断言**"D3D12 root signature ≡ Vulkan descriptor set"；这是一条工程常识式的对应关系，**不应归因于 Microsoft 或 Khronos**。
- **PSO 缓存 / pipeline library**：`ID3D12PipelineLibrary`（*"Manages a pipeline library, in particular loading and retrieving individual PSOs"*）+ `ID3D12Device1::CreatePipelineLibrary`（支持与否取决于 `D3D12_SHADER_CACHE_SUPPORT_LIBRARY`）。**两个页面都没有弃用声明**，不要声称已弃用。流式 PSO 创建是 **`ID3D12Device2::CreatePipelineState`**（`ID3D12Device1::CreatePipelineState` 不存在），配 `D3D12_PIPELINE_STATE_STREAM_DESC{SIZE_T SizeInBytes; void* pPipelineStateSubobjectStream;}`，且创建出的 PSO *"is immutable"*（[接口页](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nn-d3d12-id3d12pipelinelibrary)、[流式描述](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_pipeline_state_stream_desc)）。
- **transient / aliased memory**：D3D12 placed resource 是 *"the lightest weight resource objects available"*，*"An aliasing barrier must be issued between the usage of two resources that share the same physical memory, even if data inheritance is not desired"*，buffer 对齐粒度 64KB（[CreatePlacedResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createplacedresource)、[Memory Aliasing](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance)）；Vulkan 侧是 `VK_IMAGE_CREATE_ALIAS_BIT`（Vulkan 1.1）。
- **frame graph / render graph**：Frostbite 的 GDC 演讲（[GDC Vault](https://www.gdcvault.com/play/1024612/)；注意该 URL 的 slug 与实际 session 不符，请按数字 id 引用）。
- **frames in flight / N-buffering**：Vulkan-Tutorial 用 `MAX_FRAMES_IN_FLIGHT = 2` 并解释为什么不用 3（[章节](https://vulkan-tutorial.com/Drawing_a_triangle/Drawing/Frames_in_flight)）；vkguide 用 `FRAME_OVERLAP = 2` + `FrameData{ presentSemaphore, renderSemaphore, renderFence, commandPool, mainCommandBuffer }`（[double buffering](https://vkguide.dev/docs/chapter-4/double_buffering/)）。

---

## 3. 逐条对应：小型教学引擎（单人、C++17、Vulkan/D3D12）该怎么做

| UE 的问题 | 你的设计决策 |
|---|---|
| `FRHIResource` 全局延迟删除队列 | **不要做全局收尸队列。** 用 `Handle{uint32 index, uint32 generation}` 存进 `ResourcePool<T>`，删除只标记 generation++；真正的 `vkDestroy*` 放进 **per-frame-slot 的退役数组**，在第 `frameIndex` 的 fence 等到后统一销毁。理由：N-buffering 已经给了你"何时安全"的判据，不需要再造一个全局 MPMC 队列。 |
| 句柄易悬垂 / 易误用 / 易泄漏（Godot `RID` 的实测批评） | **句柄 = 16 位池索引 + 16 位 generation，并包装成互不兼容的强类型**（bgfx 与 sokol 独立收敛到同一方案）。传错资源类型必须是**编译错误**；任何句柄访问都要校验 generation，过期句柄触发断言而不是 UB。 |
| 资源创建必须回 render thread | **单线程录制。** 教学引擎完全不需要 RHIThread。如果你要练多线程，只做"多个 deferred secondary command buffer 并行录制"，绝不把资源创建塞进录制路径。 |
| Immediate vs Deferred 双形态 | **只有一个 `CommandBuffer` 概念**，包一层 `begin/end`。不要在 v1 引入 immediate 逃生舱——它是 UE 为了兼容旧代码才有的。 |
| PSO 绑定作废所有绑定 | **绑定反过来做：把 bind group/pipeline layout 固定，PSO 只换 shader 与固定功能状态。** 具体做法：约定 `set=0` 全局帧数据、`set=1` pass 数据、`set=2` 材质数据；per-draw 数据走 push constant / dynamic offset。这样换 PSO 不需要重绑 set 0/1。 |
| 静态槽位 vs 唯一槽位两套语义 | **只保留一套：显式 set + binding。** 用 `PipelineLayoutDesc` 作为唯一定义源，由它同时生成 Vulkan `VkPipelineLayout` 和 D3D12 root signature。不要在 RHI 里模拟"静态槽位"。若想更进一步，抄 Diligent 的 Static/Mutable/Dynamic 三分类——**把"变更频率"写进声明**，由它决定描述符归属哪张 table。 |
| `SHADER_PARAMETER_STRUCT` + 反射遍历 | **用"显式句柄绑定"替代宏反射。** 绑定 API 收 `(set, binding, ResourceHandle)` 或 `(set, binding, offset, size)`，不做运行时 struct 遍历。理由：反射遍历是 UE 为了支持热重载与跨平台 permutation 才付的税，你没有这个需求。 |
| 屏障散落在各处 | **v1 用"每个 pass 显式声明读写"，v2 再上 render graph。** 参考 vkguide 的 `Pass::ReadsImage/WritesImage` + `BarrierMerger` 模式：先把所有 barrier 汇总成一次 `vkCmdPipelineBarrier`，这一步就能拿到大部分收益。Godot 实测这一层能砍掉 60–80% 的 `vkCmdPipelineBarrier` 调用。 |
| `#if PLATFORM_` 泄漏 | **能力查询全部走数据结构，不走宏。** 定义 `struct DeviceCaps { bool bindless; bool timelineSemaphore; uint32 maxDescriptorSets; ... }`，运行时填充；渲染器代码只读 `caps.xxx`。唯一允许 `#if` 的地方是 `rhi/vulkan/*.cpp` 与 `rhi/d3d12/*.cpp` 的**编译单元边界**。 |
| PSO 数量爆炸 | **把 PSO 数量当成一等 KPI 来管。** 目标：整帧 PSO 数量控制在两位数。手段：固定 vertex layout、合并 render state、用 specialization constant / root constant 代替 shader 变体。写个 `--dump-psos` 输出所有创建过的 PSO。 |
| 新增后端的成本 | **先只做 Vulkan，但把所有 `Vk*` 类型挡在 `rhi/` 目录内。** 抽象接口的返回类型只能是你的 `Handle`、`Desc` 结构体、`CommandBuffer&`。一旦某个 `VkImageView` 泄漏到上层，第二后端就要重写上层。注意 The-Forge 的反例：**它没有统一 root signature 抽象也活得好好的**，所以不要为了"跨平台"提前造抽象。 |
| RDG 的必要性 | **v1 不要 RDG。** 先写 5 个 pass 的 forward renderer；当你发现"手写 barrier 开始出错"时（vkguide 作者的判断：3–4 个 pass 时就已经 annoying），再引入。引入时只做**线性执行 + 自动 barrier**，不做 pass 重排、不做内存别名。 |

---

## 4. 学习顺序与里程碑

两个主流教程的实际排序（[vkguide 目录](https://vkguide.dev/docs/new_vkguide/chapter_0)、[Vulkan Tutorial 目录](https://vulkan-tutorial.com/Drawing_a_triangle/Drawing/Frames_in_flight)）差异不大：

- **vkguide**：0 项目 → 1 初始化+render loop → 2 用 compute 出图 → 3 graphics pipeline + mesh → 4 textures + **descriptor 抽象** + **engine architecture** → 5 glTF → extra 章：thin descriptor abstraction → GPU driven → **framegraph**。
- **Vulkan-Tutorial**：instance → physical device → logical device → swapchain → pipeline → command buffers → **frames in flight** → vertex buffer → uniform buffer + descriptor set → texture → depth → model → mipmap → MSAA → compute。

两者的共识很明确：**先出图 → 再 N-buffering → 再资源/描述符 → 最后才是抽象层。**

### 对"RHI / render graph / PSO 谁先"的回答

1. **PSO 与 shader 参数系统最先**。这是你每天要手写的东西；先痛过才知道哪些该抽、哪些不该抽。实践上：先手写 `VkGraphicsPipelineCreateInfo`，第 3 个 pipeline 时自然会想抽 `PipelineDesc`。
2. **Frames in flight 第二**（Vulkan-Tutorial 把它放在第 16 章，早于 vertex buffer 之后的所有资源章节）。因为它决定**资源所有权与生命周期模型**，晚做要重构全局。`MAX_FRAMES_IN_FLIGHT = 2` 的理由官方也给了：*"We choose the number 2 because we don't want the CPU to get too far ahead of the GPU... With 3 or more frames in flight, the CPU could get ahead of the GPU, adding frames of latency."*
3. **薄 RHI 第三，而且只在你有第二个后端时才真正需要**。单 Vulkan 时所谓的 RHI 只是"句柄 + Desc 结构体"的包装，不要提前引入后端多态虚函数。Godot 的教训在这里很值钱：它的 RD 层是被迫再切一刀成 `RenderingDeviceDriver` 的。
4. **Render graph 最后**。它的价值随 pass 数量增长，且需要稳定的 pass 描述能力作为输入。UE 的 RDG、Godot 的 Acyclic Render Graph 都不是 v1 就有的；The-Forge 到 master 都**没有** render graph——直接证明它不是跨平台引擎的必需品。

**一条独立的设计岔路（值得知道但不建议走）**：bgfx 走的是"声明式"路线——你前置声明 view / render target / 清屏参数，然后**任意顺序**提交 draw call，由库按 64 位 sort key 做 radix sort 后执行，且资源创建命令延迟到 render thread 处理（*"the order in which draw calls are submitted does not necessarily match the order in which they are rendered"*）。这用"提交顺序 ≠ 执行顺序"这一个语义，同时解决了 RHIThread 想解决的问题和状态排序问题。但它要求上层放弃对执行顺序的显式控制，对教学引擎反而是**降低**理解度的。**建议：走立即式，把顺序留在自己手里。**

**建议里程碑**（每步可运行、可截图）：
1. Triangle + swapchain + `MAX_FRAMES_IN_FLIGHT=2` + 正确 semaphore/fence。
2. `Buffer` / `Texture` 句柄池 + staging 上传 + 推迟销毁。
3. `PipelineDesc` + `PipelineLayoutDesc` + 固定 set 规划（set 0 帧 / set 1 pass / set 2 材质）。
4. 3D mesh + depth + camera（扁平 `RenderObject` / `MaterialInstance` 结构，参考 vkguide）。
5. glTF 加载 + 材质系统（PSO 数量控制在两位数）。
6. `BarrierMerger` + 显式 pass 读写声明 → 过渡到线性 render graph。
7. compute pass（SSAO / bloom）→ 验证 graph 的自动 barrier。
8. （可选）第二后端 D3D12，反向验证抽象边界是否干净。

**参考项目结构**：Godot 的 `servers/rendering/rendering_device_driver.h`（"抽象该切在哪一刀"）与 The-Forge 的 `Common_3/Graphics/Interfaces/IGraphics.h`（`DescriptorSet`/`PipelineCache`/`GpuCmdRing` 的跨 API 实现体写法）是两个成熟范例。但**不要抄 The-Forge 的 root signature 那部分**——它没有统一抽象，D3D12 走 FSL 字符串、Vulkan 派生 descriptor set layout、Metal 走 argument buffer，是三条互不相干的路径（[The-Forge](https://github.com/ConfettiFX/The-Forge)、[Godot RenderingDevice 文档](https://docs.godotengine.org/en/stable/classes/class_renderingdevice.html)）。

---

## 5. 可直接落地的设计建议清单

1. **资源用强类型泛型句柄 `Handle<T>{uint32 id}`，不用引用计数指针。** `id` = 16 位池索引 + 16 位 generation；`TextureHandle` 与 `BufferHandle` 互不兼容（传错即编译错误），过期 generation 触发断言而非 UB。理由有两条：`AddRef/Release` 只解决"谁还持有"，不解决"GPU 是否还在用"（后者只有 frame fence 能给答案）；而裸整数 RID 正是 Godot 被诟病的"无法类型检查 + 手工 free 导致泄漏"的根源。bgfx 与 sokol 独立收敛到这个方案。
2. **删除走 per-frame-slot 退役数组，不建全局队列。** 第 N 帧的删除请求，在第 `N + FRAMES_IN_FLIGHT` 帧的 fence 通过后执行。
3. **只有一个 `CommandBuffer` 类型。** 不引入 immediate/deferred 二分；需要并行录制时并行开多个 secondary。
4. **资源创建与命令录制严格分离**：`Device::Create*()` 只允许在主线程的"上传/资源阶段"调用；`CommandBuffer` 里禁止出现任何 `Create`。
5. **绑定布局用单一 `PipelineLayoutDesc` 作为真源**，由它派生出 Vulkan `VkPipelineLayout` 与 D3D12 root signature，杜绝"两套槽位语义"。
6. **固定 descriptor set 分区**：set 0 = 每帧全局（相机/光照/时间），set 1 = 每 pass，set 2 = 每材质，set 3 = bindless 数组；push constant 只放 per-draw 数据（`mat4` + 索引）。这样换 PSO 不触发 set 0/1 重绑。
7. **禁止在头文件暴露任何 `Vk*` / `ID3D12*` 类型。** 后端类型只能出现在 `rhi/<backend>/` 目录的 `.cpp` 与私有头里；抽象层只暴露 handle、desc 结构体和枚举。
8. **能力查询走 `DeviceCaps` 结构体，不走 `#if`。** 渲染器上层只读 `caps.bindless`、`caps.maxDescriptorSets`、`caps.timestampQuery`。
9. **把 PSO 数量当 KPI。** 加一个启动参数 `--dump-psos` 打印所有已创建 PSO 的 hash、创建耗时与首个使用帧；数量超过三位数就要开始合并变体。
10. **PSO 预编译 + 落盘缓存从第一天就做**（哪怕只是把 `VkPipelineCache` blob 存文件）。Godot 的 ubershader 方案（[GH-90400](https://github.com/godotengine/godot/pull/90400)）证明"运行期新 PSO"是卡顿主因。
11. **屏障先合并再加图。** v1 用 `BarrierMerger`（`fixed_vector<VkImageMemoryBarrier2>` + 一次 `vkCmdPipelineBarrier`），v2 才引入 render graph 自动插入。Godot 实测自动 DAG 后 `vkCmdPipelineBarrier` 调用数下降 60–80%。
12. **Render graph v1 只做线性执行 + 自动屏障，不做 pass 重排、不做内存别名。** vkguide 的做法就是如此，且已足够消除绝大多数错误。
13. **Transient 资源的内存别名放到最后做**，并且一旦启用就必须假设所有资源内容为垃圾（UE 文档原话：*"Prior art contents will be garbage"*）；D3D12 上记得 aliasing barrier 是**强制**的。
14. **N-buffering 全局化**：命令缓冲、同步原语、每帧 uniform ring buffer、退役数组、descriptor pool 全部按 `FRAMES_IN_FLIGHT` 分槽。任何"每帧被写"的资源都必须分槽，否则一定出同步 bug。
15. **建立"每 pass 显式声明读/写"的纪律**：`pass.ReadsImage(name, layout)` / `pass.WritesImage(name)`。这是通往 render graph 的最低成本路径，也是 vkguide 采用的 API 形态。

---

### 来源速查

Epic 官方：[FRHIResource](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI/FRHIResource) · [RHI 模块索引](https://dev.epicgames.com/documentation/en-us/unreal-engine/API/Runtime/RHI) · [Parallel Rendering Overview](https://dev.epicgames.com/documentation/en-us/unreal-engine/parallel-rendering-overview-for-unreal-engine) · [Render Dependency Graph](https://dev.epicgames.com/documentation/en-us/unreal-engine/render-dependency-graph-in-unreal-engine) · [FRHITransitionInfo](https://dev.epicgames.com/documentation/unreal-engine/API/Runtime/RHI/FRHITransitionInfo/__ctor)
社区/工程实证：[Gather Deleted Resources 论坛帖](https://forums.unrealengine.com/t/render-thread-gathering-deleted-resources/2718044) · [UE4 RHI与条件式编译](https://www.shuzhiduo.com/A/qVdelwr15P/) · [GDC14 Bringing UE4 to OpenGL](https://d29g4g2dyqv443.cloudfront.net/sites/default/files/akamai/gameworks%2Fevents%2Fgdc14%2FGDC_14_Bringing%20Unreal%20Engine%204%20to%20OpenGL.pdf)
WebGPU：[W3C Spec](https://www.w3.org/TR/webgpu/) · [explainer（错误模型）](https://gpuweb.github.io/gpuweb/explainer/) · [toji.dev Bind Groups](https://toji.dev/webgpu-best-practices/bind-groups) · [toji.dev Render Bundles](https://toji.dev/webgpu-best-practices/render-bundles) · [Wallez 2017 同步论证](https://lists.w3.org/Archives/Public/public-gpu/2017Oct/0003.html) · [kvark 2018 对话](https://kvark.github.io/web/gpu/2018/02/10/low-level-gpu-web.html) · [kvark 2021 为何不做屏障](https://kvark.github.io/3d/api/vulkan/2021/06/20/vulkan-alignment.html)
Diligent：[官网](https://diligentgraphics.com/diligent-engine/) · [2017 PSO 设计](http://diligentgraphics.com/2017/11/23/designing-a-modern-cross-platform-graphics-library/) · [2016 绑定模型](http://diligentgraphics.com/2016/03/23/resource-binding-model-in-diligent-engine-2-0/) · [状态管理](http://diligentgraphics.com/2018/12/09/resource-state-management/) · [2.5 pipeline resource signature](http://diligentgraphics.com/2021/06/07/diligent-engine-2-5-is-out/)
Godot：[Acyclic Render Graph 官方博文](https://godotengine.org/article/rendering-acyclic-graph/) · [渲染优先级报告](https://godotengine.org/article/rendering-priorities-september-2024/) · [RenderingDeviceDriver PR](https://github.com/godotengine/godot/pull/83452) · [Render Graph PR](https://github.com/godotengine/godot/pull/84976) · [ubershader PR](https://github.com/godotengine/godot/pull/90400) · [RID 工效学提案](https://github.com/godotengine/godot-proposals/issues/11784)
其他引擎：[Flax Graphics API](https://docs.flaxengine.com/manual/graphics/shaders/graphics-api.html) · [The-Forge](https://github.com/ConfettiFX/The-Forge) · [bgfx.h](https://cdn.jsdelivr.net/gh/bkaradzic/bgfx/include/bgfx/bgfx.h) · [bgfx internals](https://bkaradzic.github.io/bgfx/internals.html) · [sokol_gfx.h](https://cdn.jsdelivr.net/gh/floooh/sokol/sokol_gfx.h)
机制：[VK_EXT_descriptor_indexing](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_descriptor_indexing.html) · [SM 6.6 Dynamic Resources](https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_DynamicResources.html) · [D3D12 Root Signatures](https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signatures-overview) · [VkPipelineLayout](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineLayout.html) · [ID3D12PipelineLibrary](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nn-d3d12-id3d12pipelinelibrary) · [D3D12 流式 PSO](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_pipeline_state_stream_desc) · [CreatePlacedResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createplacedresource) · [Memory Aliasing](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance)
教程：[vkguide Engine Architecture](https://vkguide.dev/docs/new_chapter_4/engine_arch/) · [vkguide Framegraph](https://vkguide.dev/docs/ascendant/ascendant_light/) · [vkguide double buffering](https://vkguide.dev/docs/chapter-4/double_buffering/) · [Vulkan Tutorial: Frames in flight](https://vulkan-tutorial.com/Drawing_a_triangle/Drawing/Frames_in_flight) · [Frostbite FrameGraph (GDC)](https://www.gdcvault.com/play/1024612/)

### 修正记录（v2）

初稿有三处premise错误，已在本版更正，均应视为**反例而非论据**：
1. **The-Forge**：初稿称其有统一 `RootSignature` + `RenderGraph` + `gImageCount` 默认 N-buffering。逐文件核对后**三项均不成立**（详见 2.4）。
2. **sokol_gfx**：初稿称 `sg_pipeline` 是"不可变重对象"。sokol 文档中的 "immutable" 指 buffer/image **内容**，不指管线对象。
3. **WebGPU 同步**：初稿称"WebGPU 把屏障暴露在更粗的粒度上"。实际最终设计是**完全不暴露屏障**；2017 年那封邮件是争论过程中的一方意见，不是结论（详见 2.1）。
4. `ID3D12Device1::CreatePipelineState` **不存在**（流式 PSO 创建是 `ID3D12Device2::CreatePipelineState`）；D3D12 pipeline library **没有**弃用声明。
