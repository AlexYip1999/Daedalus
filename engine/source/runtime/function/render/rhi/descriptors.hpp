#pragma once
//
// RHI 描述结构体（全部为纯数据，无虚函数、无后端类型）
//
// 这里承载的是设计文档决策 4 / 5 的核心：绑定布局是「唯一真源」，
// 由 PipelineLayoutDesc 同时派生 D3D12 root signature 与 Vulkan descriptor set layout：
//
//     抽象层语言          D3D12 映射                    Vulkan 映射
//     set = N        ->   register space = N        ->  descriptor set = N
//     binding = M    ->   register = M              ->  binding = M
//     PushConstant   ->   root constants (b32)      ->  push constant range
//
// 这个映射成立与否，就是 Vulkan 后端加入时对抽象边界的证伪测试。
//
#include "runtime/function/render/rhi/types.hpp"

#include <cstdint>
#include <vector>
#include <string>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 设备与交换链
// ─────────────────────────────────────────────────────────────────────

struct DeviceDesc
{
    BackendApi api{BackendApi::D3D12};
    bool enable_validation{true};
    // GPU-Based Validation 很慢（帧率可能掉到个位数），只在专项排查时开
    bool enable_gpu_validation{false};
    uint32_t frames_in_flight{2};
    uint32_t adapter_index{0};  // 0 = 自动挑选（独显优先）
    const char* debug_name{"Daedalus"};
};

struct SwapChainDesc
{
    // 原生窗口句柄：Windows 上是 HWND。用 void* 保持抽象层不引入平台头文件。
    void* native_window{nullptr};
    uint32_t width{1280};
    uint32_t height{720};
    // 【陷阱】DXGI flip-model 交换链不支持 R8G8B8A8_UNORM 作为后备缓冲格式，
    // 必须用 B8G8R8A8_UNORM（或 _SRGB）。用错的表现是 CreateSwapChainForHwnd
    // 返回 DXGI_ERROR_INVALID_CALL，而错误信息不会提示是格式问题。
    TextureFormat format{TextureFormat::B8G8R8A8_UNORM};
    // flip model 下 3 个缓冲区是主流做法（1 个在呈现 + 1 个在渲染 + 1 个在排队）
    uint32_t buffer_count{3};
    bool vsync{true};
    const char* debug_name{nullptr};
};

// ─────────────────────────────────────────────────────────────────────
// 资源
// ─────────────────────────────────────────────────────────────────────

struct BufferDesc
{
    uint64_t size{0};
    BufferUsage usage{BufferUsage::None};
    uint32_t stride{0};  // 顶点/索引缓冲的步长，仅用于调试与校验
    ResourceState initial_state{ResourceState::Common};

    // 非空时由后端内部完成「创建 staging -> 拷贝 -> 转状态」的全过程。
    // 不允许上层自己每帧 Map，那是性能陷阱的常见来源。
    const void* initial_data{nullptr};

    const char* debug_name{nullptr};
};

struct TextureDesc
{
    uint32_t width{1};
    uint32_t height{1};
    uint32_t depth{1};
    uint16_t mip_levels{1};
    uint16_t array_size{1};
    TextureFormat format{TextureFormat::Unknown};
    ResourceState initial_state{ResourceState::Common};

    bool is_render_target{false};
    bool is_depth_stencil{false};
    bool allow_uav{false};

    const void* initial_data{nullptr};  // 仅支持紧凑布局的整块上传（教学够用）
    const char* debug_name{nullptr};
};

struct SamplerDesc
{
    enum class Filter : uint8_t
    {
        Nearest,
        Linear,
        Anisotropic
    };
    enum class AddressMode : uint8_t
    {
        Wrap,
        Clamp,
        Border,
        Mirror
    };
    enum class CompareOp : uint8_t
    {
        None,
        Less,
        LessEqual,
        Greater,
        GreaterEqual
    };

    Filter min_filter{Filter::Linear};
    Filter mag_filter{Filter::Linear};
    Filter mip_filter{Filter::Linear};
    AddressMode address_u{AddressMode::Wrap};
    AddressMode address_v{AddressMode::Wrap};
    AddressMode address_w{AddressMode::Wrap};
    CompareOp compare{CompareOp::None};  // 非 None 时是阴影采样器
    float max_anisotropy{1.0f};
    float min_lod{0.0f};
    float max_lod{16.0f};
    const char* debug_name{nullptr};
};

// Filter 的名字。
//
// 【为什么这个重载在这里，而不在 types.hpp】
// Filter 是 SamplerDesc 的嵌套类型，只有 descriptors.hpp 看得见它。
// 这不是随便放的位置问题：类型定义在哪一层，它的辅助函数就在哪一层 ——
// 反过来（把 Filter 提到 types.hpp 顶层）会造成"为了打印名字而
// 把一个概念从它所属的结构里拆出来"，得不偿失。
//
// 【为什么值得写】采样器的报错信息里打 "min=1 mag=0 mip=0" 没有用 ——
// 调用方看不出 1 是 Linear 还是 Point。诊断信息里凡出现枚举值，
// 都应该能打印成名字。
const char* ToString(SamplerDesc::Filter filter);

// ─────────────────────────────────────────────────────────────────────
// 着色器
//
// 抽象层只接收「已编译的字节码」——它不认识 HLSL / GLSL / SPIR-V / DXIL 的区别。
// 编译流程（离线 dxc / 运行期编译）放在 RHI 之上，见设计文档第 5 节。
// ─────────────────────────────────────────────────────────────────────

enum class ShaderBytecodeFormat : uint8_t
{
    DXIL,  // D3D12
    SPIRV,  // Vulkan
    DXBC,  // D3D12 降级路径（FXC, SM 5.1）
};

struct ShaderDesc
{
    ShaderStage stage{ShaderStage::None};
    ShaderBytecodeFormat format{ShaderBytecodeFormat::DXIL};
    const void* bytecode{nullptr};
    size_t size{0};
    const char* entry_point{"main"};  // 编译时已定，这里仅作记录
    const char* debug_name{nullptr};
};

// 顶点输入签名。绑定布局由 PipelineLayoutDesc 定义，而顶点属性布局属于 PSO。
// 顶点输入签名的一项。
//
// 【location 与 semantic_index 是两件不同的事 —— 这里曾经缺一个字段】
//
//   location       ：着色器输入的**位置/寄存器**。决定它对应
//                    HLSL 里第几个输入参数在输入签名中的槽位。
//   semantic       ：**语义名**（POSITION / TEXCOORD / COLOR …）。
//   semantic_index ：**语义索引**。HLSL 里 TEXCOORD0 的 0。
//
// 我原来的实现把 SemanticIndex 直接填成了 location，因为"我们只做
// 三角形和立方体，两者总是相等"。**那个假设在纹理探针上立刻破了**：
// HLSL 里第二个输入是 TEXCOORD0（语义索引 0），而它在签名里的位置是 1。
// 于是 D3D12 报：
//     "The provided input signature expects to read an element with
//      SemanticName/Index: 'TEXCOORD'/0, but the declaration doesn't
//      provide a matching name."
// 我按那句话去查着色器侧，查了很久 —— 而问题在 C++ 侧填了什么。
//
// 【价值不在于修好这一次】"location == semantic_index"这种隐含假设
// 在只有一个属性或属性名都不同时永远成立，所以它能躲过所有简单用例；
// 一旦两个属性用**同一个语义名**（TEXCOORD0 与 TEXCOORD1、COLOR0 与 COLOR1）
// 就必然出错。这类"在简单输入下恒真的假设"是最难靠测试发现的一类，
// 因为简单输入恰恰是最先写、最先通过的那些。
struct VertexAttribute
{
    uint32_t location{0};  // 输入签名中的位置
    uint32_t offset{0};
    TextureFormat format{TextureFormat::Unknown};
    const char* semantic{nullptr};  // 语义名，如 "TEXCOORD"
    // 语义索引。默认 0 覆盖绝大多数情况（POSITION0、NORMAL0…），
    // 只有同名语义出现多次时才需要显式填写。
    uint32_t semantic_index{0};
};

struct VertexLayout
{
    uint32_t stride{0};
    std::vector<VertexAttribute> attributes;

    bool IsValid() const
    {
        return stride > 0 && !attributes.empty();
    }

    // location 必须两两不同。返回 nullptr 表示通过，否则返回一句原因。
    //
    // 【为什么这条校验在**公共层**，而不是在各后端里】
    //
    // 因为两个后端对 location 的态度不同，而其中一个是"完全不看"：
    //   D3D12 ：INPUT_ELEMENT_DESC 用 SemanticName + SemanticIndex，
    //           **location 字段被彻底忽略** —— 两个属性都填 0 照样工作。
    //   Vulkan：VkVertexInputAttributeDescription **只有 location**，
    //           重复即 VUID-...-pVertexAttributeDescriptions-00617，
    //           而且着色器在 Location 1 有输入却没人接，还会再报一条
    //           VUID-...-Input-07904。
    //
    // 于是"两个属性都是 location 0"这种写法在 D3D12 上**零症状**，
    // 在 Vulkan 上是 PSO 创建失败。这正是本项目那条元教训的第二次实例：
    // **一个被某个后端忽略的字段，看起来与一个没用的字段一模一样。**
    // （第一次是 ShaderDesc::entry_point：D3D12 忽略、Vulkan 必需。）
    //
    // 修法不是"在 Vulkan 后端里也忽略它"，而是把两边要求的**并集**
    // 提升成抽象层的契约 —— 因为 location 是调用方唯一能表达
    // "这个属性对应着色器的哪个输入"的手段，而在 D3D12 上它虽然
    // 不被直接使用，却与 semantic 表达同一件事。
    //
    // 放在公共层还有一个实际好处：它能在 `--contract` 里被验证，
    // 不需要 GPU、不需要两个后端 —— 一个纯接口性质的检查。
    //
    // 【判据的强度】只查"两两不同"，不查"与某个着色器匹配" ——
    // 后者需要反射 SPIR-V/DXIL，那是另一个量级的工作。
    // 但这一条恰好能挡住实际发生的那次错误，而挡住一个真实错误
    // 比设想一个完美的检查更有价值。
    const char* ValidateLocationUniqueness() const
    {
        for (size_t i = 0; i < attributes.size(); ++i)
        {
            for (size_t j = i + 1; j < attributes.size(); ++j)
            {
                if (attributes[i].location == attributes[j].location)
                {
                    return "two vertex attributes share the same location";
                }
            }
        }
        return nullptr;
    }
};

// ─────────────────────────────────────────────────────────────────────
// 绑定布局（本项目的核心抽象）
//
// 分区约定（写进 common.hlsli，与 HLSL 的 register(spaceN) 一一对应）：
//   set 0 -> 每帧全局：相机矩阵、时间、光照
//   set 1 -> 每 pass  ：pass 专属常量
//   set 2 -> 每材质  ：材质常量、纹理、采样器
//   set 3 -> bindless：无界数组（caps.bindless 为真时启用）
//
// 换 PSO 不作废 set 0/1/2 —— 因为 PipelineHandle 与 PipelineLayoutHandle
// 是两个独立对象，绑定模型与 PSO 正交。这正是 UE 做不到的事
// （RDG 文档原文：Binding a pipeline state invalidates all shader bindings）。
// ─────────────────────────────────────────────────────────────────────
namespace BindingSetSlot
{
inline constexpr uint32_t kFrame = 0;
inline constexpr uint32_t kPass = 1;
inline constexpr uint32_t kMaterial = 2;
inline constexpr uint32_t kBindless = 3;
inline constexpr uint32_t kCount = 4;
}

enum class BindingType : uint8_t
{
    UniformBuffer,  // set 内小常量，每帧/每 pass/每材质更新
    StorageBuffer,  // 可读写的结构化缓冲
    SampledTexture,
    StorageTexture,
    Sampler,
    // 组合纹理+采样器：D3D12 上原生就是 SRV+Sampler 分开，Vulkan 上可合并。
    // 保留此类型是为了让上层能表达「这两者语义上成对」。
    CombinedTextureSampler,
};

// count 的特殊值：无界数组（D3D12 Tier 3 的 -1 范围 / Vulkan 的 descriptor indexing）
inline constexpr uint32_t kUnboundedArray = 0xFFFFFFFFu;

struct BindingDesc
{
    uint32_t binding{0};  // -> D3D12 register M / Vulkan binding M
    BindingType type{BindingType::UniformBuffer};
    uint32_t count{1};  // >1 为数组；kUnboundedArray 表示无界

    // ── 【下面这一组字段目前**两个后端都不读】，设了没有效果】────────
    //
    // 这是本项目扫描出来的（按字段逐个查两个后端有没有读它）。它属于
    // 已经记过两次的同一类问题：
    //     ShaderDesc::entry_point    —— D3D12 忽略、Vulkan 必需
    //     VertexAttribute::location  —— D3D12 忽略、Vulkan 必需
    // 而这一组更彻底：**两边都忽略**。
    //
    // 为什么现在只标注、不接上 —— 三个字段的处境不同：
    //   visibility     D3D12 侧有现成的翻译函数 ToShaderVisibility()，
    //                  而它**从来没有被调用过**（三处 root parameter 全
    //                  硬编码了 SHADER_VISIBILITY_ALL）；Vulkan 侧硬编码
    //                  VK_SHADER_STAGE_ALL，注释里写明是"刻意的保守选择"。
    //                  接上它**必须两边一起接** —— 只让一边生效会造出一个
    //                  新的跨后端分歧，那比两边都不生效更糟。
    //   has_counter / is_bindless
    //                  **有意推迟到 M6**，不是漏了（见 vulkan_bind_group.cpp
    //                  里"BindGroupDesc::is_bindless 表达的（M6 才启用）"）。
    //
    // 处置：先把"设了没用"写在字段旁边，不让下一个人以为它生效。
    //
    // 【后来把 visibility 为什么接不上想清楚了 —— 不只是"要两边一起接"】
    // 第二十六批补的分析，三条都是硬约束，缺一条都接不上：
    //
    //   ① `ShaderVisibility` 现在是**扁平枚举**（All / Vertex / Pixel / Compute），
    //      不是位掩码 —— 于是"这个绑定 VS 和 PS 都要用"**根本表达不出来**。
    //      Vulkan 的 `VkShaderStageFlags` 是位掩码、D3D12 的
    //      `D3D12_SHADER_VISIBILITY` 是互斥枚举，**桥接这两种形状需要一个
    //      我们的类型能同时表示它们的中间形态**，而现在这个枚举不行。
    //   ② D3D12 的可见性粒度是**每个 root parameter（≈ 每个 set）一个**，
    //      而我们的 `visibility` 是**每个 binding 一个**。同一个 set 里两个
    //      binding 声明了不同可见性时，D3D12 上没有"既正确又更窄"的取值，
    //      只能取并集；而并集本身也可能无法表示（见 ①）。
    //   ③ Vulkan 侧是逐 binding 的位掩码，**可以精确表达** —— 也就是说
    //      两个后端能表达的精度本来就不同。
    //
    // 所以正确的修法是**先把 `ShaderVisibility` 改成位掩码**，
    // 再两边各自翻译（Vulkan 直接映射，D3D12 取并集、不可表示时退到 ALL）。
    // 而改一个公共枚举的形状是**接口改动** —— 归接口所有者决定，
    // 不该由实现方顺手改掉。
    ShaderVisibility visibility{ShaderVisibility::All};

    // D3D12 上 UnorderedAccess 需要显式 counter（结构化缓冲的追加计数等）
    bool has_counter{false};

    const char* debug_name{nullptr};
};

struct BindingSetDesc
{
    uint32_t set{0};  // -> D3D12 register space / Vulkan set
    std::vector<BindingDesc> bindings;

    // D3D12 上 descriptor table 必须是连续的一段描述符堆；
    // 后端需要在创建时校验这个上限，超了就报错而不是静默出错。
    bool is_bindless{false};
};

struct PushConstantRange
{
    uint32_t offset{0};
    uint32_t size{0};  // 必须是 4 的倍数
    ShaderVisibility visibility{ShaderVisibility::All};
};

struct PipelineLayoutDesc
{
    std::vector<BindingSetDesc> sets;
    std::vector<PushConstantRange> push_constants;
    const char* debug_name{nullptr};
};

// ─────────────────────────────────────────────────────────────────────
// 固定功能状态
// ─────────────────────────────────────────────────────────────────────

enum class CullMode : uint8_t
{
    None,
    Front,
    Back
};
enum class FillMode : uint8_t
{
    Solid,
    Wireframe
};
enum class FrontFace : uint8_t
{
    Clockwise,
    CounterClockwise
};
enum class CompareOp : uint8_t
{
    Never,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always
};
enum class BlendFactor : uint8_t
{
    Zero,
    One,
    SrcColor,
    InvSrcColor,
    SrcAlpha,
    InvSrcAlpha,
    DstColor,
    InvDstColor,
    DstAlpha,
    InvDstAlpha,
};
enum class BlendOp : uint8_t
{
    Add,
    Subtract,
    ReverseSubtract,
    Min,
    Max
};

struct BlendState
{
    bool enable{false};
    BlendFactor src_color{BlendFactor::One};
    BlendFactor dst_color{BlendFactor::Zero};
    BlendOp color_op{BlendOp::Add};
    BlendFactor src_alpha{BlendFactor::One};
    BlendFactor dst_alpha{BlendFactor::Zero};
    BlendOp alpha_op{BlendOp::Add};
    uint8_t write_mask{0x0F};

    static BlendState Opaque();
    static BlendState AlphaBlend();
    static BlendState Additive();
};

struct RasterState
{
    CullMode cull_mode{CullMode::Back};
    FillMode fill_mode{FillMode::Solid};
    FrontFace front_face{FrontFace::CounterClockwise};
    int32_t depth_bias{0};
    float depth_bias_clamp{0.0f};
    float slope_scaled_depth_bias{0.0f};
    bool depth_clip_enable{true};
};

struct DepthStencilState
{
    bool depth_test_enable{true};
    bool depth_write_enable{true};
    CompareOp depth_compare{CompareOp::LessEqual};
    bool stencil_enable{false};

    static DepthStencilState Disabled();
    static DepthStencilState ReadOnly();
    static DepthStencilState Default();
};

// ─────────────────────────────────────────────────────────────────────
// 渲染管线（PSO）
//
// 【关键】layout 是一个独立句柄，不是内嵌数据。
// D3D12 里 root signature 是 PSO 的组成部分，很容易顺手绑在一起 —— 不要那样做。
// 分离之后「换 PSO 不作废 set 0/1/2」就是架构的自然结果。
// ─────────────────────────────────────────────────────────────────────

struct RenderPipelineDesc
{
    PipelineLayoutHandle layout{};  // 绑定模型与 PSO 正交
    ShaderHandle vs{};
    ShaderHandle ps{};
    VertexLayout vertex_layout;

    // 渲染目标格式：PSO 的一部分，所以交换链格式变了 PSO 必须重建
    TextureFormat color_formats[8]{};
    uint32_t color_count{0};
    TextureFormat depth_format{TextureFormat::Unknown};

    BlendState blend[8]{};
    RasterState raster;
    DepthStencilState depth_stencil;

    // 供调试与缓存键使用；参与 hash，所以改了 shader 变体一定要改它
    const char* debug_name{nullptr};
    uint32_t sample_count{1};

    bool IsValid() const;
};

// PSO 缓存统计：数量是首等 KPI（目标是整帧两位数）
struct PipelineStats
{
    uint32_t created_count{0};
    uint32_t cache_hit_count{0};
    uint64_t total_create_ms{0};
};

// 资源状态转换的自检统计。
//
// 【为什么"能不能发现调用者写错了"必须是一个返回值，而不是一行日志】
//
// Transition(handle, before, after) 里的 before 是**调用者的声明**，
// 后端手上有**事实**（它自己记录的当前状态）。两者不符时，两个后端的
// 反应不同 —— D3D12 拒绝（不发屏障），Vulkan 照发但用真实 layout ——
// 但**两者都能发现**这件事。
//
// 在它有返回值之前，"后端确实发现了"只能靠人读 stderr 确认，而那
// 正是本文件所在这一轮要修的东西：有一类"不符"（刚获取的后备缓冲
// 首次使用时 Vulkan 实际处于 UNDEFINED，而抽象层承诺的是 Present）
// 是**不可避免**的，必须从警告里排除掉。
//
// 排除得过多或过少，日志上都表现为"没有警告"，无法区分。计数让两者
// 可以被断言：
//     正常渲染若干帧          -> mismatched_before == 0
//     故意声明一个错误状态     -> mismatched_before == 1
// 第二条同时证明了"这个检查还有能力失败"（一个再也无法失败的检查
// 等于没有检查）。而删掉上面那处排除，第一条在 Vulkan 上就会变成 3。
struct TransitionStats
{
    // 收到的 Transition 次数（纹理与缓冲**合计**）。
    //
    // 【这条注释曾经写着"不含缓冲"，而那个理由已经过期了】
    // 原文是："Transition(buffer) 在两个后端上都还是 NotImplemented，
    // 它根本不做 before 校验。把一个没被检查过的调用计进来，会让 total
    // 看起来覆盖了全部转换，而实际上分母里混进了不做检查的那一半。"
    //
    // 那个判断在当时是对的。现在两个后端都实现了缓冲转换、都做校验
    // （Vulkan 侧是本轮补的，在此之前是空实现），所以缓冲必须计进来 ——
    // **否则"两个后端都校验缓冲"这件事就失去了观测手段**。
    //
    // 留着这段历史是有意的：它记录了一个判断在什么时候成立、
    // 又因为什么不再成立。删掉它，下一个人就不知道
    // "为什么当初只数纹理"，也就无从判断现在该不该改回来。
    uint64_t total{0};

    // 其中 before 与后端记录的状态不符的**真错误**次数
    uint64_t mismatched_before{0};

    // 其中属于「刚获取的后备缓冲首次使用」的次数。
    // 单独计数而不是并进 mismatched_before，理由见上：它不是错误。
    //
    // D3D12 上这个数恒为 0 —— 它的后备缓冲创建出来就是
    // D3D12_RESOURCE_STATE_PRESENT，不存在"实际是 UNDEFINED"这个中间态。
    // 所以**跨后端探针不能断言它相等**，只能各自断言不为负。
    uint64_t first_use_after_acquire{0};
};

// ─────────────────────────────────────────────────────────────────────
// 描述符绑定
// ─────────────────────────────────────────────────────────────────────

// 一个绑定项：按 binding 类型使用其中若干字段
struct BindGroupItem
{
    uint32_t binding{0};

    // UniformBuffer / StorageBuffer
    BufferHandle buffer{};
    uint64_t offset{0};
    uint64_t size{0};  // 0 = 整个缓冲剩余部分

    // SampledTexture / StorageTexture / CombinedTextureSampler
    TextureHandle texture{};

    // Sampler / CombinedTextureSampler
    SamplerHandle sampler{};

    // 影子拷贝：后端在创建 BindGroup 时需要知道类型才能写入正确种类的描述符。
    // 让上层重复填写是有意的取舍 —— 它换来的是抽象层不需要反射系统。
    BindingType type{BindingType::UniformBuffer};
};

struct BindGroupDesc
{
    PipelineLayoutHandle layout{};
    uint32_t set{0};
    std::vector<BindGroupItem> items;

    // bindless：items 里只填 buffer/texture，后端按 count 展开
    bool is_bindless{false};
    const char* debug_name{nullptr};
};

// 面剔除/深度状态的几个预设，避免每处手写
RasterState RasterStateDefault();
RasterState RasterStateNoCull();
RasterState RasterStateWireframe();

}  // namespace Daedalus::RHI
