#pragma once
//
// RHI 公共类型定义
//
// 【本文件的硬性约束】
// 不得出现任何后端类型（ID3D12* / D3D12_* / Vk* / VK_*），不得 include 后端头文件。
// 上层代码只认识这里定义的 Handle、枚举与 POD 结构体。
//
// 对应的架构决策见 docs/rendering-pipeline-design.md 第 2 节：
//   决策 1  Handle{index, generation} 取代引用计数指针
//   决策 7  DeviceCaps 取代 #if PLATFORM_ 能力分支
//
#include <cstdint>
#include <cstddef>
#include <vector>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 句柄
//
// 为什么不用裸指针 / 引用计数指针：
//   1) 引用计数回答的是「谁还持有」，真正要回答的是「GPU 还在用吗」，
//      后者只有帧 fence 能回答。用 AddRef/Release 会制造「生命周期已安全」
//      的错觉（UE 的 bAllowExtendLifetime 与两级删除队列就是在补这个缝）。
//   2) generation 让悬垂句柄可检测：句柄指向的槽位被回收后 generation 递增，
//      旧句柄再来访问时校验不通过 -> 断言，而不是静默访问已释放内存。
//   3) Handle<Tag> 是不同类型：把 TextureHandle 传给要 BufferHandle 的 API
//      直接编译失败。UE 的 FRHIBuffer*/FRHITexture* 都能隐式转 FRHIResource*，
//      这类错误要到运行期才炸。
// ─────────────────────────────────────────────────────────────────────
inline constexpr uint32_t kInvalidIndex = 0xFFFFFFFFu;

template<typename Tag>
struct Handle
{
    uint32_t index{kInvalidIndex};
    uint32_t generation{0};

    constexpr bool IsValid() const
    {
        return index != kInvalidIndex;
    }
    constexpr explicit operator bool() const
    {
        return IsValid();
    }

    friend constexpr bool operator==(Handle a, Handle b)
    {
        return a.index == b.index && a.generation == b.generation;
    }
    friend constexpr bool operator!=(Handle a, Handle b)
    {
        return !(a == b);
    }
};

// 用不完整类型做 Tag：只参与类型区分，不需要定义。
// 好处是零开销、可前向声明、不会和别的 Tag 冲突。
//
// 【P1c：`TextureViewTag` / `FenceTag` 已删除】它们对应的句柄在公共层
// **没有任何创建路径/消费者**：`FenceHandle` 两个后端都是 NotImplemented，
// `TextureViewHandle` 零创建路径。B4 的第一次执行：没有实现的面不进公共头。
// 将来做用户级 fence / texture view 时按 B2 四件套一次引入。
struct BufferTag;
struct TextureTag;
struct SamplerTag;
struct ShaderTag;
struct PipelineTag;
struct PipelineLayoutTag;
struct BindGroupTag;
struct SwapChainTag;

using BufferHandle = Handle<BufferTag>;
using TextureHandle = Handle<TextureTag>;
using SamplerHandle = Handle<SamplerTag>;
using ShaderHandle = Handle<ShaderTag>;
using PipelineHandle = Handle<PipelineTag>;  // 即 PSO
using PipelineLayoutHandle = Handle<PipelineLayoutTag>;  // 即 D3D12 root signature
using BindGroupHandle = Handle<BindGroupTag>;  // 即描述符表的实际绑定
using SwapChainHandle = Handle<SwapChainTag>;

// ─────────────────────────────────────────────────────────────────────
// 基础枚举
// ─────────────────────────────────────────────────────────────────────

enum class BackendApi : uint8_t
{
    Null = 0,
    D3D12,
    Vulkan,
};

const char* ToString(BackendApi api);

// 【P1c：`QueueType` 已删除】公共层只有一个命令列表类型，而
// `GetCommandList(QueueType)` 的 `Compute/Copy` 从来没有对应实现
// （没有 `Dispatch`、没有 compute PSO、copy 也走同一个列表）。
// 保留它 = 一个**看起来能选队列**的假概念（B4）。
// 将来做 compute/copy queue 时按 B2 四件套一次引入。

// 资源状态：语义对齐 D3D12_RESOURCE_STATES，Vulkan 侧由后端推导 stage/access mask。
// 这是「显式同步」路线的基础 —— 见设计文档决策 6。
//
// 【不要往这个枚举里加"看起来有用"的状态】
// 每加一个值，D3D12 的 ToD3D12ResourceState、Vulkan 的
// ToVkStageMask / ToVkAccessMask 三张表都要跟着改，而且是静默漏改：
// 漏了的分支会落到 default 上，得到一个"能跑但不同步"的结果。
//
// 具体反例（我加过又撤掉了）：
//   - HostAccessible：D3D12 里回读走的是 UPLOAD 堆 + COPY_DEST，
//     不是一个资源状态。硬塞进来会得到一个语义不成立、只能靠注释解释的枚举值。
//   - AsciiCast（格式重排）：那是 Flax 的枚举，不是 D3D12 的状态概念。
//
// 判断标准很简单：**这个值能不能在 D3D12_RESOURCE_STATES 里找到对应项？**
// 找不到就说明它不是"资源状态"，而是别的层面的概念，别放这里。
enum class ResourceState : uint8_t
{
    Undefined = 0,
    Common,
    VertexBuffer,
    IndexBuffer,
    ConstantBuffer,
    ShaderResource,
    UnorderedAccess,
    RenderTarget,
    DepthWrite,
    DepthRead,
    CopySrc,
    CopyDst,
    Present,
};

const char* ToString(ResourceState state);

// ─────────────────────────────────────────────────────────────────────
// 附着点的加载 / 存储语义
//
// 【为什么必须有这两个枚举 —— 这是 D3D12 与 Vulkan 的第一处真实语义分叉】
//
// D3D12 里"清屏"是一条**独立命令**（ClearRenderTargetView），你可以在
// 渲染中途任意时刻调用它。Vulkan 里没有这种命令：clear 是 render pass
// **开始时**的 loadOp，pass 一旦开始就不能改。
//
// 如果我不管这件事，接口会长成"SetRenderTargets + 随时 ClearRenderTarget"，
// 它在 D3D12 上工作得很好，然后在写 Vulkan 后端的那一天彻底崩掉 ——
// 而且是那种"接口本身无法表达需求"的崩，不是能靠后端内部技巧绕过去的崩。
//
// 所以现在就把接口改到 Vulkan 也能表达的形状：
//   * 想在 pass 开始时清 -> LoadOp::Clear + clear_value（两个后端都能做，
//     且这都是它们**最快**的清屏路径：D3D12 有独立快速清，Vulkan 的
//     loadOp 在移动端 TBDR 上根本不写回内存）
//   * 想在 pass 之外清整张 -> 仍然可以，见 CommandList::ClearRenderTarget
//     （它是一条独立命令，前后有状态转换，不能出现在 pass 里）
//
// 换句话说：**清屏不是"一种操作"，而是"附着点的初始化"与"整资源操作"
// 这两件不同的事。** 把它们混成一个函数，就是让抽象层站在 D3D12 一侧
// 而假装 Vulkan 不存在 —— 这正是我们要避免的那类错误。
//
// 【StoreOp 现在只有一个可观察值，为什么仍然加】
// D3D12 事实上总是 store（没有不写回的概念）。但 Vulkan 的
// VK_ATTACHMENT_STORE_OP_DONT_CARE 是真实的带宽优化：告诉驱动
// "pass 结束后这些内容我不要了"。深度缓冲是典型受益者。
// 现在把它记在描述里，Vulkan 后端直接用；D3D12 后端忽略并在
// 使用 DontCare 时不做特殊处理（将来若要利用，可在 D3D12 上跳过
// 某些状态转换）。加它的成本是一个枚举，不加的成本是将来改接口。
// ─────────────────────────────────────────────────────────────────────

enum class LoadOp : uint8_t
{
    // 保留附着点里已有的内容。用于"在已有画面上叠加"（UI、后处理、多 pass 合成）。
    Load = 0,
    // 在 pass 开始时用 clear_value 清成固定值。这是最常用的初值。
    Clear,
    // 内容未定义，不保证是任何值。**这是最快的选项**：它允许驱动完全
    // 跳过"把旧内容读回来"这一步。代价是你必须保证这个附着点在本次
    // pass 里每个像素都被写到，否则会出现随机噪声。
    // 深度缓冲在"每帧全屏重绘"的场景下用它可以省掉一次全屏深度的读。
    DontCare,
};

enum class StoreOp : uint8_t
{
    // pass 结束后内容需要保留（后继 pass 要用、或要呈现）。
    Store = 0,
    // pass 结束后内容不再被使用，驱动不必写回。
    // 注意：D3D12 上它目前只是一个"意图声明"，没有对应的行为差异。
    DontCare,
};

const char* ToString(LoadOp op);
const char* ToString(StoreOp op);

enum class BufferUsage : uint32_t
{
    None = 0,
    Vertex = 1u << 0,
    Index = 1u << 1,
    Constant = 1u << 2,
    ShaderResource = 1u << 3,
    UnorderedAccess = 1u << 4,
    CopySrc = 1u << 5,
    CopyDst = 1u << 6,
    // 允许 CPU 直接写入（即 D3D12 的 UPLOAD 堆 / Vulkan 的 HOST_VISIBLE）。
    // 只应该用于每帧常量环缓冲等少数场景，不要用它来上传静态几何。
    CpuWritable = 1u << 7,
};

constexpr BufferUsage operator|(BufferUsage a, BufferUsage b)
{
    return static_cast<BufferUsage>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr BufferUsage operator&(BufferUsage a, BufferUsage b)
{
    return static_cast<BufferUsage>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr bool HasFlag(BufferUsage value, BufferUsage flag)
{
    return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
}

// 一个缓冲刚创建出来时处于什么资源状态。
//
// 【为什么这条规则在公共层，而不是各后端里各写一遍】
//
// 它是**两个后端必须给出同一个答案**的东西：调用方会拿
// Device::GetBufferInfo().current_state 去写 Transition 的 before，
// 如果两个后端的初始状态不同，同一段代码就会在其中一个后端上被
// "before 不符"拒绝 —— 而那看起来像是调用方写错了。
//
// 【这个函数是被一次真实的分歧逼出来的】
// 在此之前两边各算各的，而且**依据不同的输入**：
//   D3D12 ：看堆类型（READBACK 堆 -> CopyDst），而堆类型由
//           `CpuWritable && CopyDst` 决定（见 ChooseHeapType）。
//   Vulkan：看 usage 里的 CopyDst 位。
//
// 于是"带 CopyDst 但不带 CpuWritable"的缓冲两边不一致：
//   D3D12 落到 DEFAULT 堆 -> 不是 READBACK -> Common
//   Vulkan                 -> CopyDst
// 而那个组合是**真实会用到的**：GPU 侧的拷贝目标（计算着色器写入
// 顶点缓冲、从 staging 拷进设备本地缓冲）。当前探针恰好没有用到它，
// 所以分歧一直潜伏着 —— 直到 Vulkan 侧真的开始校验 before 才暴露。
//
// **"两个后端碰巧一致"和"两个后端必然一致"是两件事。**
// 这条规则收进公共层之后，它变成后者。
//
// 【判据顺序是有意的】CopyDst 优先于 Vertex / Index：
// 一个"要接收拷贝的顶点缓冲"在拷贝完成之前**还不是**顶点缓冲，
// 把它记成 VertexBuffer 会让调用方认为可以立刻拿它去画。
// 拷贝完成后由调用方的 Transition(CopyDst -> VertexBuffer) 转过去。
constexpr ResourceState InitialBufferState(BufferUsage usage)
{
    if (HasFlag(usage, BufferUsage::CopyDst))
    {
        return ResourceState::CopyDst;
    }
    if (HasFlag(usage, BufferUsage::Vertex))
    {
        return ResourceState::VertexBuffer;
    }
    if (HasFlag(usage, BufferUsage::Index))
    {
        return ResourceState::IndexBuffer;
    }
    return ResourceState::Common;
}

// 只列出教学阶段真正会用到的格式；新增时三条后端映射表都要同步补。
enum class TextureFormat : uint16_t
{
    Unknown = 0,

    R8_UNORM,
    R8G8B8A8_UNORM,
    R8G8B8A8_UNORM_SRGB,
    B8G8R8A8_UNORM,
    B8G8R8A8_UNORM_SRGB,

    R16_FLOAT,
    R16G16_FLOAT,
    R16G16B16A16_FLOAT,

    R32_FLOAT,
    R32G32_FLOAT,
    R32G32B32_FLOAT,
    R32G32B32A32_FLOAT,

    D32_FLOAT,
    D24_UNORM_S8_UINT,
};

const char* ToString(TextureFormat format);
uint32_t GetFormatByteSize(TextureFormat format);  // 未知/深度格式返回 0
bool IsDepthFormat(TextureFormat format);

enum class ShaderStage : uint32_t
{
    None = 0,
    Vertex = 1u << 0,
    Pixel = 1u << 1,
    // 【P1c：`Compute` 已删除】公共层没有 `Dispatch`、没有 compute PSO 创建，
    // 这个位只能被声明、不能被使用（B4）。做计算管线时与 Dispatch 一起引入。
};

constexpr ShaderStage operator|(ShaderStage a, ShaderStage b)
{
    return static_cast<ShaderStage>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr bool HasFlag(ShaderStage value, ShaderStage flag)
{
    return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
}

// 一次绑定操作影响哪些着色器阶段（对应 D3D12 的 ShaderVisibility）
enum class ShaderVisibility : uint8_t
{
    All = 0,
    Vertex,
    Pixel,
};

// ─────────────────────────────────────────────────────────────────────
// 设备能力
//
// 【设计要点】渲染层只读这个结构体，绝不使用 #if PLATFORM_ / #if BACKEND_。
// UE 走的是 PlatformCreateDynamicRHI() + 条件编译 + GRHI* 全局开关，
// 结果能力分支渗进渲染器代码。我们没有多平台发布约束，付得起运行时查询的代价。
// 见设计文档决策 7。
// ─────────────────────────────────────────────────────────────────────
struct DeviceCaps
{
    char adapter_name[128]{};
    uint32_t vendor_id{0};
    uint32_t device_id{0};
    uint64_t dedicated_video_memory{0};
    uint64_t dedicated_system_memory{0};

    // 资源绑定层级：Tier 3 才支持无界描述符数组（bindless）
    uint32_t max_binding_tier{0};
    bool bindless{false};
    bool resource_binding_tier3{false};

    // 描述符容量（用于规划 bindless 数组大小）
    uint32_t max_sampled_descriptors{0};
    uint32_t max_cbv_srv_uav_descriptors{0};

    // ── 能力字段的**语义**：说"能用"，不说"硬件有" ────────────────
    //
    // 这一条必须写清楚，因为在它模糊的时候真的出过错：
    // 曾经的 `timeline_fence` 在两个后端上都报 true，而 `Device::CreateFence`
    // 在两个后端上都是 NotImplemented —— 于是渲染层会据此决定
    // "我可以创建 fence"，然后拿到一个空句柄。
    // 而 `--backend-probe` 当时只断言"这个字段是 true"，所以一路通过。
    // （P1c 已把这个"假能力 + 未实现接口"整体删除；例子留在这里作为判据。）
    //
    // 现在定死：**这个结构体里的字段回答的是"渲染层能不能真的用它"，
    // 不是"这块硬件有没有这个特性"。**
    // 理由是头部那段注释已经写明的：渲染层只读这个结构体来做决定。
    // 一个回答"硬件有"的字段会诱导渲染层去调用一个没有实现的东西 ——
    // 一个不可比的数字比一个明显的 0 更危险，因为它看起来可信。
    //
    // 【推论】能力为真时，探针**必须能通过调用 API 把它用出来**，
    // 而不只是读到 true。见 --backend-probe 里那些被改写的断言。
    bool enhanced_barriers{false};  // D3D12 Enhanced Barriers / VK_KHR_synchronization2
    bool mesh_shader{false};
    bool raytracing{false};

    uint32_t max_descriptor_sets{0};  // 抽象层的「set」上限
    uint32_t max_push_constant_size{0};
    uint64_t min_uniform_buffer_alignment{256};
    uint32_t frames_in_flight{2};

    // 调试层是否真的开起来了（Debug 构建下应尽量为 true）
    bool debug_layer_enabled{false};
    bool gpu_validation_enabled{false};
};

// 描述设备能力，用于启动日志与 --dump-caps
void LogDeviceCaps(const DeviceCaps& caps);

}  // namespace Daedalus::RHI
