# Daedalus(Daedalus) 渲染管线架构设计

> 配套文档：[ue-rhi-critique-and-mini-engine-design.md](./ue-rhi-critique-and-mini-engine-design.md)（UE RHI 批判 + 现代 RHI 层经验，含一手引用）
> 本文于 2026-09 从仓库根移入 `docs/`，与其余设计文档归位。**文件名未变** ——
> 代码注释与其余文档里按文件名指代本文的地方（共 5 处）因此不需要同步修改。
> 本文只回答一件事：**Daedalus 的渲染层该怎么切、按什么顺序切、每刀切下去能学到什么。**

---

## 0. 核心设计策略：让「抽象」被需求倒逼出来

调研报告第 4 节给出了一条与直觉相反、但被 Godot 4 和 vkguide 双重印证的结论：

> **薄 RHI 只在你有第二个后端时才真正需要。单后端时，所谓的 RHI 只是「句柄 + Desc 结构体」的包装，不要提前引入后端多态虚函数。**

你把目标定成「D3D12 先行，但抽象按双后端设计」。这个选择本身是对的，但它埋了一个真实矛盾，必须显式处理，否则会退化成 UE 式的过度设计：

| 做法 | 后果 |
|---|---|
| 只做 D3D12，接口不设防，`ID3D12*` 到处漏 | 上 Vulkan 时渲染层全部重写。**这是新手最常见、代价最大的一种失败。** |
| 一上来就写 `IRHIDevice` 虚接口 + 双后端空实现 | 在只有 1 个后端时，抽象边界全靠**猜**。你会抽象错，而且因为无法证伪，错误会一路累积到上层。 |
| **（本项目采用）先定不变式 + 唯一的抽象缝，只实现一个后端** | 抽象边界由「哪些东西绝不能泄漏到上层」这个**可检验的规则**决定，而不是靠虚函数个数决定。 |

具体到三刀：

1. **第一刀（硬性，第一天就执行）：backend 类型零泄漏。** 规则可机械检验——`render/` 目录下除 `rhi/d3d12/` 与 `rhi/vulkan/` 之外，任何文件不得出现 `ID3D12` / `D3D12_` / `Vk` / `VK_` 前缀标识符，且不得 include 任何后端头文件。这条规则不依赖你猜得准不准，写个 grep 就能查。
2. **第二刀（硬性）：接口只暴露不属于任何后端的语言。** 句柄是 `{index, generation}` 整数对，描述是纯 POD 结构体，枚举是我们自己定义的、语义与后端无关的值。
3. **第三刀（推迟）：虚函数与后端注册。** 采用「单后端直连 + 工厂函数返回 `Device*` 基类指针」。上层通过基类调用，**多态在 `Device` 这一层就结束了**，不往下传染成 `IRHIBuffer` / `IRHITexture` 一族。等 Vulkan 后端真的进来时，再决定是否需要更细的虚接口——那时你手里有证据，不是猜测。

**换句话说：抽象边界现在定死，抽象机制（虚接口数量）最后再定。** 这是本设计区别于 UE 的地方——UE 是机制先行（60 个 `FRHICommand*` + 全套 `FRHI*` 资源类），结果绑定模型这类真正重要的事反而漏了。

---

## 1. 分层与职责边界

```
┌─────────────────────────────────────────────────────────────┐
│  app / test          实验与 demo 程序，唯一会写 main 的地方      │
│                      例：rhi_triangle · rhi_cube · pbr_demo    │
├─────────────────────────────────────────────────────────────┤
│  renderer            渲染器：帧结构、pass 组织、材质、相机        │
│  （M5+ 才开始写）     只依赖 rhi.hpp，永远不知道后端是谁           │
├─────────────────────────────────────────────────────────────┤
│  rhi                 公共接口层（backend-agnostic）             │
│  ├─ rhi.hpp          唯一被上层 include 的头                    │
│  ├─ types.hpp        Handle / 枚举 / DeviceCaps                │
│  ├─ descriptors.hpp  BufferDesc / TextureDesc / PipelineDesc…  │
│  ├─ device.hpp       Device 抽象 + 资源创建 + 帧生命周期          │
│  ├─ command_list.hpp 录制接口（只有录制，没有创建）               │
│  └─ rhi.cpp          后端注册表与后端选择                        │
├─────────────────────────────────────────────────────────────┤
│  rhi/d3d12           D3D12 后端实现（私有头 + .cpp）             │
│  rhi/vulkan          Vulkan 后端实现（M5 后新增）                │
│                      这两个目录是唯一允许出现 ID3D12*/Vk* 的地方 │
└─────────────────────────────────────────────────────────────┘
```

### 相对当前代码的目录重构

现状问题：`render/` 下同时躺着 `device.hpp`（空壳）、`render_pipeline.hpp`（空壳）、`render_system.hpp`（空壳）、`rhi.hpp`（只有两个纯虚函数的半成品），以及一个编译不过的 `rhi/vulkan/`。**职责边界完全不存在**，而这正是要先修的东西。

```
engine/source/runtime/render/
├── rhi/
│   ├── rhi.hpp                 # 上层唯一入口（聚合 include）
│   ├── types.hpp               # Handle 家族、枚举、DeviceCaps
│   ├── descriptors.hpp         # 所有 Desc 结构体（纯 POD）
│   ├── device.hpp              # Device 抽象 + Create*/Destroy*
│   ├── command_list.hpp        # CommandList 录制接口
│   ├── rhi.cpp                 # 后端注册与创建
│   ├── d3d12/
│   │   ├── d3d12_device.hpp/.cpp        # 唯一允许 include <d3d12.h> 的地方
│   │   ├── d3d12_command_list.hpp/.cpp
│   │   ├── d3d12_swapchain.hpp/.cpp
│   │   ├── d3d12_descriptor_allocator.hpp/.cpp
│   │   └── d3d12_pso_cache.hpp/.cpp
│   └── (vulkan/  ← M5 之后新增；现有半成品删除)
├── renderer/                   # M5 之后才开始填充
│   ├── renderer.hpp/.cpp
│   ├── render_object.hpp
│   └── passes/
└── README.md                   # 本层的依赖规则（新人/未来的你最先读这个）
```

**要删除的现存文件**：`rhi.hpp`（旧内容）、`rhi.cpp`（空）、`device.hpp`/`device.cpp`（空壳）、`render_pipeline.hpp`/`render_pipeline.cpp`（空壳）、`render_system.hpp`/`render_system.cpp`（空壳）、`rhi/dx12/dx12_rhi.*`（1 行 `#pragma once`）、`rhi/vulkan/vulkan_rhi.*`（编译不过的半成品）。
全部内容已进 git 历史，随时可回查——**删掉它们的成本是零，留着它们的成本是每次都要判断"这个文件算哪一层"。**

---

## 2. 关键设计决策（每条都对应 UE 的一个具体缺陷）

### 决策 1：资源用 `Handle{index, generation}`，不用引用计数指针

**UE 的问题**：`FRHIResource` 用 `AddRef/Release`，但 `Release()` 归零**不等于对象销毁**，只是把指针塞进全局延迟删除队列，由 render thread 每帧批量收割。Epic 官方 API 文档原文承认析构是 protected：*"RHI resources should only be destructed via the deletion queue."* 代价是可测量的：Epic 论坛有完整案例显示 `GatherResourcesToDelete` **每帧 >5ms**，热点在 `AllocatorType::Free`。

**Daedalus 的做法**：

```cpp
// types.hpp
template <typename Tag>
struct Handle {
    uint32_t index      { kInvalidIndex };   // kInvalidIndex = 0xFFFFFFFF
    uint32_t generation { 0 };               // 递增，用于检测悬垂句柄

    constexpr bool IsValid()   const { return index != kInvalidIndex; }
    constexpr bool operator==(const Handle& o) const { return index == o.index && generation == o.generation; }
};

using BufferHandle        = Handle<struct BufferTag>;
using TextureHandle       = Handle<struct TextureTag>;
using TextureViewHandle   = Handle<struct TextureViewTag>;
using SamplerHandle       = Handle<struct SamplerTag>;
using ShaderHandle        = Handle<struct ShaderTag>;
using PipelineHandle      = Handle<struct PipelineTag>;         // PSO
using PipelineLayoutHandle= Handle<struct PipelineLayoutTag>;   // = D3D12 root signature
using BindGroupHandle     = Handle<struct BindGroupTag>;        // = D3D12 descriptor table 的实际绑定
using SwapChainHandle     = Handle<struct SwapChainTag>;
using FenceHandle         = Handle<struct FenceTag>;
```

为什么这是更好的设计，而不只是「换个写法」：

- **引用计数解决的伪问题是「谁还持有」，真正的问题是「GPU 是否还在用」。** 后者只有帧 fence 能回答。用 AddRef/Release 去回答前一个问题，只会误导你以为生命周期安全了，然后不得不补一套 lifetime extension 机制（UE 就有 `bAllowExtendLifetime` + 两级队列）——那是纯粹为弥补抽象缝隙而生的概念。
- **句柄 + generation 让悬垂引用可检测。** 访问时校验 `generation`，不匹配就断言失败，而不是像裸指针/引用计数那样静默访问已释放内存。
- **类型安全**：`Handle<Tag>` 是不同的类型，把 `TextureHandle` 传给要 `BufferHandle` 的 API 直接编译失败。UE 的 `FRHIBuffer*` 和 `FRHITexture*` 都能隐式转成 `FRHIResource*`，这类错误要到运行期才发现。

### 决策 2：删除走 per-frame-slot 退役数组，不建全局收尸队列

```cpp
// Device 内部（实现细节，不进公共接口）
// 「第 N 帧提交的删除请求，在第 N + FRAMES_IN_FLIGHT 帧的 fence 通过后执行」
std::array<std::vector<std::function<void()>>, kFramesInFlight> m_retire_queue;
```

`FRAMES_IN_FLIGHT = 2` 的理由是官方的：*"We choose the number 2 because we don't want the CPU to get too far ahead of the GPU... With 3 or more frames in flight, the CPU could get ahead of the GPU, adding frames of latency."*

**N-buffering 的判据本身就是「何时安全」。** 有了它，全局 MPMC 队列是多余的一层间接。这也直接消灭了 5ms 热点的成因。

### 决策 3：只有一个 `CommandList` 类型，没有 immediate/deferred 二分

**UE 的问题**：`FRHICommandListBase`（数据载体）/ `FRHICommandList`（可并行录制的 deferred）/ `FRHICommandListImmediate`（逃生舱）三分，加上 `r.rhithread.enable`、`r.rhicmdbypass`、`r.rhicmdusedeferredcontexts` 等一串降级开关。文档自己警告：*"Avoid using `FRHICommandListImmediate` unless strictly necessary, as it disqualifies the pass from executing in parallel."*

**Daedalus 的做法**：一个 `CommandList`，包一层 `Begin()/End()`。**资源创建方法只存在于 `Device` 上，`CommandList` 上一个都没有**——用类型系统强制执行「创建与录制分离」，而不是靠文档纪律。

这个约束恰恰是 UE「资源必须回 render thread」的根因：在「先记录后翻译」的模型里，凡是**有返回值**、又**直接触碰驱动对象表**的操作都无处安放。我们干脆让这类操作在类型上就不可能出现在录制路径里。

### 决策 4：PSO 与绑定布局**分离**，且换 PSO 不作废绑定

这条是本设计里**信息量最大**的一条，直接来自 UE 最尖锐的缺陷。

**UE 的问题**（RDG 官方文档原文）：

> *"Binding a pipeline state on the command list **invalidates all shader bindings**. You are required to bind all shader parameters after setting the PSO."*

这在 D3D12/Vulkan 上等于放弃描述符复用，退化成「每次换 PSO 重设全部描述符」。UE 的补救是发明 `IMPLEMENT_STATIC_UNIFORM_BUFFER_SLOT` / `SetStaticUniformBuffers` 这套**后门槽位**，原因是它的 mesh draw command 缓存粒度（pass 级）与 PSO 绑定粒度对不上。

**Daedalus 的做法**：把绑定模型固定成 **4 个按更新频率分区的集合**，并让 `PipelineLayout`（= D3D12 root signature）成为绑定的唯一真源：

| Set | 更新频率 | 内容 | 换 PSO 时是否重绑 |
|---|---|---|---|
| 0 | 每帧 | 相机矩阵、时间、光照、全局参数 | 否 |
| 1 | 每 pass | pass 专属常量、渲染目标相关数据 | 否 |
| 2 | 每材质 | 材质常量、纹理、采样器 | 否（除非换材质） |
| 3 | bindless | 大数组（M6+ 才启用） | 否 |

每 draw 变化的数据（如 `mat4 world` + 材质索引）走 **push constant / root constant**，它是命令列表状态，与描述符表正交。

**关键：`PipelineHandle`（PSO）和 `PipelineLayoutHandle`（root signature / pipeline layout）是两个独立对象。** D3D12 里 root signature 是 PSO 的一部分，很容易顺手绑在一起——**不要这样做**。分离之后，「换 PSO 不作废 set 0/1/2」在架构上就是自然结果，而不是需要刻意维护的性质。

### 决策 5：`PipelineLayoutDesc` 是唯一真源，同时驱动 D3D12 root signature 与 Vulkan descriptor set layout

这就是调研报告里**「单后端时 RHI 只是句柄+Desc 包装」这个判断的具体落点**。

`PipelineLayoutDesc` 用 **set + binding** 这一套语言描述绑定，因为它是 Vulkan 的原生语言、也是 WebGPU `GPUBindGroupLayout` 的语言（调查显示 WebGPU 因「创建期全量校验 + 不可变 bind group」被公认为抽象良好）。D3D12 侧由后端负责把它翻译成 root signature 的 **descriptor table + register space**：

| 抽象层语言 | D3D12 映射 | Vulkan 映射 |
|---|---|---|
| `set = N` | `register space = N` | `descriptor set = N` |
| `binding = M` | `register = M` | `binding = M` |
| `PushConstantRange` | root constants（`b32` 寄存器） | push constant range |

**这里就是本项目的核心教学点**：D3D12 没有 descriptor set 的对应概念，只有 root signature 的扁平参数表 + register space。**这个映射本身、以及它在哪里会失败，是你真正要学到的东西。** Vulkan 后端进来后，这个 `Desc` 结构体能否不修改地同时喂给两边，就是抽象是否成功的判据。

### 决策 6：同步用显式 transition + timeline fence

调研报告 v2 更正了一件我原本会写错的事，值得单独强调：

> **WebGPU 最终设计是「完全不向应用暴露屏障」。** 规范编辑之一 kvark 的原话是：*"half of the members, including myself, were trying to get the low-level explicitness into it, like the pipeline barriers. But in the end, it didn't make sense to do."*
> 我原先引用的 Wallez 2017 邮件列表论证是**争论过程**，不是结论 —— 结论是 WebGPU 选择了不暴露屏障。

所以「WebGPU 抽象得好」不能拿来当作「应该隐藏屏障」的论据。真正支撑显式路线的是另外两条证据：

**证据一：Godot 官方对自己 RenderingDevice 的一手批评**（2024-02-16 官方博文《Rendering an acyclic graph》，作者 Darío Banini）：

> *"Flaws introduced in the early stages of design can have long-term effects… This was very much the case with some of the key decisions taken for the RenderingDevice abstraction, **its coupling to Vulkan** and the negative results on the rest of the codebase."*

点名批评的两处：draw list 的 CONTINUE action *"doesn't actually exist in Vulkan"* 且 *"proved to be a maintenance nightmare"*；`BarrierMask` 是 *"one of the most misused masks… its implementation wasn't even consistent in most methods"*。**这是引擎作者事后对自己抽象层的评价，比任何外部评论都可靠。**

结果是 Godot 4.3 落地 Acyclic Render Graph，`vkCmdPipelineBarrier` 调用数**下降 60–80%**，三个模块共删约 2500 行。**注意它删除的是「手写 barrier 的代码」，不是「显式状态」这个模型本身** —— BarrierMask 的问题在于它把 Vulkan 的位掩码直接暴露给上层，而不是「暴露了状态转换」这件事本身。

**证据二：Flax 并不隐藏同步。** 它的 `GPUContext` 里有 `SetResourceState` / `Transition` / `MemoryBarrier` / `OverlapUA`。所谓「thin abstraction」指的是**不隐藏槽位**，不是不管同步。

**Daedalus 的做法**：显式路线，但**暴露的是语义状态而不是后端的位掩码**——这正是 Godot 踩过的坑。

```cpp
// command_list.hpp —— 显式，粒度是「整个资源」而不是「子资源」
// before/after 是 RHI::ResourceState 枚举，不是 D3D12/Vulkan 的位掩码
virtual void Transition(TextureHandle texture, ResourceState before, ResourceState after) = 0;
virtual void Transition(BufferHandle  buffer,  ResourceState before, ResourceState after) = 0;
```

后端映射：D3D12 侧 `ResourceState` 到 `D3D12_RESOURCE_STATES` 是 1:1（见 `d3d12_command_list.cpp` 里的翻译表）；Vulkan 侧要展开成 stage + access mask 两组值。

> **这里有个值得记住的不对称**：同一张 `ResourceState` 表，在 D3D12 上是 1:1 映射，在 Vulkan 上要展开成两组。**这个不对称正是设计文档决策 5 所说的「抽象边界证伪点」的具体形态** —— 到 M5 你会亲眼看到它。

**v1 不引入 render graph。** vkguide 作者的判断是「3–4 个 pass 时手写 barrier 已经开始烦人」。Godot 的 60–80% 下降是在 4.3（即引擎成熟之后）才拿到的。所以路线是：先让手写 barrier 痛起来（M4），再上 `BarrierMerger`（M5），最后才是线性 render graph（M7）。**先痛后抽。**

### 决策 6b：把「数据变更频率」提升为 API 的一等概念

这是 v2 报告里新增、也是本次设计要吸收的最好一条：**Diligent Engine 是少数把「变更频率」写进 API 的抽象层**。

它的 `ShaderResourceVariableDesc` 分三档：

| Diligent 分类 | 语义 | 决定什么 |
|---|---|---|
| `Static` | 每 PSO 一次 | 进哪张 descriptor table、能否跨 PSO 复用 |
| `Mutable` | 每 SRB（shader resource binding）一次，官方措辞是 "per-material frequency" | 进哪张 descriptor table |
| `Dynamic` | 每 draw 变化 | 走 root constant / push constant |

**这个分类直接决定描述符进哪张表。** 我们的决策 4（set 0/1/2/3 按更新频率分区）本质上就是同一件事，但 Diligent 把它做成了显式声明的字段而不是隐含约定——这更好，因为**约定会腐烂，字段不会**。

所以 `PipelineLayoutDesc` 的 `BindingSetDesc` 里应该带一个 `update_frequency` 字段（M3 实现时补），让后端能校验「set 2 的东西不该每 draw 重绑」。这比在注释里写约定可靠。

另外 Diligent 的 `RESOURCE_STATE_TRANSITION_MODE`（`NONE` / `TRANSITION` / `VERIFY`）值得抄：**`VERIFY` 模式只校验状态对不对、不真的插屏障**，用于 Debug 构建下捕捉状态不一致。这比「要么插屏障要么不管」多了一档，是排查同步 bug 的好工具。

### 决策 7：能力查询走 `DeviceCaps` 结构体，不走预处理宏

```cpp
struct DeviceCaps {
    bool     bindless               { false };   // 支持无界描述符数组（D3D12 Resource Binding Tier 3）
    bool     timeline_fence         { true  };
    bool     enhanced_barriers      { false };   // D3D12 Enhanced Barriers / VK_KHR_synchronization2
    bool     mesh_shader            { false };
    uint32_t max_descriptor_sets    { 0 };
    uint32_t max_push_constant_size { 0 };
    uint64_t min_uniform_buffer_alignment { 256 };
    uint64_t device_local_memory    { 0 };
    char     adapter_name[128]      { };
};
```

渲染层代码只读 `caps.bindless`，绝不出现 `#if PLATFORM_` 或 `#if BACKEND_D3D12`。**唯一允许条件编译的地方是两个后端目录内部**。

UE 的实例化走的是 `PlatformCreateDynamicRHI()` + 每平台一个 `PlatformDynamicRHI.cpp` + 条件编译，再叠加 `RHISupportsRayTracing`、`SupportsRHIThread` 这类 `GRHI*` 全局开关，能力分支渗进渲染器代码几乎是必然。我们用运行时结构体替代它——因为没有多平台发布的约束，这个代价付得起。

### 决策 8：后端注册用静态自注册，不用条件编译的工厂

```cpp
// rhi/rhi.cpp
namespace Daedalus::RHI {
    using BackendFactory = std::unique_ptr<Device>(*)(const DeviceDesc&);

    void  RegisterBackend(BackendApi api, const char* name, BackendFactory factory);
    Device* CreateDevice(const DeviceDesc& desc);   // 找不到请求的后端就返回 nullptr
}
```

`d3d12_device.cpp` 里：

```cpp
namespace {
    const bool s_registered = [] {
        RHI::RegisterBackend(RHI::BackendApi::D3D12, "D3D12",
            [](const RHI::DeviceDesc& d) -> std::unique_ptr<RHI::Device> {
                return std::make_unique<D3D12Device>(d);
            });
        return true;
    }();
}
```

这比 UE 的「每平台一个 `PlatformDynamicRHI.cpp`，靠 CMake 条件编译选入」更好，因为它让「有哪些后端」变成一个**运行时数据结构**而不是构建配置。同一份 `DeviceDesc` 传 `BackendApi::D3D12` 或 `BackendApi::Vulkan` 就能切换——这正是 M5 用来反向验证抽象边界的手段。

---

## 3. 接口草图（M1 要落地的内容）

### `rhi/types.hpp`

```cpp
namespace Daedalus::RHI {

enum class BackendApi : uint8_t { Null = 0, D3D12, Vulkan };

enum class QueueType : uint8_t { Graphics = 0, Compute, Copy, Count };

enum class ResourceState : uint8_t {           // 与 D3D12_RESOURCE_STATES 语义对齐
    Undefined = 0,
    Common, ColorAttachment, DepthWrite, DepthRead,
    ShaderResource, UnorderedAccess, CopySrc, CopyDst, Present,
};

enum class BufferUsage : uint32_t {
    None = 0, Vertex = 1<<0, Index = 1<<1, Constant = 1<<2,
    ShaderResource = 1<<3, UnorderedAccess = 1<<4, CopySrc = 1<<5, CopyDst = 1<<6,
};
// 位运算操作符重载略

enum class TextureFormat : uint16_t {
    Unknown = 0, R8G8B8A8_UNORM, R8G8B8A8_SRGB, B8G8R8A8_UNORM, B8G8R8A8_SRGB,
    R16G16B16A16_FLOAT, R32G32B32A32_FLOAT, D32_FLOAT, D24_UNORM_S8_UINT,
};

enum class ShaderStage : uint32_t { Vertex = 1<<0, Pixel = 1<<1, Compute = 1<<2 };

enum class BindingType : uint8_t {
    UniformBuffer, StorageBuffer, SampledTexture, StorageTexture, Sampler,
};

} // namespace Daedalus::RHI
```

### `rhi/descriptors.hpp`（节选，全部为纯 POD）

```cpp
struct DeviceDesc {
    BackendApi api                  { BackendApi::D3D12 };
    bool       enable_validation    { true  };
    bool       enable_gpu_validation{ false };   // D3D12 上很慢，慎开
    uint32_t   frames_in_flight     { 2     };
};

struct SwapChainDesc {
    void*    native_window { nullptr };   // HWND / GLFWwindow* —— 上层只传不透明指针
    uint32_t width  { 1280 };
    uint32_t height { 720  };
    TextureFormat format { TextureFormat::R8G8B8A8_UNORM };
    uint32_t buffer_count { 3 };          // flip model 现代做法：3
    bool     vsync  { true };
};

struct BufferDesc {
    uint64_t     size      { 0 };
    BufferUsage  usage     { BufferUsage::None };
    const char*  debug_name{ nullptr };
    const void*  initial_data { nullptr };   // 非空则后端内部走 staging 上传
};

struct TextureDesc {
    uint32_t      width { 1 }, height { 1 }, depth { 1 };
    uint16_t      mip_levels { 1 }, array_size { 1 };
    TextureFormat format { TextureFormat::Unknown };
    ResourceState initial_state { ResourceState::Common };
    bool          is_render_target { false }, is_depth_stencil { false };
    const char*   debug_name { nullptr };
};

// ── 绑定布局：本项目的核心抽象 ──────────────────────────────
struct BindingDesc {
    uint32_t     binding { 0 };            // -> D3D12 register M / Vulkan binding M
    BindingType  type    { BindingType::UniformBuffer };
    uint32_t     count   { 1 };            // >1 = 数组；count == 0xFFFFFFFF = 无界（bindless）
    ShaderStage  stages  { ShaderStage::Vertex | ShaderStage::Pixel };
};

struct BindingSetDesc {                    // 一个 set -> D3D12 的一个 register space
    uint32_t                 set { 0 };
    std::vector<BindingDesc> bindings;
};

struct PushConstantRange {
    uint32_t    offset { 0 };
    uint32_t    size   { 0 };
    ShaderStage stages { ShaderStage::Vertex | ShaderStage::Pixel };
};

struct PipelineLayoutDesc {
    std::vector<BindingSetDesc>     sets;
    std::vector<PushConstantRange>  push_constants;
    const char*                     debug_name { nullptr };
};

// ── PSO：与 layout 分离 ────────────────────────────────────
struct VertexAttribute { uint32_t location; uint32_t offset; TextureFormat format; };
struct VertexLayout    { uint32_t stride; std::vector<VertexAttribute> attributes; };

struct RenderPipelineDesc {
    PipelineLayoutHandle     layout  { };      // 独立对象，不是内嵌
    ShaderHandle             vs, ps;
    VertexLayout             vertex_layout;
    TextureFormat            color_formats[8] { };
    uint32_t                 color_count { 0 };
    TextureFormat            depth_format { TextureFormat::Unknown };
    // 固定功能状态（剔除、混合、深度测试…）M3 再补
    const char*              debug_name { nullptr };
};

struct BindGroupDesc {
    PipelineLayoutHandle        layout { };
    uint32_t                    set    { 0 };
    std::vector<BindingItem>    items;   // { binding, Handle 或 {offset,size} }
};
```

### `rhi/device.hpp`

```cpp
class Device {
public:
    virtual ~Device() = default;

    static Device* Create(const DeviceDesc&);   // 走后端注册表

    virtual BackendApi        GetBackendApi() const = 0;
    virtual const DeviceCaps& GetCaps()       const = 0;

    // ── 帧生命周期 ─────────────────────────────────
    virtual void BeginFrame() = 0;
    virtual void EndFrame()   = 0;   // submit + present + 推进 frame slot + 收割退役队列
    virtual uint32_t GetFrameIndex() const = 0;   // 当前 frame slot，[0, frames_in_flight)

    // ── 交换链 ────────────────────────────────────
    virtual SwapChainHandle CreateSwapChain(const SwapChainDesc&) = 0;
    virtual void            ResizeSwapChain(SwapChainHandle, uint32_t w, uint32_t h) = 0;
    virtual TextureHandle   GetSwapChainBackBuffer(SwapChainHandle) = 0;

    // ── 资源创建（只在这里，CommandList 上一个都没有）────
    virtual BufferHandle        CreateBuffer(const BufferDesc&) = 0;
    virtual TextureHandle       CreateTexture(const TextureDesc&) = 0;
    virtual ShaderHandle        CreateShader(const ShaderDesc&) = 0;          // 输入已编译字节码
    virtual PipelineLayoutHandle CreatePipelineLayout(const PipelineLayoutDesc&) = 0;
    virtual PipelineHandle      CreateRenderPipeline(const RenderPipelineDesc&) = 0;
    virtual BindGroupHandle     CreateBindGroup(const BindGroupDesc&) = 0;
    virtual FenceHandle         CreateFence() = 0;

    // ── 销毁（内部进退役队列，不是立即释放）──────────
    virtual void Destroy(BufferHandle)         = 0;
    virtual void Destroy(TextureHandle)        = 0;
    // … 其余略

    // ── 命令录制 ──────────────────────────────────
    virtual CommandList* GetCommandList(QueueType = QueueType::Graphics) = 0;

    // ── 调试 ──────────────────────────────────────
    virtual void SetObjectName(BufferHandle, const char*) = 0;
    // … 其余略
};
```

### `rhi/command_list.hpp`

```cpp
class CommandList {                    // 只有一个类型：无 immediate / deferred 二分
public:
    virtual ~CommandList() = default;

    virtual void Begin() = 0;
    virtual void End()   = 0;

    // 屏障：显式、整资源粒度
    virtual void Transition(TextureHandle, ResourceState before, ResourceState after) = 0;
    virtual void Transition(BufferHandle,  ResourceState before, ResourceState after) = 0;

    // 绑定：layout 独立于 pipeline，换 PSO 不作废已绑定的 set
    virtual void SetPipelineLayout(PipelineLayoutHandle) = 0;
    virtual void SetPipeline(PipelineHandle)             = 0;
    virtual void SetBindGroup(uint32_t set, BindGroupHandle) = 0;
    virtual void SetPushConstants(const void* data, uint32_t size, ShaderStage) = 0;

    // 绘制
    virtual void SetVertexBuffer(uint32_t slot, BufferHandle, uint64_t offset = 0) = 0;
    virtual void SetIndexBuffer(BufferHandle, uint64_t offset = 0, bool r32 = true) = 0;
    virtual void Draw(uint32_t vertex_count, uint32_t first_vertex = 0) = 0;
    virtual void DrawIndexed(uint32_t index_count, uint32_t first_index = 0, int32_t vertex_offset = 0) = 0;

    // 注意：这里没有、也永远不会有 Create* / Destroy*
};
```

---

## 4. 里程碑路线图

> **这一节回答"能做到什么"（M0–M7），不回答"下一步做什么"。**
> 全局排期与依赖图只有一处：`docs/roadmap.md`。三处文档曾经各自
> 声称自己是"下一步"，本文不再参与那件事。

每个里程碑的验收标准都写死了。「能跑起来并截图」是硬指标——**任何一步看不到可观测量，就说明这一步切错了。**

### M0 — 工程基线 ✅ 已完成
| 项 | 验收标准 | 结果 |
|---|---|---|
| submodule 拉取 | `glfw` / `imgui` / `json` 三个目录非空 | ✅ 需走本地代理 `127.0.0.1:7890` |
| `VCTargetsPath` 环境污染 | 定位并规避 | ✅ 用户级变量末尾多了 `" /M`，导致 CMake 探测 MSBuild 报 MSB4102；已在 `build_win.bat` 里进程内清除，根治办法写进 README |
| 平台开关 | `PLATFORM_WINDOWS` 默认自动判定 | ✅ 改为按 `CMAKE_SYSTEM_NAME` 判定 |
| 构建 | `cmake --build build --config Debug` 成功 | ✅ 三个可执行文件全部产出 |
| 清理 | 空壳与编译不过的 render 文件删除，`rhi/` 目录结构建立 | ✅ 删除 8 个文件 + 2 个旧后端目录 |
| **抽象边界检查** | 公共层泄漏后端类型 → 构建失败 | ✅ 已实测：注入 `static ID3D12Device*` 后检查报 `FAILED` 并中断构建 |

> **另外抓到一个真实 bug**：`rhi_probe` 首次运行时报 `ID3D12GraphicsCommandList::Close failed`。
> 根因是 `BeginFrame` 重置了命令**分配器**却忘了重置命令**列表**，于是第
> `frames_in_flight` 帧之后列表停在关闭状态。表现是「前 N 帧正常，之后每帧报错且没有任何绘制」。
> 这个 bug 在 M1 就被实测抓住，正是「每步都要能跑起来看结果」的价值 ——
> 如果 M1 只做到编译通过就收工，它会潜伏到 M3 出三角形时才爆发，那时你会怀疑 PSO。

### M1 — RHI 公共接口层 + D3D12 设备创建 ✅ 已完成
| 交付 | 验收标准 | 结果 |
|---|---|---|
| `types.hpp` / `descriptors.hpp` / `device.hpp` / `command_list.hpp` | 编译通过；不含任何后端类型 | ✅ 边界检查覆盖 6 个公共层文件 |
| D3D12 设备创建 | `dxgiFactory -> IDXGIAdapter4 -> D3D12CreateDevice` 成功 | ✅ |
| 适配器选择 | 能正确跳过虚拟显示适配器挑中 RTX 4080 | ✅ 枚举出 6 个适配器（含 4 个 Intel UHD 与 1 个软件渲染器），按显存排序选中 RTX 4080 SUPER |
| 调试层 | Debug 配置下打开验证层 | ✅ `debug layer=on` |
| 队列与 fence | Graphics 队列 + fence，`Signal/Wait` 可用 | ✅ 5 帧空循环无错 |
| 后端注册表 | `Device::Create({D3D12})` 非空；`{Vulkan}` 返回 `nullptr` | ✅ |

**M1 附带确认的硬件事实**：RTX 4080 SUPER，Binding Tier 3（**支持 bindless**，
所以设计决策 4 的 set 3 在 M6 可以启用），100 万个 CBV/SRV/UAV 描述符槽位，
2048 个采样器槽位。

### M2 — 命令提交 + 交换链 + N-buffering ✅ 已完成
| 交付 | 验收标准 |
|---|---|
| 命令分配器/列表按 frame slot 分槽 | 每个 slot 一份，复用时先 `Reset` |
| DXGI flip-model 交换链 | 3 buffer，`MakeWindowAssociation` 关掉 Alt+Enter |
| 每帧同步 | 每 slot 一个 fence；`BeginFrame` 等该 slot 的上一帧完成 |
| 清屏 | 屏幕出现**一个随时间变化的颜色**（GPU 确实在跑，不是卡死） |
| resize | 拖窗口不崩、不泄漏，交换链正确重建 |
| 退役队列 | 删除资源后不立即释放，而是在 `frame + 2` 后释放（可加日志验证） |

> **这一步是本项目「架构决定一切」的第一个证明点**：N-buffering 全局化（命令缓冲、fence、每帧常量环、退役数组全部按 slot 分槽）如果放到后面补，整个上层都要重构。

### M3 — 着色器系统 + PSO，出三角形 ✅ 已完成
| 交付 | 验收标准 |
|---|---|
| HLSL → DXIL 离线编译 | CMake 自定义命令调 `dxc.exe`，产出 `.dxil`（工具链细节见第 5 节）|
| `ShaderHandle` | 从字节码创建，带反射信息（至少拿到输入签名与 cbuffer 大小）|
| `PipelineLayout` → root signature | set/binding 被正确翻译成 descriptor table + register space |
| PSO 缓存 | 按 `RenderPipelineDesc` 的 hash 缓存；加 `--dump-psos` 打印创建列表与耗时 |
| **三角形** | 屏幕上出现一个三角形 ← **第一个真正的里程碑** |
| 验证 | 故意传错 `ResourceState`，能被 D3D12 调试层报出来（证明验证链通了）|

#### 为什么 M3 的真实重点不是「三角形」，而是 PSO 缓存

调研 agent 的原始证据清单（`docs/research/ue-rhi-research-report.md`，逐条带 URL）里有四条 **Epic 官方文档原文**，把 PSO 问题的量级钉死了：

| 官方原文 | 出处 |
|---|---|
| *"generating a new PSO on-demand can take **100 or more milliseconds**"* | [Optimizing Rendering with PSO Caches](https://dev.epicgames.com/documentation/en-us/unreal-engine/optimizing-rendering-with-pso-caches-in-unreal-engine) |
| *"A PSO compilation is marked as a hitch if the compilation took longer than a certain amount of milliseconds… The default threshold is **20 milliseconds**"*（`r.PSO.RuntimeCreationHitchThreshold`）| [PSO Precaching](https://dev.epicgames.com/documentation/en-us/unreal-engine/pso-precaching-for-unreal-engine) |
| PSO 缓存**跨后端不通用**：*"the cache collected with a game running with D3D12 RHI is not usable for the same game running on Vulkan"* | [Manually Creating Bundled PSO Caches](https://dev.epicgames.com/documentation/en-us/unreal-engine/manually-creating-bundled-pso-caches-in-unreal-engine) |
| *"setting loose parameters — shader parameters that are not in a Uniform Buffer — **prevents draw call merging**"* | [Mesh Drawing Pipeline](https://dev.epicgames.com/documentation/en-us/unreal-engine/mesh-drawing-pipeline-in-unreal-engine) |

后两条对我们是**直接的设计依据**，不只是背景知识：

* **「松散参数阻止 draw call 合并」** —— 这正是决策 4 把每 draw 变化的数据塞进 push constant、其余按更新频率分区放进 uniform buffer 的理由。UE 自己在文档里承认了反面代价。你在 M3 设计绑定接口时，如果打算加一个「随便绑个裸常量」的便捷 API，回想这一条。
* **「PSO 缓存跨后端不通用」** —— 意味着 M5 引入 Vulkan 后端时，`PipelineHandle` 的缓存键必须带上后端标识（或者每个 Device 一份缓存，天然隔离）。**这是一个现在就能避开、以后才发现的坑。**

所以 M3 的验收里，「三角形出现」只是一半；另一半是 `--dump-psos` 能打印出完整列表与创建耗时，并且**你能说清楚每一个 PSO 为什么存在**。数量超过两位数就要开始质疑自己的 shader 变体策略。

### M4 — 资源系统：Buffer / Texture / 上传 ✅ 已完成
| 交付 | 验收标准 | 状态 |
|---|---|---|
| `ResourcePool<T>` | 句柄分配、generation 递增、悬垂句柄断言 | ✅ `--contract` 36 项检查覆盖，含 3 条负向用例 |
| 上传堆 + staging | `initial_data` 非空时自动走 staging，**不是**每帧 mapping | ✅ 缓冲与纹理都已实现。缓冲走 DEFAULT 堆 + staging；常量缓冲仍走 UPLOAD 堆直写（那才是它的正确归属） |
| 每帧常量环缓冲 | 按 frame slot 分槽的 ring buffer | ⏳ 目前每物体一个 CB，尚未做环缓冲 |
| BindGroup 真实绑定 | 纹理 + 采样器出现在三角形上（UV 采样） | ✅ `--texture-probe`：两张纹理分别采样到各自的中心纹素（精确到字节），换纹理必须换结果 |
| 深度缓冲 | 3D 立方体（12 三角形）正确遮挡，**依赖你第一次手写正确的 barrier** | ✅ `--cube-probe`：两个立方体以**相反顺序**绘制，图像逐字节相同（0/921600 字节不同） |
| `--dump-alive-resources` | 泄漏检测：退出时打印未释放资源 | ⏳ |

> **关于「深度缓冲」那条验收标准的补充。** 它当初写的是"正确遮挡"，
> 但"看起来正确"是个很弱的判据 —— 深度测试坏掉时画面往往只是"有点不对"，
> 而人会怀疑几何、怀疑矩阵、怀疑投影。所以实际做成了**对照实验**：
> 同一场景绘制两次，唯一变量是"先画远的还是先画近的"。
> 深度测试正常时两者必须逐像素相同（`0 of 921600 bytes differ`）；
> 实测把深度测试关掉后 1.9% 的字节不同、最大差值 191。
> **一个能被证明会失败的判据，比一句"看起来对"值钱得多。**

#### staging 上传：一个"创建与录制分离"被打破的地方

`initial_data` 在 DEFAULT 堆上无法只靠 CPU 完成 —— 显存寻址不到，
必须「建 UPLOAD staging → memcpy → GPU 拷贝」。而第三步是一条 GPU 命令，
**天然跨越了"创建"与"录制"这两个我们刻意分开的阶段**。

三种处理方式与选择：

| 方案 | 优点 | 代价 | 采用 |
|---|---|---|---|
| 一次性提交并等待 | 语义简单、结果确定、调用时机不影响正确性 | 同步阻塞 | ✅ |
| 录进当前帧的命令列表 | 不阻塞、搭上批处理 | staging 必须活到 GPU 用完 → 需要待回收列表 + 按帧 fence 收割 + 帧中/帧外两条路径 | ⏳ 流式加载时再做 |
| 要求调用方自己写 staging | 零魔法 | `initial_data` 这个便利字段失去意义 | ✗ |

选第一条的理由是：**上传本来就是加载期操作**。而在帧循环里上传资源
本身就是设计错误，应当让它**明显地慢**，而不是悄悄变快然后掩盖问题。

第二条留给真正需要流式加载（开放世界、纹理流送）的场景。到那时它应该是
一个**独立的上传器**（`UploadHeap`），而不是 `CreateBuffer` 的一个分支 ——
因为流式加载需要预算、优先级、超时，这些都不属于"创建一个资源"的语义。

> **这里有一段值得记住的排查经历。** 把顶点缓冲从 UPLOAD 堆改到 DEFAULT 堆
> 之后，cube 探针**照样通过**，我一度以为上传路径已被验证。实际上：
> `CreateCommittedResource` 会清零 DEFAULT 堆缓冲，所以"上传完全没做"
> 得到的是**全零顶点**，而 24 个全零顶点 + 36 个索引仍然是合法的绘制输入，
> 屏幕上照样出现几何像素（数量一模一样）。注入故障才暴露了这一点 ——
> 而那次的注入还**打偏了**：改的是 UPLOAD 分支里的 memcpy，
> 而新代码根本走不到那里，于是"注入后依然通过"，看上去更像验证有效了。
>
> 教训见 `engine/cmake/README.md` 第 8 条：**判据必须携带被验证性质的信息。**
> `geometry=56644 px` 无法区分"数据来自 CPU"与"顶点全是零"，
> 所以它对上传路径没有鉴别力。补上的对照实验是
> 「同样上传一段全零顶点，渲染结果必须与真立方体不同」——
> 跳过 memcpy 后它报告 `0 of 921600 bytes differ` 并失败。

#### 纹理与采样器：一个契约、一次"读代码 vs 看数据"的分野

纹理路径上有四个独立环节（memcpy → GPU 拷贝 → SRV → 采样器与寄存器），
任何一个断了表现都是"画面不对"，但原因完全不同。所以验证用的是
**两张纹理的对照**：中心纹素不同，各自必须采样到自己的值。
一个空 SRV 会稳定采样到 `(0,0,0,0)` —— 那同样"画出了东西"，
所以"有几何像素"这类判据在这里同样没有鉴别力。

实现过程中撞到三个问题，其中两个的**报错方向都是反的**，值得记下来：

**① 输入布局：`location` 不等于 HLSL 语义索引。**
`VertexAttribute` 原来只有 `location`，我一直拿它填 `SemanticIndex`，
因为"只做三角形和立方体，两者总是相等"。纹理探针里第二个输入是
`TEXCOORD0` 而它的签名位置是 1 —— 假设立刻破了。D3D12 报：
*"The provided input signature expects to read an element with
SemanticName/Index: 'TEXCOORD'/0, but the declaration doesn't provide
a matching name."* 我按这句话去查着色器侧，查了很久；问题在 C++ 侧
填了什么。修法是**给接口补字段**（`semantic_index`），而不是调整调用方 ——
缺字段本身就是接口的错误。

**② 着色器的寄存器空间与编号是唯一的契约。**
PSO 创建报 *"Shader sampler descriptor range (BaseShaderRegister=0,
RegisterSpace=2) is not fully bound in root signature"* —— 听起来像
root signature 建错了。实际是着色器要错了寄存器。两处：
- 只写 `register(t0)` 时 **space 默认为 0**，而 set 2 映射到 space 2；
- 采样器是**独立寄存器类**（s 寄存器），binding = 1 的采样器
  必须写成 `register(s1, space2)`，不能因为"它是这个 set 里唯一的
  采样器"就写 s0。

第二条不是缺陷而是约定的后果，而且这个约定值得保留：
**binding 号直接就是寄存器号，增删同一 set 里的其它绑定不会改变它的编号。**
如果改成"按同类资源的出现顺序编号"，那么加一个纹理就会悄悄挪动
采样器的寄存器号，着色器不改就失效。

**③ `SetDescriptorHeaps` 是"设置"而不是"追加"。**
原来的写法在 `Begin()` 里设 CBV/SRV/UAV 堆，绑采样器时又
`SetDescriptorHeaps(1, {sampler_heap})` —— 后者把前者**挤掉了**。
于是一次 draw 里同时用纹理与采样器必然失败：设完采样器堆之后
纹理描述符不再被绑定，采样读到未定义内容，而 D3D12 一句错都不报
（每一步从 API 角度看都合法）。修法是两个堆**一次设全**。

> **一条通用的排查纪律，本轮因此省下大量时间：**
> 当"代码读起来没问题"与"运行时报错"冲突时，**不要继续读代码，
> 去打印运行期的真实数据。** 读代码只能证明"我以为它是什么"，
> 打印才能证明"它实际是什么"。这一次是靠打印序列化后的 root signature
> 范围表，一眼看出着色器要 s0、根签名给的是 s1。

### M5 开始 — Vulkan 后端：证伪点的第一次命中

前 15 轮只有一个后端。在那个前提下，**"接口是中立的"与"接口是照
D3D12 量身的"看起来完全一样** —— 没有任何东西能把两者区分开。
Vulkan 后端的唯一目的是提供那个区分。

#### 第一个产出：D3D12 的能力探测里有一个真实缺陷

Vulkan 后端做到"创建设备 + 填满 DeviceCaps"时，对照表立刻暴露了一件事：

```
  DeviceCaps field     | D3D12 | Vulkan
  ---------------------+-------+--------
  mesh_shader          |   0   |   1      <-- 同一块 4080 SUPER
  raytracing           |   0   |   1      <-- 同一块 GPU
```

两个后端问的是**不同的问题**：

| | D3D12（错的） | Vulkan |
|---|---|---|
| mesh shader | `HighestShaderModel >= 6.6` | 有没有 `VK_EXT_mesh_shader` |
| 问的是 | **编译器的能力** | **设备的能力** |

Shader Model 6.6 说明"能生成 mesh shader 字节码"，完全不说明"这块 GPU
能执行它"。真正的门是 `D3D12_FEATURE_D3D12_OPTIONS7::MeshShaderTier`。
修正后两边都是 1 —— 同一块硬件上两个后端**必然**给出同一个答案。

**顺带验证了这个诊断**：D3D12 报的最高着色器模型其实只有 **6.0**
（没有 Agility SDK），而 mesh shader 与光追依然可用 ——
这正说明 SM 6.6 与它们无关。如果我只盯着 D3D12 的代码看，
那个 `>= 6.6` 的判据读起来完全合理，永远查不出来。

#### 同类的第二处：一个后端查询，另一个假设

`enhanced_barriers` 在 D3D12 上是 `CheckFeatureSupport(OPTIONS12)` 查出来的，
而我在 Vulkan 侧第一版写的是 `= true`。理由其实充分：设备创建时已经强制
启用了 `synchronization2`，创建成功就说明它可用。

**推理没错，但不对称。** 于是对照表里两个 1 看起来一致，实际上一个是
探测结果、一个是写死的常量。危害在于：如果哪天 synchronization2 变成
可选，那个 `true` 不会跟着变，而 DeviceCaps 的全部意义就是
"如实反映运行期能力"。改用 `vkGetPhysicalDeviceFeatures2` 查询。

#### 这两处共同指向一条设计纪律

> **DeviceCaps 的每个字段都需要一句"这个值到底在回答什么问题"，
> 而那句话必须在两个后端上一致。**
>
> 不一致的判据比没有判据更糟：它给出一个看起来可信、实际不可比的数字。

为此在 `--backend-probe` 里加了一组断言：**硬件能力字段必须在两个后端上
相等**。这比"两边都非零"强 —— 非零只要求各自有值，相等要求两边问的是
同一个问题。

#### 抽象层真实的、尚未解决的缺陷（记下来，暂不改）

对照表里剩下这些差异。它们**不是"Vulkan 没实现"**，而是接口本身的问题：

| 字段 | D3D12 | Vulkan | 性质 |
|---|---|---|---|
| `max_binding_tier` | 3 | 0 | **D3D12 专有概念**。Vulkan 没有"绑定层级"，只有 `VK_EXT_descriptor_indexing` 的一组特性位。Vulkan 侧如实报 0 而不是填一个近似值 |
| `max_descriptor_sets` | 4 | 32 | 我们的 set 0..3 分区在 D3D12 上是**硬上限**（root parameter 的 64 DWORD 预算）。Vulkan 允许 32 —— 若按 Vulkan 设计，D3D12 上会撞墙 |
| `max_push_constant_size` | 64 | 256 | 两边语义相近但数字差 4 倍。抽象层只能取交集（64），否则上层写的代码在 D3D12 上不可用 |
| `min_uniform_buffer_alignment` | 256 | 64 | **真实的对齐差异**。每帧常量环缓冲的分配策略必须按 256 设计，否则在 D3D12 上出错。这个字段是被正确暴露出来的 |
| `max_sampled_descriptors` | 2048 | 1048576 | 量级差 512 倍。Vulkan 的限制是按 set × 类型 × stage 给的，没有"总量"这种说法，两边不可直接比较 |

**为什么不现在改 `max_binding_tier`：** 改接口的时机是"确认它是错的"
之后，而不是"怀疑它是错的"之时。等 Vulkan 的 bindless 路径真正写起来，
看它到底需要什么信息，再决定这个字段该长什么样。

**现在把它写下来的意义在于**：避免它被当成"两边都填上了，所以没问题"。
`max_binding_tier` 在 Vulkan 上填 0 是**如实**，不是缺失。

#### 一处 CMake 顺序问题，只有第二个后端会触发

SPIR-V 的编译调用第一版放在 `if(Vulkan_FOUND)` 块里，而它依赖的
`Daedalus_SHADER_DIR` 是在下面的 `if(PLATFORM_WINDOWS)` 块里才 `set` 的。
CMake 里**未定义变量展开成空串而不报错**，于是路径变成
`/cube.frag.hlsl`，错误直到构建时才以"dxc 找不到文件"的形式出现。

这个错误 D3D12 侧永远不会触发（DXIL 的命令与调用点写在同一处，
顺序天然正确）。**是"新增第二个后端"这个动作把它暴露出来的** ——
这正是本次实验的价值：第二个后端会暴露第一个后端里那些"碰巧成立"的东西。

### M4.5 — 写 Vulkan 之前必须做的接口修正（审计驱动，非原计划）
| 修正 | 为什么必须在 M5 之前 |
|---|---|
| `TextureCopy` 行距由后端决定并回报 | 原来必填的 `dst_row_pitch` 把 D3D12 的 256 字节对齐泄漏到了公共 API；Vulkan 没有这个约束 |
| `RenderTargets` 携带 load/store 语义 | **D3D12 与 Vulkan 的第一处真实语义分叉**：D3D12 的 `ClearRenderTargetView` 是独立命令，而 Vulkan 的 `loadOp` 在 pass 创建时定死、之后不能改。"SetRenderTargets + 随时清屏"这种形状在 Vulkan 上**无法表达**，不是能靠后端技巧绕过去的 |
| `BufferInfo` / `TextureInfo` 带 `current_state` | 让 `Transition` 的 before 声明可校验；顺带发现缓冲区那条路径此前**完全没有校验** |
| pass 边界显式化（`EndRenderPass`） | 隐式结束会让拷贝、独立清屏这类不能出现在 pass 里的操作在错误时刻插进来 |

> **这一节的存在本身是个教训。** 它在原路线图里不存在 —— 是审计报告逼出来的。
> 审计的方法不是"跑测试"，而是逐条问：**这个描述，在第二个后端上能不能表达？**
> 三个缺陷全部在 D3D12 上"工作正常"，所以任何测试都不会发现它们。
>
> 这也解释了为什么它必须在 M5 之前做：改的是**接口形状**。
> 等第二个后端写完再改，就要同时改两个后端和所有调用点；
> 而那时候人往往会选择"在后端里绕过去"，于是抽象层从此开始腐烂。

### M5 — 同步合并 + 第二个后端验证 ✅ 已完成
| 交付 | 验收标准 |
|---|---|
| `BarrierMerger` | 一帧内所有 barrier 合并成一次提交 |
| 旋转立方体 demo | `rhi_cube` 独立可执行文件 |
| **Vulkan 后端** | 同一份 `rhi_cube.cpp` **不改一行**同时跑在 D3D12 与 Vulkan 上 |
| 抽象泄漏复盘 | 记录 `PipelineLayoutDesc` 在哪些地方映射失败、接口改了哪几处、为什么 |

> **`BarrierMerger` 暂时不做，理由是实测数据不支持。** 设计时预设"手写
> barrier 会很烦"，所以把它排进了 M5。实测下来当前场景每帧只有 **4 次**
> 状态转换（后备缓冲 2 次 + 回读 2 次），合并它们省下的开销远小于
> 合并器自身的复杂度与出错面。
>
> 这条记录在这里，是为了标记一个判断：**"先痛后抽"的前提是真的痛了。**
> 如果为了兑现路线图而在不痛的时候引入抽象，那就是把路线图当成了目的。
> 等 M6 的阴影贴图与多 pass 让 pass 数量上去之后再重新评估。

#### M5 的第二个里程碑：三角形在两个后端上产生同一张图

**`--triangle-probe --backend {d3d12|vulkan}`** —— 与交换链探针同一个手法，
同一个函数体、只换参数。而这一次的判据强得多：**逐像素比较**。

```
[OK] both backends produce the SAME image (clear=173952, triangle=52004)
```

两个后端的回读数字**完全一致**，三处逐顶点颜色断言（红在顶部中央、
绿在右下、蓝在左下）在两个后端上都通过。

**这是整个设计的赌注最有力的一次兑现**：上层渲染代码（着色器选择、
管线布局、PSO 描述、命令录制、回读）一行没改，换了一个图形 API，
得到同一张图。

实现过程中撞到的问题，按价值排序：

**① 被一个后端忽略的字段，是跨后端时第一批要检查的。**

`ShaderDesc::entry_point` 在 D3D12 上是**装饰性的** —— DXIL 的入口名
烘在字节码里，创建 PSO 时根本不用它。所以三方（探针、D3D12 后端、
抽象层）都把它当摆设，一直写 `"main"`。

而 Vulkan 的 `VkPipelineShaderStageCreateInfo::pName` 是**硬性要求**，
且 dxc 编 SPIR-V 时的入口名是 **HLSL 函数名**（`VSMain`/`PSMain`）：

```
VUID-VkPipelineShaderStageCreateInfo-pName-00707
pName `main` entrypoint not found for stage VK_SHADER_STAGE_VERTEX_BIT
```

> **只有一个后端时，"有字段但没人读"与"这个字段没用"看起来完全一样。**
> 这与上一轮那条 `mesh_shader` 是同一族错误的两个实例。

**② NDC 的 y 轴约定不同，而修法必须放在后端内部。**

D3D 的 NDC y 轴向上，Vulkan 的向下 —— 同一个顶点着色器在两个 API 上
会得到**上下颠倒**的结果，而且不报任何错。

修法有两条：让上层为 Vulkan 改着色器（那就违背了"上层代码不改一行"），
或者**在 viewport 里翻转 y**（`y = height, height = -height`）。
我们选后者 —— 负高度 viewport 把 Vulkan 的映射结果变成与 D3D 一致。

我第一版担心它需要 `VK_KHR_maintenance1`，实测在本机（Vulkan 1.3 +
校验层）**零校验错误**，说明该能力在 1.3 上已是核心行为。

**③ Vulkan 的收尾负担是显式的，而它最容易忘。**

设备销毁时校验层报了一批：

```
VUID-vkDestroyDevice-device-05137
  VkBuffer / VkDeviceMemory / VkShaderModule ×2 / VkPipelineLayout / VkPipeline
  has not been destroyed
```

D3D12 没有这个问题（`ComPtr` 的引用计数随设备一起释放），所以这一整块是
**Vulkan 特有的负担**。症状只是"退出时报一堆对象泄漏"，开发期很容易
被当成噪音。修法是按**创建顺序的逆序**逐个清空资源池。

**④ `CopyTextureToBuffer` 是状态保持的 —— 不需要为它改接口。**

我一度认为这里有一处接口裂缝：`TextureCopy` 里没有"拷完之后要什么状态"，
而 Vulkan 必须显式转回某个布局。

再想一层就清楚了：**两个后端上的这个操作都是状态保持的。**
D3D12 的 `CopyTextureRegion` 不改变资源状态（规范如此）；
Vulkan 侧我们把布局保存下来、拷完转回去。于是"拷完的状态 = 拷前的状态"
是一条两个后端都成立的语义，不需要新字段。

而"拷前是什么状态"由后端的 `current_state` 记账回答 ——
那正是缺陷 6 补上的那个查询字段的用途。
**不需要新字段，需要的是让后端有权威的状态来源。**

**⑤ 还有一个后端专有的坑：行距的单位。**

| | 单位 | 0 的含义 |
|---|---|---|
| D3D12 `RowPitch` | **字节** | 不适用 |
| Vulkan `bufferRowLength` | **纹素** | 紧凑排布 |

把字节数填进 `bufferRowLength` 会让驱动按"每行 N 个纹素"去读 ——
对 4 字节格式就是 4 倍行距，读出来的图严重错位**且不报错**。

**⑥ PSO 缓存必须在两个后端上都存在，否则 KPI 只在一个后端上成立。**

探针里"identical desc reuses the cached PSO"这条断言一开始只在 D3D12 上跑
（Vulkan 侧没有缓存）。补上之后，两个后端都做内容 hash 缓存，
而**缓存键必须包含两个后端语义的并集** —— 包括 D3D12 专用的
`semantic_index`，否则同一个键在 D3D12 上会对应两种不同的管线状态。

**`--swapchain-probe --backend {d3d12|vulkan}`** —— 探针体是**一个函数**，
只差 `BackendApi` 一个参数。两个后端都跑通了
create → clear → present → resize → destroy：

```
[swapchain-probe] OK: create -> clear -> present -> destroy passed   （两个后端各一次）
```

这是整个设计的赌注第一次被兑现：**上层渲染代码不改一行就换了一个图形 API**。

实现 Vulkan 这一侧时撞到的问题，按价值排序：

**① 同步原语的"消费"不能条件化 —— 一次改动修掉三个校验层错误。**

第一版我写了 `has_work = m_frame_has_commands && m_image_acquired`，
在没有录制命令时跳过 `waitSemaphore` 与 `signalSemaphore`。
那个"优化"看起来合理（空提交不需要同步），实际制造了三个错误：

```
VUID-vkQueueSubmit-fence-00063               fence 处于 signaled 状态就提交
VUID-vkAcquireNextImageKHR-semaphore-01286   信号量仍 signaled 就再次 acquire
VUID-vkAcquireNextImageKHR-surface-07783     图像获取了却从不呈现，最终耗尽
```

根因是同一件事：**获取图像这个动作本身就要求"这一帧最终会提交并呈现"**。
一个被 acquire 发出信号的信号量，必须在某次提交里被等待 ——
否则它永远保持 signaled，而下一个 acquire 直接失败。

> 这件事最值得记的地方是：**探针在修之前就"跑通了"**。
> 开发机上驱动容忍了这些错误，8 帧全过。如果只以"探针通过"为准，
> 就会把一个在别的驱动上黑屏的 bug 留在代码里。
> **校验层不是在验证"能不能跑"，而是在验证"是不是对的"。**
> 所以验收脚本现在把 `[VK][ERROR]` 的条数当成一条硬断言（必须为 0）。

**② `vkAcquireNextImageKHR` 与 `GetCurrentBackBufferIndex` 不是同一件事。**

D3D12 的 `GetCurrentBackBufferIndex()` 是**纯查询**；
Vulkan 的 acquire 是**有副作用**的操作（取走一张图像 + 让信号量发信号），
而且每张图像每次使用都要 acquire 一次。

抽象层只暴露 `GetCurrentBackBuffer(handle) -> TextureHandle`，于是后端
必须自己决定副作用放在哪里。我们放在 `BeginFrame` 里 ——
这样"每帧恰好一次"成为**结构性保证**，而不是"希望调用方记得"。

这反过来暴露了抽象层的一条隐含假设：**"查询当前后备缓冲"必须是幂等的**。
两个后端都能满足（Vulkan 靠缓存），但满足方式不同 ——
而如果当初接口写成在 `GetCurrentBackBuffer` 里隐含 acquire，
Vulkan 后端就会被迫每调一次获取一次，直接违反规范。
**接口的形状（一个幂等查询）逼着后端想清楚副作用放在哪里。**

**③ 交换链尺寸在 Vulkan 上不由你决定。**

请求 800x450 得到 640x360 —— 因为 `VkSurfaceCapabilitiesKHR::currentExtent`
由**窗口系统**给出。D3D12 相反（`CreateSwapChainForHwnd` 接受你给的值）。

所以"resize 之后尺寸没变"通常不是后端的问题，而是窗口本身没变
（隐藏窗口、或窗口管理器还没处理 resize 请求）。后端会把这种情况
**明确报出来**，而不是假装成功。

**④ `StoreOp` 的价值在第二个后端上才真正体现。**

D3D12 后端里 `StoreOp` 是"只记录不使用"的（D3D12 没有对应概念）。
而在 Vulkan 里它是 `VkRenderingAttachmentInfo` 的**必需字段**，
`DONT_CARE` 允许驱动跳过把 tile 内容写回内存（TBDR 上是实打实的带宽节省）。

**如果当初因为"看着没人用"而删掉这个字段，这个函数就写不出来。**
这是"抽象层描述一个后端做不到的事"那个判断的兑现 ——
当时无法证明它对，现在可以。

**⑤ `LoadOp` / `RenderTargets` 的形状在两个后端上都成立。**

`loadOp` 在 Vulkan 上是 pass 定义的一部分，`vkCmdBeginRendering` 直接吃它。
第 14 轮为它改的接口（把清屏从独立命令改成附着点的初始化）
在写 Vulkan 的 `SetRenderTargets` 时**一行都不用改**。

**⑥ `VK_KHR_dynamic_rendering` 让"不引入 framebuffer 对象"这个取舍兑现了。**

传统 Vulkan 需要 `VkRenderPass` + `VkFramebuffer` + `vkCmdBeginRenderPass`
三个对象，而且 `VkRenderPass` 必须在创建时就知道格式与 load/store 语义 ——
换一种附着点组合就要建一个新 render pass。

dynamic rendering 把这三步合成一次调用，于是 Vulkan 这边的形状与 D3D12 的
`OMSetRenderTargets` 几乎一样了。**当初说"让抽象层站在 D3D12 一侧"是对未来的
一个赌注，现在兑现了。** 如果那个扩展不存在，这个抽象层就要为 Vulkan
引入一套完全不同的 pass 对象模型。

> M5 是本设计的**证伪点**。如果到这里发现上层代码必须为 Vulkan 改，说明前面某个决策错了——**那时得到的信息比现在任何设计讨论都值钱。** 这个复盘文档会是整个学习过程最有价值的产出。

#### 关于「统一 root signature 抽象」和 render graph 的一个反例（v2 报告新增）

调研报告 v2 逐文件核对了 The-Forge 的 `Common_3/Graphics/Interfaces/IGraphics.h`（95KB 全文），纠正了初稿的三处错误，结论对我们是**正面论据**：

| 初稿说法 | 核对结果 |
|---|---|
| 有统一 `RootSignature` 类型 | ❌ **没有**。root signature 是**创作侧**概念（`Common_3/Graphics/FSL/defaults.h` 里是字面 D3D12 字符串）；Vulkan 侧派生 `DescriptorSetLayoutDesc*[4]`；**Metal 完全没有 root signature**（`INIT_RS_DESC` 是 no-op，改走 argument buffer）|
| 有 `RenderGraph` | ❌ **没有**。README 写明 "This repository only holds the PC / DirectX 12 runtime." |
| 有 `gImageCount` / `NUM_BUFFERED_FRAMES` | ❌ 全文 0 命中。真实机制是 per-app `gDataBufferCount` 驱动 `GpuCmdRingDesc::mPoolCount` |

**这条反例说明：一个成熟的跨平台渲染框架，既没有统一 root signature 抽象，也没有 render graph。** 所以这两样都不是跨平台引擎的必需品，而是「上层复杂度越过阈值之后才划算的投资」。

这对你有两个具体含义：

1. **M3 不要试图设计一个「通用的 root signature 抽象」。** 我们的 `PipelineLayoutDesc`（set + binding）已经够用，它是**引擎自己的稳定 ABI**（这是 Flax 的思路：不假装隐藏槽位，而是把槽位定义成接口），不是对 root signature 的通用建模。
2. **M7 的 render graph 确实是可选项。** 只有当 pass 数量让手写 barrier 的错误率上升时才做，Godot 是到 4.3 才落地、并拿到 60–80% 的 barrier 调用下降。

另外两个 API 事实必须记住（避免走弯路）：

- **`ID3D12Device1::CreatePipelineState` 不存在。** 流式 PSO 创建（`D3D12_PIPELINE_STATE_STREAM_DESC`）是 **`ID3D12Device2::CreatePipelineState`**。
- **D3D12 pipeline library 没有弃用。** 不要因为「听说它没用了」而跳过落盘缓存（设计建议第 10 条）。

### M6 — 渲染器成型

> **"下一步"只有一处：`docs/roadmap.md` §4.2。**
> 本文只定义 M6 是什么，不再声称它是下一步 —— 曾经有四份文档各自
> 声称自己是下一步，而其中两处的"第 2 步"含义不同。
>
> **M6 与 `renderer-layer-proposal.md` 的 R4（材质系统）是同一件事**，
> 而渲染线程的 T4 依赖它（见 `roadmap.md` §1.3）。

材质系统、多 pass（深度预通道 + 主通道）、PSO 数量 KPI 控制（目标两位数）、bindless（若 `caps.bindless`）、glTF 加载。

> **2026-09：M2–M5 已完成，M6 是下一个。** 验收依据以**实测**为准，
> 不是"代码写完了"：
>
> | 里程碑 | 验收依据（可复跑） |
> |---|---|
> | M2 | `--swapchain-probe` 6 条断言全 ok（含 resize 不泄漏）；`rhi_clear` 1000 帧清屏色随时间变化、**干净退出** |
> | M3 | `--triangle-probe` 两后端 `clear=173952 triangle=52004` |
> | M4 | `--cube-probe` 两后端 `clear=173756 geometry=56644`；`--texture-probe` 两后端采样同一个纹素 |
> | M5 | `--backend-probe` 34 步 ok；**四个探针在两后端上逐字节相同** —— 这是双后端的证伪点 |
>
> 顺带：那个曾经让"干净退出"不可能实现的 DXGI 拆除崩溃已修
> （见 `known-issue-dxgi-teardown.md`，标题已改为"已解决"）。

### M7 — 线性 Render Graph
基于 M6 的积累：pass 声明读写 → 自动 barrier → 死代码剔除。**只做线性执行，不做 pass 重排、不做内存别名**（UE 文档警告别名后 *"Prior art contents will be garbage"*）。

---

## 4.5 帧生命周期：一条靠实测才逼出来的原则

设计文档里最容易写对、也最容易写错的地方是帧边界的状态收敛。
下面这条原则在 M1 的自检里被反复撞出来，**它的价值高于本节其它任何内容**——
因为它是一个「读代码看不出来、只有实际触发才会暴露」的 bug。

### 症状

每个 frame slot 长期持有一个 `CommandAllocator` + 一个 `CommandList`，每帧 `Reset` 复用
—— 这是最标准、看起来最对称的写法。但只要出现过一次误用
（`End()` 先于 `Begin()`，或 `Begin()` 之后忘了 `End()`），
那个 slot 的分配器就**永久无法再 Reset**，恒返回 `E_FAIL`（`0x80004005`）。而且：

* `GetDeviceRemovedReason()` 返回 `S_OK` —— 设备是好的
* D3D12 调试层没有任何报错 —— 验证层也不认为有问题
* 报错发生在**触发帧之后两帧**，与真正的原因完全脱节

### 根因（MS 官方文档原文）

> `ID3D12CommandAllocator::Reset` returns **E_FAIL if there is an actively recording command list referencing the command allocator.**
> —— [ID3D12CommandAllocator::Reset](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset)

命令列表一旦停在「正在录制」状态，它的分配器就不能再被重置。误用路径恰好制造这个状态。

### 结论：三条同源的原则

1. **命令列表不要带着「打开」状态跨越帧边界。**
2. **分配器不要带着「被用过但没提交」的状态跨越帧边界。**
3. **干脆让它们只在帧内存在** —— 分配器与命令列表的绑定生命周期严格限制在单帧内。

第 3 条是最终采用的结构：`GetCommandList()` 里按需创建命令列表，
`EndFrame()` 里释放。代价是每帧一次 `CreateCommandList`（微秒级），
收益是上面那个失败模式**在结构上不可能发生**。

### 两条附带推论

* **`Signal` fence 必须无条件执行，不能放进「有内容才提交」的分支。**
  fence 值只有单调递增才有意义 —— 它就是「本 slot 最后一次被用是何时」的记录。
  跳过的帧不推进它，`BeginFrame` 的等待判断就失去依据。
* **误用检测不应该有副作用。** `End()` 在没有配对 `Begin()` 时只报错，
  不要「补救性地」去 `Close()` 列表 —— 那会把一个刚被 Reset、从未录制过的列表关掉，
  制造出更难诊断的状态。检测归检测，状态收敛归帧边界管。

### 这条原则怎么被发现的

`build\bin\rhi_probe.exe --selftest` + `engine/test/run_selftest.ps1`。
自检脚本里有 3 条**负向断言**（`no allocator Reset failure` 等），
专门盯「错误处理路径把设备搞坏」这类问题 ——
**正向断言只能证明功能可用，证明不了「出问题之后还能继续用」。**

这是本项目第三次因为「一条从未失败过的检查不算检查」而受益
（第一次是 RHI 边界检查静默失效，第二次是边界检查的 PowerShell 编码问题）。

---

## 5. D3D12 工具链现状与决策（本机实测）

| 项 | 实测结果 | 决策 |
|---|---|---|
| MSVC | VS2022 17.14 + MSVC 19.44（可用，cmake 3.27.3）| 直接用 |
| Windows SDK | 10.0.26100.0，`d3d12.h` / `d3d12sdklayers.h` / `shared/dxgi1_6.h` 齐全 | 直接用，`d3d12.lib` + `dxgi.lib` |
| GPU | **RTX 4080 SUPER**（另有 Intel UHD 与两个虚拟显示适配器需跳过）| 适配器选择要按 `DEDICATED_VIDEO_MEMORY` 排序而非仅看类型 |
| `dxc.exe` | ✅ Vulkan SDK 自带，`1.8.0.4508` | 离线编译 HLSL → DXIL |
| `dxcompiler.dll` | ✅ Vulkan SDK 自带 | 为 M6 之后的运行期编译/热重载留路 |
| **`dxil.dll`（DXIL 签名库）** | ❌ **Vulkan SDK 未附带** | 见下方方案 |
| Agility SDK（`D3D12Core.dll`）| ❌ 未安装 | M2 不需要；`Enhanced Barriers` 留到 M5 之后 |

### DXIL 签名问题 —— 已实测，结论与最初猜测不同

最初我写的是「建议加 `-Vd` 关闭验证与签名」。**实测证明那个判断是错的**，
所以这里保留纠正过程，因为它本身是个教训：

| 猜测 | 实测结果 |
|---|---|
| 不加 `-Vd` 会因为缺 `dxil.dll` 而编译失败 | ❌ **编译成功**。dxc 只打印一条警告：*"DXIL signing library (dxil.dll,libdxil.so) not found. Resulting DXIL will not be signed for use in release environments."* |
| 加 `-Vd` 能让产物不同 | ❌ **产物大小完全相同**（3124 字节）。签名与验证是两件独立的事，`-Vd` 只关验证、不影响签名 |
| 未签名 DXIL 驱动会拒绝 | ❌ **驱动接受了**。用未签名的 `triangle.vert/frag.dxil` 成功创建了 `ID3D12GraphicsPipelineState`（见 `rhi_probe --shader-probe`） |

**最终决策：不加 `-Vd`，也不需要 `dxil.dll`。**

* 默认的 DXIL 验证是一层有价值的编译期保护，没有理由关掉它。
* 未签名的 DXIL 在开发环境可用 —— 这是实测结论，不是推测。
* 那条签名警告留在构建输出里即可；它准确描述了事实（发行版需要签名），
  不影响开发。真要消除，从 [DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler/releases)
  的 release 里取 `dxil.dll` 放到 `dxc.exe` 同目录。

> **这条纠正的意义大于结论本身**：`docs/research/` 里的调研、以及我最初的方案，
> 都只是"看起来合理"。花十分钟写个探针实测一次，就把三个不确定项变成了确定项 ——
> 而且其中两个我原本猜错了。**能用一次实测消除的疑问，不要写进设计文档。**

### 降级路径（记录备用，当前不用）

万一带 `dxil.dll` 的完整 DXC 不可得、又必须让 DXIL 被签名（例如做发行版），
还有一条路：**改用 `D3DCompile`（FXC，SM 5.1）**。`d3dcompiler_47.dll` 是 Windows
系统组件，零依赖。代价是 DXBC 老字节码、没有 SM 6.x、
**做不了 bindless**（而 bindless 恰恰是决策 4/5 里 set 3 的落地前提）。

**本机不需要走这条路**：dxc 可用、驱动接受未签名字节码，实测已确认。

### 着色器产物格式（实测）

`build/shader/triangle.vert.hlsl.dxil` 是 **DXC 容器**格式（magic `DXBC`，
偏移 24 处是容器长度），不是裸 DXIL。不加 `-Zi` 时可能产出裸 DXIL（magic `DXIL`），
所以 `shader_probe.cpp` 两种都识别 —— 依赖单一格式是没必要的脆弱性。

### HLSL 源码约定

`engine/shader/hlsl/`，命名对齐现有的 `shader/glsl/`：

```
engine/shader/hlsl/
├── common.hlsli              # 共享常量、寄存器空间约定
├── triangle.vert.hlsl        # register(space0) 对应 set 0
├── triangle.frag.hlsl
├── mesh.vert.hlsl            # register(space0, b0) = set0/binding0
└── compile.cmake             # 编译规则（对齐现有 compile.bat 的位置）
```

**寄存器空间约定写进 `common.hlsli` 的注释里，并和 C++ 侧的 set 分区表（决策 4）保持一一对应。** 这是绑定的唯一约定来源，两边必须能互相查证。

### ⚠️ 交换链格式陷阱（必须先知道）

**DXGI flip-model 交换链不支持 `R8G8B8A8_UNORM` 作为后备缓冲格式。** 必须用 `TextureFormat::B8G8R8A8_UNORM`（或 `_SRGB`）。这是新手最常撞的一堵墙，而且报错信息（`CreateSwapChainForHwnd` 返回 `DXGI_ERROR_INVALID_CALL`）不会告诉你是格式问题。

所以 `SwapChainDesc::format` 的默认值已设为 `B8G8R8A8_UNORM`，`rhi_probe` 也按它取。着色器输出语义不受影响（RTV 格式由 PSO 的 `color_formats` 决定，与后台缓冲格式一致即可）。

---

## 6. 明确不做的事（防止过度设计）

| 不做 | 为什么 |
|---|---|
| ~~RHIThread / 渲染线程~~ | **2026-09 修订：专职渲染线程要做。** 见下面单独一节 —— 这条改了结论，判据没改。 |
| `FRHIResource` 式全局延迟删除队列 | 见决策 1、2。N-buffering 的 fence 已经回答了「何时安全」。 |
| Immediate / Deferred 双形态命令列表 | 见决策 3。那是 UE 为兼容旧代码背的包袱。 |
| 静态槽位 / 唯一槽位两套语义 | 见决策 4、5。只保留 set + binding 一套。 |
| 宏反射（`SHADER_PARAMETER_STRUCT` 式） | 反射遍历是 UE 为跨平台 permutation 与热重载付的税。我们改用**显式句柄绑定**：`(set, binding, Handle)`。 |
| 一上来就做 Render Graph | 见决策 6。先手写 barrier 痛一次。 |
| Vulkan 后端现在就写 | 用户已定 D3D12 先行。抽象边界由「零泄漏规则」保证，不靠第二个后端来保证。 |
| 虚拟几何 / 光线追踪 / 集群光照 | 不是本阶段目标。 |

### 6.1 修订：专职渲染线程要做（2026-09）

上面那张表里原本有「RHIThread / 渲染线程」，理由是"单人学习项目没有这个需求"。

**那是关于需求判断的陈述，不是关于架构价值的。** 而我们的目标里包含
"理解现代引擎架构"，渲染线程正是其中一环 —— 所以**改的是结论，判据没变**。

| | |
|---|---|
| **原来** | 不做渲染线程 |
| **现在** | **专职渲染线程要做**；RHIThread（前端/后端翻译分离）仍然不做 |
| **代价** | 一份明账，不是"顺手就做了" |

完整设计（UE 源码对照、`FramePacket`、线程归属断言、五步落地）见
**`docs/render-thread-design.md`**。

**这条与第六节其余各条不冲突**：渲染线程**不**引入命令缓冲层、**不**引入
类型擦除的 render command lambda、**不**引入 task graph、**不**引入 worker 池。
那些才属于"为不存在的需求付代价"。

> 原文那句「真要多线程，只做『多个 secondary 命令列表并行录制』，
> **绝不把资源创建塞进录制路径**」**仍然成立** —— 而且正是渲染线程的约束之一：
> 设备归渲染线程所有，所以 `Device::Create*` 只能在它上面调。
> 这句话从"不做多线程时的替代方案"变成了"做多线程时的纪律"。

---

## 7. 下一条命令

M1 的骨架由我提供（`rhi/types.hpp` / `descriptors.hpp` / `device.hpp` / `command_list.hpp` 的完整定义 + 带讲解注释的 `d3d12_device.cpp` 骨架 + CMake 改动），实现由你填。填完我 review。

**Review 的第一件事永远是那条可机械检验的规则**：

```
render/ 下除 rhi/d3d12/ 与 rhi/vulkan/ 之外，
不得出现 ID3D12 / D3D12_ / Vk / VK_ 前缀标识符，不得 include 后端头文件。
```
