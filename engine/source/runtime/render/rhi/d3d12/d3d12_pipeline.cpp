//
// D3D12 后端：着色器、绑定布局（root signature）与 PSO —— M3
//
// 【本文件是 M3 的核心教材】
//
// 它实现的是设计文档「决策 5」那张映射表的另一端：
//
//     抽象层语言              D3D12 映射
//     PipelineLayoutDesc.sets[N]  ->  D3D12_ROOT_PARAMETER[]（每个 set 一个 descriptor table）
//     BindingSetDesc.set = N      ->  D3D12_DESCRIPTOR_RANGE::RegisterSpace = N
//     BindingDesc.binding = M     ->  该 range 的 BaseShaderRegister = M
//     BindingType                 ->  RangeType（CBV / SRV / UAV / SAMPLER）
//     count == kUnboundedArray    ->  NumDescriptors = UINT_MAX（需要 Binding Tier 3）
//     PushConstantRange           ->  D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS
//
// 【为什么这张映射是"抽象边界是否成立"的判据】
// D3D12 的 root signature 是**扁平**的：只有 register + register space，
// 没有 "set" 这个概念。我们约定 set == space，把抽象层唯一真源
// （PipelineLayoutDesc）翻译过去。
//
// 等到 M5 加 Vulkan 后端时，同一份 PipelineLayoutDesc 要翻译成
// VkDescriptorSetLayout + VkPipelineLayout。**如果那时这个结构体不需要
// 修改，抽象就是成立的；如果需要改，我们就知道当初哪里想错了。**
// 这是本项目设计的证伪点。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/render/rhi/d3d12/d3d12_device.hpp"
// 【命令列表的包含已移除此处】
// 本文件一次都没有用到 D3D12CommandList（它创建的是 PSO / 布局 / BindGroup，
// 三者都不依赖命令列表）。之前的包含是逐次添加时顺手带上的。
// 去掉它的意义不是省几毫秒编译时间，而是让"这个文件依赖什么"变得可读 ——
// 一个全是"顺手包含"的文件，读的人无法从 include 列表判断它的真实边界。

// 【命名要看这一处】SetName 要 UTF-16，而我们的名字是 UTF-8。
// 以前这里手写了两遍逐字节转换（一个对 ASCII 碰巧正确、
// 对中文会变乱码的写法），现在统一走 WidenDebugName。
#include "runtime/render/rhi/d3d12/d3d12_translate.hpp"

#include <d3d12sdklayers.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace Daedalus::RHI
{

namespace
{
// ── 抽象层的可见性 -> D3D12 的 ShaderVisibility ────────────────
//
// D3D12 只有 4 个离散值，所以多个 stage 的组合只能映射到 ALL。
// 【这是一个真实的抽象损失，值得记住】Vulkan 用的是
// VkShaderStageFlags 位掩码，能精确表达 "VS|PS"；D3D12 不能。
// 用 ALL 的代价是驱动优化空间变小，但语义仍然正确。
D3D12_SHADER_VISIBILITY ToShaderVisibility(ShaderVisibility visibility)
{
    switch (visibility)
    {
        case ShaderVisibility::Vertex: return D3D12_SHADER_VISIBILITY_VERTEX;
        case ShaderVisibility::Pixel: return D3D12_SHADER_VISIBILITY_PIXEL;
        case ShaderVisibility::Compute: return D3D12_SHADER_VISIBILITY_ALL;
        case ShaderVisibility::All: return D3D12_SHADER_VISIBILITY_ALL;
    }
    return D3D12_SHADER_VISIBILITY_ALL;
}

// 各个 ShaderStage 位是否都落在同一个可见性分组里。
// 用来在只能取 ALL 时给出提示（而不是静默降级）。
D3D12_SHADER_VISIBILITY VisibilityFromStages(ShaderStage stages)
{
    const bool vs = HasFlag(stages, ShaderStage::Vertex);
    const bool ps = HasFlag(stages, ShaderStage::Pixel);
    const bool cs = HasFlag(stages, ShaderStage::Compute);

    if (vs && !ps && !cs)
    {
        return D3D12_SHADER_VISIBILITY_VERTEX;
    }
    if (ps && !vs && !cs)
    {
        return D3D12_SHADER_VISIBILITY_PIXEL;
    }
    return D3D12_SHADER_VISIBILITY_ALL;
}

// ── BindingType -> D3D12_DESCRIPTOR_RANGE_TYPE ────────────────
//
// 【采样器为什么必须单独处理】
// D3D12 规定：一个 descriptor table 里**不能混放** CBV/SRV/UAV 与
// Sampler —— 它们来自不同的描述符堆。所以遇到 Sampler 时，
// 我们要为它单开一个 root parameter。
// 这是 D3D12 特有的约束，Vulkan 侧没有（descriptor set 里可以混）。
D3D12_DESCRIPTOR_RANGE_TYPE ToRangeType(BindingType type, bool& out_is_sampler)
{
    out_is_sampler = false;
    switch (type)
    {
        case BindingType::UniformBuffer: return D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        case BindingType::StorageBuffer: return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        case BindingType::SampledTexture: return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        case BindingType::StorageTexture: return D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        case BindingType::Sampler:
            out_is_sampler = true;
            return D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        case BindingType::CombinedTextureSampler:
            // 抽象层允许表达"纹理+采样器成对"，但 D3D12 上它们是
            // 两个独立的描述符。这里按纹理处理，采样器需要上层
            // 单独声明一个 Sampler 绑定。
            return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    }
    return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
}

D3D12_FILTER ToFilter(SamplerDesc::Filter min_f,
                      SamplerDesc::Filter mag_f,
                      SamplerDesc::Filter mip_f,
                      bool anisotropic)
{
    if (anisotropic)
    {
        return D3D12_FILTER_ANISOTROPIC;
    }
    const bool min_linear = (min_f == SamplerDesc::Filter::Linear);
    const bool mag_linear = (mag_f == SamplerDesc::Filter::Linear);
    const bool mip_linear = (mip_f == SamplerDesc::Filter::Linear);

    if (min_linear && mag_linear && mip_linear)
    {
        return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    }
    if (!min_linear && !mag_linear && !mip_linear)
    {
        return D3D12_FILTER_MIN_MAG_MIP_POINT;
    }
    if (min_linear && mag_linear)
    {
        return D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    }
    return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
}

D3D12_TEXTURE_ADDRESS_MODE ToAddressMode(SamplerDesc::AddressMode mode)
{
    switch (mode)
    {
        case SamplerDesc::AddressMode::Wrap: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case SamplerDesc::AddressMode::Clamp: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case SamplerDesc::AddressMode::Border: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        case SamplerDesc::AddressMode::Mirror: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    }
    return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
}

// ── 固定功能状态翻译 ──────────────────────────────────────────
D3D12_CULL_MODE ToCullMode(CullMode mode)
{
    switch (mode)
    {
        case CullMode::None: return D3D12_CULL_MODE_NONE;
        case CullMode::Front: return D3D12_CULL_MODE_FRONT;
        case CullMode::Back: return D3D12_CULL_MODE_BACK;
    }
    return D3D12_CULL_MODE_BACK;
}

D3D12_COMPARISON_FUNC ToComparisonFunc(CompareOp op)
{
    switch (op)
    {
        case CompareOp::Never: return D3D12_COMPARISON_FUNC_NEVER;
        case CompareOp::Less: return D3D12_COMPARISON_FUNC_LESS;
        case CompareOp::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
        case CompareOp::LessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
        case CompareOp::Greater: return D3D12_COMPARISON_FUNC_GREATER;
        case CompareOp::NotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
        case CompareOp::GreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        case CompareOp::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return D3D12_COMPARISON_FUNC_LESS_EQUAL;
}

D3D12_BLEND ToBlend(BlendFactor factor)
{
    switch (factor)
    {
        case BlendFactor::Zero: return D3D12_BLEND_ZERO;
        case BlendFactor::One: return D3D12_BLEND_ONE;
        case BlendFactor::SrcColor: return D3D12_BLEND_SRC_COLOR;
        case BlendFactor::InvSrcColor: return D3D12_BLEND_INV_SRC_COLOR;
        case BlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA;
        case BlendFactor::InvSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
        case BlendFactor::DstColor: return D3D12_BLEND_DEST_COLOR;
        case BlendFactor::InvDstColor: return D3D12_BLEND_INV_DEST_COLOR;
        case BlendFactor::DstAlpha: return D3D12_BLEND_DEST_ALPHA;
        case BlendFactor::InvDstAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
    }
    return D3D12_BLEND_ONE;
}

D3D12_BLEND_OP ToBlendOp(BlendOp op)
{
    switch (op)
    {
        case BlendOp::Add: return D3D12_BLEND_OP_ADD;
        case BlendOp::Subtract: return D3D12_BLEND_OP_SUBTRACT;
        case BlendOp::ReverseSubtract: return D3D12_BLEND_OP_REV_SUBTRACT;
        case BlendOp::Min: return D3D12_BLEND_OP_MIN;
        case BlendOp::Max: return D3D12_BLEND_OP_MAX;
    }
    return D3D12_BLEND_OP_ADD;
}

// TextureFormat -> DXGI_FORMAT，用于**渲染目标 / 深度 / 顶点属性**。
//
// 【曾经因为"只想着一件事"而出错】
// 这个函数最初叫 ToDXGIFormatForTarget，只列了渲染目标会用到的格式。
// 后来顶点属性也复用它，而 R32G32B32_FLOAT 没有 case ——
// 于是顶点布局里每个元素都变成 DXGI_FORMAT_UNKNOWN，
// PSO 创建返回 E_INVALIDARG，调试层才说出真正原因：
//     "Element[0]'s format (UNKNOWN) cannot be used with the Input Assembler."
//
// 【教训】一个"格式映射"函数必须覆盖**所有**会被用到的格式，
// 而缺 case 的默认分支返回 UNKNOWN 是**最危险的一种默认值**：
// 它不会编译失败，只会让上层拿到一个"看起来合法但无效"的值。
// 如果必须有 default，至少应该在那里报错。
DXGI_FORMAT ToDXGIFormat(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::R8_UNORM: return DXGI_FORMAT_R8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case TextureFormat::B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case TextureFormat::R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        case TextureFormat::R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
        case TextureFormat::R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case TextureFormat::R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case TextureFormat::R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
        // 【顶点属性常用，但纹理不支持】R32G32B32 在 D3D12 里不能作为
        // 纹理格式，却完全合法地用于 Input Assembler。它正是被我漏掉的那个。
        case TextureFormat::R32G32B32_FLOAT: return DXGI_FORMAT_R32G32B32_FLOAT;
        case TextureFormat::R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case TextureFormat::D32_FLOAT: return DXGI_FORMAT_D32_FLOAT;
        case TextureFormat::D24_UNORM_S8_UINT: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case TextureFormat::Unknown: return DXGI_FORMAT_UNKNOWN;
    }
    return DXGI_FORMAT_UNKNOWN;
}

// 语义名与格式的搭配校验。
//
// 【为什么值得单独写】"格式为 UNKNOWN"这一类错误在 PSO 创建时才暴露，
// 而那时调用栈已经很深。在装配输入布局的那一刻就检查，
// 报错能直接指出是哪个属性、什么语义。
bool ValidateVertexAttribute(const VertexAttribute& attr)
{
    if (attr.format == TextureFormat::Unknown)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] vertex attribute at location %u ('%s') has "
                     "TextureFormat::Unknown -- the Input Assembler cannot use it.\n"
                     "             Add a case to ToDXGIFormat for the format you meant.\n",
                     attr.location,
                     attr.semantic ? attr.semantic : "?");
        return false;
    }
    if (ToDXGIFormat(attr.format) == DXGI_FORMAT_UNKNOWN)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] vertex attribute at location %u ('%s'): format %s has no "
                     "DXGI mapping in ToDXGIFormat (missed case?).\n",
                     attr.location,
                     attr.semantic ? attr.semantic : "?",
                     ToString(attr.format));
        return false;
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────
// SamplerDesc -> D3D12_SAMPLER_DESC
//
// 【这张表里的两个坑，都是"语法对但语义不同"的类型】
//
// ① 过滤模式必须是**三个独立开关的组合**，不是一个枚举。
//    D3D12 用 D3D12_FILTER 的位掩码同时表达：
//      缩小过滤（1 bit）| 放大过滤（1 bit）| mip 过滤（2 bits）
//      比较模式（是否 shadow sampler）
//      各向异性（一个独立值）
//    而我们的 SamplerDesc 是 min/mag/mip 三个独立字段。合并时
//    **必须三个都看** —— 只按 min_filter 决定过滤是最常见的错误，
//    表现是"放大时糊、缩小时锐"这种只在特定视角下才明显的问题。
//
// ② AddressMode 的枚举值顺序与 D3D12 的**不一样**。
//    D3D12_TEXTURE_ADDRESS_MODE: WRAP=1, MIRROR=2, CLAMP=3, BORDER=4
//    我们的 SamplerDesc::AddressMode:  Wrap=0, Clamp, Border, Mirror
//    直接 static_cast 会把 Clamp 变成 MIRROR、Border 变成 CLAMP ——
//    编译通过、运行不报错，只是纹理在边缘处的行为不对。
//    这类错误的排查成本极高，所以这里逐值显式映射。
// ─────────────────────────────────────────────────────────────────
D3D12_FILTER ToD3D12Filter(SamplerDesc::Filter min_f,
                           SamplerDesc::Filter mag_f,
                           SamplerDesc::Filter mip_f,
                           bool is_comparison,
                           const char* sampler_name)
{
    // 各向异性只要三个里有一个是就生效 —— D3D12 没有"只对缩小各向异性"
    // 这种表达。
    if (min_f == SamplerDesc::Filter::Anisotropic || mag_f == SamplerDesc::Filter::Anisotropic ||
        mip_f == SamplerDesc::Filter::Anisotropic)
    {
        // D3D12_FILTER_ANISOTROPIC 内部就是"min/mag/mip 全线性 + 各向异性"。
        // 所以如果另外两个字段不是 Linear，那部分意图会被丢掉 ——
        // 报出来而不是假装满足。
        if (min_f != SamplerDesc::Filter::Linear || mag_f != SamplerDesc::Filter::Linear ||
            mip_f != SamplerDesc::Filter::Linear)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] sampler '%s': Anisotropic covers all three filters; "
                         "the non-Linear min/mag/mip values are ignored.\n",
                         sampler_name);
        }
        return is_comparison ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
    }

    const bool min_linear = (min_f == SamplerDesc::Filter::Linear);
    const bool mag_linear = (mag_f == SamplerDesc::Filter::Linear);
    const bool mip_linear = (mip_f == SamplerDesc::Filter::Linear);

    // ── 【这里有一个我一开始写错的地方，值得记下来】───────
    //
    // 我第一版按"min/mag/mip 三个 bool = 8 种组合"写了一张表，
    // 其中包含 D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_LINEAR。
    // **那个常量在 D3D12 里不存在。**
    //
    // D3D12_FILTER 的枚举只覆盖以下组合：
    //     MIN_MAG_MIP_POINT / _LINEAR
    //     MIN_MAG_POINT_MIP_LINEAR
    //     MIN_MAG_LINEAR_MIP_POINT
    //     MIN_LINEAR_MAG_MIP_POINT
    //     MIN_POINT_MAG_LINEAR_MIP_POINT
    //     MIN_LINEAR_MAG_POINT_MIP_POINT
    // （以及各向异性与比较版本）。缺的是
    //     MIN_POINT_MAG_LINEAR_MIP_LINEAR
    //     MIN_LINEAR_MAG_POINT_MIP_POINT
    // 这两种 —— 它们是"放大与 mip 同档、缩小不同档"的组合。
    //
    // 【为什么不能自己拼位掩码凑出来】
    // FILTER 的低位确实是编码的，理论上能拼。但微软文档明确不建议：
    // 未列出的组合在部分驱动上行为未定义。所以正确做法是
    // **明确报错并退化到最近的合法组合**，而不是静默拼一个
    // 可能在某些显卡上出错的值。
    //
    // 这个错误本身也有价值：它说明"三个独立字段"到"一个位掩码枚举"
    // 的映射不是双射 —— 抽象层允许表达的东西，比后端能表达的更多。
    // 这类"抽象更宽"的情形无法靠命名或文档消除，只能靠创建时报错。

    if (is_comparison)
    {
        if (min_linear && mag_linear && mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
        }
        if (min_linear && mag_linear && !mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
        }
        if (min_linear && !mag_linear && mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
        }
        if (min_linear && !mag_linear && !mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT;
        }
        if (!min_linear && mag_linear && !mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT;
        }
        if (!min_linear && !mag_linear && !mip_linear)
        {
            return D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        }
        // 剩下的两种是 D3D12 不存在的组合，见上面的说明。
        std::fprintf(stderr,
                     "[RHI][D3D12] sampler '%s': the combination min=%s mag=%s mip=%s has NO "
                     "D3D12 equivalent (the filter enum omits two of the twelve combinations). "
                     "Falling back to MIN_MAG_MIP_LINEAR.\n",
                     sampler_name,
                     ToString(min_f),
                     ToString(mag_f),
                     ToString(mip_f));
        return D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
    }

    if (min_linear && mag_linear && mip_linear)
    {
        return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    }
    if (min_linear && mag_linear && !mip_linear)
    {
        return D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    }
    if (min_linear && !mag_linear && mip_linear)
    {
        return D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
    }
    if (min_linear && !mag_linear && !mip_linear)
    {
        return D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT;
    }
    if (!min_linear && mag_linear && !mip_linear)
    {
        return D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT;
    }
    if (!min_linear && !mag_linear && !mip_linear)
    {
        return D3D12_FILTER_MIN_MAG_MIP_POINT;
    }
    std::fprintf(stderr,
                 "[RHI][D3D12] sampler '%s': the combination min=%s mag=%s mip=%s has NO "
                 "D3D12 equivalent (the filter enum omits two of the twelve combinations). "
                 "Falling back to MIN_MAG_MIP_LINEAR.\n",
                 sampler_name,
                 ToString(min_f),
                 ToString(mag_f),
                 ToString(mip_f));
    return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
}

D3D12_TEXTURE_ADDRESS_MODE ToD3D12AddressMode(SamplerDesc::AddressMode mode)
{
    // 【必须逐值映射，不能 cast】见上面的 ②。
    switch (mode)
    {
        case SamplerDesc::AddressMode::Wrap: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case SamplerDesc::AddressMode::Clamp: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case SamplerDesc::AddressMode::Border: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        case SamplerDesc::AddressMode::Mirror: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    }
    return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
}

D3D12_COMPARISON_FUNC ToD3D12SamplerCompare(SamplerDesc::CompareOp op)
{
    switch (op)
    {
        case SamplerDesc::CompareOp::None: return D3D12_COMPARISON_FUNC_ALWAYS;
        case SamplerDesc::CompareOp::Less: return D3D12_COMPARISON_FUNC_LESS;
        case SamplerDesc::CompareOp::LessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
        case SamplerDesc::CompareOp::Greater: return D3D12_COMPARISON_FUNC_GREATER;
        case SamplerDesc::CompareOp::GreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    }
    return D3D12_COMPARISON_FUNC_ALWAYS;
}

D3D12_SAMPLER_DESC ToD3D12SamplerDesc(const SamplerDesc& desc, const char* sampler_name)
{
    D3D12_SAMPLER_DESC out{};
    const bool is_comparison = (desc.compare != SamplerDesc::CompareOp::None);

    out.Filter = ToD3D12Filter(
        desc.min_filter, desc.mag_filter, desc.mip_filter, is_comparison, sampler_name);
    out.AddressU = ToD3D12AddressMode(desc.address_u);
    out.AddressV = ToD3D12AddressMode(desc.address_v);
    // 【address_w 在 2D 纹理上用不到，但必须填】
    // 留成 0 会得到一个语义未定义的描述符（0 不是任何合法枚举值）。
    out.AddressW = ToD3D12AddressMode(desc.address_w);
    out.MipLODBias = 0.0f;
    // 【只有 Filter 是 ANISOTROPIC 时 MaxAnisotropy 才被使用】
    // 非各向异性时它必须落在 [1,16]，填 0 会被调试层报错。
    out.MaxAnisotropy = (desc.max_anisotropy < 1.0f)  ? 1u
                      : (desc.max_anisotropy > 16.0f) ? 16u
                                                      : static_cast<UINT>(desc.max_anisotropy);
    out.ComparisonFunc = ToD3D12SamplerCompare(desc.compare);
    // 边框色只在 AddressMode::Border 时生效。用透明黑（全 0）——
    // "采样到纹理之外得到透明"是最符合直觉的选择，也让
    // "纹理没绑好"与"边缘采样"这两种情况在视觉上可区分。
    out.BorderColor[0] = 0.0f;
    out.BorderColor[1] = 0.0f;
    out.BorderColor[2] = 0.0f;
    out.BorderColor[3] = 0.0f;
    out.MinLOD = desc.min_lod;
    out.MaxLOD = desc.max_lod;
    return out;
}
}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 着色器
//
// D3D12 没有"着色器对象"这种东西 —— 编译好的 DXIL 字节码直接在
// CreateGraphicsPipelineState 时使用。所以这里的 CreateShader 只是
// 把字节码连同元数据存进池子，等建 PSO 时取出来。
//
// 【这个不对称值得记住】Vulkan 需要 VkShaderModule 对象；
// D3D12 不需要。抽象层用 ShaderHandle 抹平这个差异，
// 代价是 D3D12 侧"创建"几乎不做事。
// ─────────────────────────────────────────────────────────────────────
ShaderHandle D3D12Device::CreateShader(const ShaderDesc& desc)
{
    if (desc.bytecode == nullptr || desc.size == 0)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateShader: bytecode is empty\n");
        return {};
    }

    // 【跨后端误用要主动拦截】
    // 把 SPIR-V 传给 D3D12 后端是抽象层最该提前挡住的错误 ——
    // 否则它会一路走到 CreateGraphicsPipelineState 才失败，
    // 而那里的错误信息不会告诉你"你给错了字节码格式"。
    if (desc.format != ShaderBytecodeFormat::DXIL && desc.format != ShaderBytecodeFormat::DXBC)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateShader: bytecode format %d is not DXIL/DXBC. "
                     "This looks like SPIR-V meant for the Vulkan backend.\n",
                     static_cast<int>(desc.format));
        return {};
    }

    D3D12ShaderEntry entry;
    entry.stage = desc.stage;
    entry.format = desc.format;
    entry.bytecode.assign(static_cast<const uint8_t*>(desc.bytecode),
                          static_cast<const uint8_t*>(desc.bytecode) + desc.size);
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed>";
    return AddShader(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 绑定布局 -> root signature
//
// 这是 M3 最核心的翻译，逐段读一遍比看文档有用。
// ─────────────────────────────────────────────────────────────────────
PipelineLayoutHandle D3D12Device::CreatePipelineLayout(const PipelineLayoutDesc& desc)
{
    // ── ① 先把所有 set 展开成 D3D12_DESCRIPTOR_RANGE ───────────────
    //
    // 【为什么用连续内存的 vector 而不是一个个 new】
    // D3D12_ROOT_PARAMETER 里存的是**指向 range 数组的指针**，
    // 而 SerializeRootSignature 只在调用期间读它。用 vector 保证
    // 指针有效且生命周期覆盖整个序列化过程。
    // 曾经见过用局部数组导致悬垂指针的写法 —— 表现是随机的 root
    // signature 解析失败。
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> range_storage;
    std::vector<D3D12_ROOT_PARAMETER> parameters;
    std::vector<D3D12_STATIC_SAMPLER_DESC> static_samplers;

    range_storage.reserve(desc.sets.size());
    parameters.reserve(desc.sets.size() + desc.push_constants.size());

    for (const BindingSetDesc& set : desc.sets)
    {
        // D3D12 上每个 set 对应一个（可能拆成两个）descriptor table。
        // 先把 CBV/SRV/UAV 收一组，Sampler 收另一组 —— 它们不能混。
        std::vector<D3D12_DESCRIPTOR_RANGE> srv_ranges;
        std::vector<D3D12_DESCRIPTOR_RANGE> sampler_ranges;

        for (const BindingDesc& binding : set.bindings)
        {
            bool is_sampler = false;
            const D3D12_DESCRIPTOR_RANGE_TYPE range_type = ToRangeType(binding.type, is_sampler);

            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = range_type;
            range.NumDescriptors = binding.count;
            // set 就是 register space —— 这是抽象层的核心约定
            range.BaseShaderRegister = binding.binding;
            range.RegisterSpace = set.set;
            // 偏移量按描述符个数计。我们用 0（一个 range 从 binding 开始
            // 连续排布），因为抽象层不允许在同一个 binding 上叠加多个 range。
            range.OffsetInDescriptorsFromTableStart = 0;

            if (binding.count == kUnboundedArray && !m_caps.bindless)
            {
                // 无界数组需要 Binding Tier 3。降级到 1 而不是直接失败 ——
                // 但要让上层知道（M6 的 bindless 路径会读 caps.bindless）。
                std::fprintf(stderr,
                             "[RHI][D3D12] CreatePipelineLayout: set %u binding %u requests an "
                             "unbounded array but this device is Binding Tier %u (bindless=false). "
                             "Clamping to 1.\n",
                             set.set,
                             binding.binding,
                             m_caps.max_binding_tier);
                range.NumDescriptors = 1;
            }

            if (is_sampler)
            {
                sampler_ranges.push_back(range);
            }
            else
            {
                srv_ranges.push_back(range);
            }
        }

        // CBV/SRV/UAV 合并成**一个** table —— 这是关键的一步。
        //
        // 【为什么不一个 binding 一个 root parameter】
        // D3D12 的 root signature 总开销上限是 64 DWORD（D3D12_MAX_ROOT_COST）。
        // 一个 descriptor table 无论含多少个 range 都只占 1 DWORD，
        // 而一个 root parameter 单独放一个资源也要占 1 DWORD。
        // 把同一 set 的所有 range 合并进一个 table，是"为什么必须用
        // 描述符表"这个问题的直接答案。
        if (!srv_ranges.empty())
        {
            range_storage.push_back(std::move(srv_ranges));
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable.NumDescriptorRanges =
                static_cast<UINT>(range_storage.back().size());
            param.DescriptorTable.pDescriptorRanges = range_storage.back().data();
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameters.push_back(param);
        }

        // 采样器单独一个 table（不能与上面混）
        if (!sampler_ranges.empty())
        {
            range_storage.push_back(std::move(sampler_ranges));
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable.NumDescriptorRanges =
                static_cast<UINT>(range_storage.back().size());
            param.DescriptorTable.pDescriptorRanges = range_storage.back().data();
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameters.push_back(param);
        }
    }

    // ── ② push constant -> root constants ─────────────────────────
    //
    // 每 draw 变化的小数据走这里（世界矩阵、材质索引）。
    // 与描述符表正交：它是**命令列表状态**，不是描述符。
    for (const PushConstantRange& pc : desc.push_constants)
    {
        if (pc.size == 0 || (pc.size % 4) != 0)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] CreatePipelineLayout: push constant size %u must be "
                         "non-zero and a multiple of 4\n",
                         pc.size);
            return {};
        }

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        // 【这里和下面注释说的"不会撞"是错的，2026-09 实测撞过】
        //
        // 原文写的是"用 b0 之后的寄存器空间，避免与描述符表冲突"，
        // 但下面两行把 ShaderRegister 和 RegisterSpace **都写成了 0** ——
        // 而 root constants 的 `RegisterSpace` 在 D3D12 里**没有意义**
        // （它占的是扁平的 b 寄存器），所以它实际落在 `b0, space0`。
        //
        // 后果：着色器里任何 `register(b0, space0)` 的 CBV 都与它重叠，
        // `CreateRootSignature` 直接失败（hr=0x80070057），而错误信息
        // 只说"序列化失败"，不说是哪两个资源撞了。
        //
        // 修法不是改这里（RegisterSpace 改了也没用），而是**让出 b0**：
        // 本仓库把每帧常量缓冲放在 `register(b1, space0)`。见
        // `cube.vert.hlsl` 与 `scene_context.cpp` 的 `object_cb.binding = 1`。
        //
        // 教训：**"我加了一个避免冲突的字段"不等于"冲突被避免了"。**
        // 写了没被读的字段（这里 RegisterSpace）在本仓库已经出现过多次 ——
        // 而这一次它的代价是一小时的排查。
        param.Constants.ShaderRegister = 0;
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = pc.size / 4;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters.push_back(param);
    }

    // ── ③ 序列化 ─────────────────────────────────────────────────
    //
    // 【把真实填进去的内容打出来 —— 这条诊断解决了一次久查不出的问题】
    //
    // 起因：PSO 创建报
    //   "Shader sampler descriptor range (BaseShaderRegister=0,
    //    NumDescriptors=1, RegisterSpace=2) is not fully bound in root signature"
    // 我反复读建表的代码，每一行看起来都对 —— 而"读起来对"不是证据。
    //
    // 打印之后立刻看出：着色器声明的是 register(s0, space2)，
    // 而根签名里那条 sampler range 是 BaseShaderRegister=1
    // （因为抽象层的 binding=1 直接成了寄存器号）。
    // 两边对"编号"的理解不一致 —— 而这类问题**只能靠对比运行期数据发现**。
    //
    // 教训：**当"代码读起来没问题"与"运行时报错"冲突时，
    // 不要继续读代码，去看运行期的真实数据。** 读代码只能证明
    // "我以为它是什么"，打印才能证明"它实际是什么"。
    //
    // 平时只打一行摘要（每个 set 一条），避免刷屏；
    // 需要逐条核对时把它改成下面注释掉的那段详细版本。
    for (size_t pi = 0; pi < parameters.size(); ++pi)
    {
        const D3D12_ROOT_PARAMETER& p = parameters[pi];
        if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] root param[%zu]: type=%d\n",
                         pi,
                         static_cast<int>(p.ParameterType));
            continue;
        }
        std::fprintf(stderr, "[RHI][D3D12] root param[%zu]: descriptor table", pi);
        for (UINT ri = 0; ri < p.DescriptorTable.NumDescriptorRanges; ++ri)
        {
            const D3D12_DESCRIPTOR_RANGE& r = p.DescriptorTable.pDescriptorRanges[ri];
            // RangeType: 0=CBV 1=SRV 2=UAV 3=SAMPLER
            const char* kind = (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)     ? "CBV"
                             : (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)     ? "SRV"
                             : (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)     ? "UAV"
                             : (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) ? "Sampler"
                                                                                    : "?";
            std::fprintf(stderr,
                         "  [%s reg=%u count=%u space=%u]",
                         kind,
                         r.BaseShaderRegister,
                         r.NumDescriptors,
                         r.RegisterSpace);
        }
        std::fprintf(stderr, "\n");
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = static_cast<UINT>(parameters.size());
    rs_desc.pParameters = parameters.empty() ? nullptr : parameters.data();
    rs_desc.NumStaticSamplers = static_cast<UINT>(static_samplers.size());
    rs_desc.pStaticSamplers = static_samplers.empty() ? nullptr : static_samplers.data();
    // INPUT_ASSEMBLER_INPUT_LAYOUT 必须开：不开的话带顶点输入的 PSO
    // 会在创建时报 "root signature 与 PSO 不匹配"，而且不提示是标志问题。
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error_blob;
    const HRESULT hr =
        D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error_blob);
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreatePipelineLayout: serialize failed (hr=0x%08lX)\n",
                     static_cast<unsigned long>(hr));
        if (error_blob && error_blob->GetBufferSize() > 0)
        {
            // 序列化器给出的文本比 HRESULT 有用得多 —— 它会直接说
            // 哪个 parameter 有问题。
            std::fprintf(stderr,
                         "             %s\n",
                         static_cast<const char*>(error_blob->GetBufferPointer()));
        }
        return {};
    }

    D3D12PipelineLayoutEntry entry;
    const HRESULT create_hr = m_device->CreateRootSignature(
        0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&entry.root_signature));
    if (FAILED(create_hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRootSignature failed (hr=0x%08lX)\n",
                     static_cast<unsigned long>(create_hr));
        return {};
    }

    // 记下每个 set 对应的 root parameter 下标，绑定时要按它设
    // SetGraphicsRootDescriptorTable。
    entry.map = BuildParameterMap(desc);
    entry.push_constant_size = 0;
    for (const PushConstantRange& pc : desc.push_constants)
    {
        entry.push_constant_size += pc.size;
    }

    // 【原来这里判的是 desc.debug_name，现在改用 entry.name】
    // 差别是"调用方没给名字"时：原来整段跳过，对象完全没名字；
    // 现在拿到的是 entry.name 的兜底值 "<unnamed layout>"。
    // 这不是为了好看 —— 一个连兜底名字都没有的对象在调试层里
    // 会显示成 "Unnamed Object"，而"有名字但叫 unnamed"至少
    // 说明是我们创建的、而且没给它起名。
    // Vulkan 侧同步采用了这条规则（见 vulkan_pipeline.cpp）。
    if (m_caps.debug_layer_enabled)
    {
        entry.root_signature->SetName(WidenDebugName(entry.name.c_str()).c_str());
    }

    std::printf("[RHI][D3D12] pipeline layout created: %zu set(s), %zu push constant range(s), "
                "%u root parameter(s)\n",
                desc.sets.size(),
                desc.push_constants.size(),
                static_cast<unsigned>(parameters.size()));

    return AddPipelineLayout(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// set -> root parameter 下标映射
//
// 【必须与上面 CreatePipelineLayout 的压入顺序严格一致】
// 两段代码描述同一件事（一个 set 展开出几个 root parameter），
// 而编译器不会帮你检查这个不变量。所以：
//   - 两处都用同样的遍历顺序（每个 set 先 srv 后 sampler）；
//   - 这个函数紧挨着建布局的代码，改动时容易一起看到。
// 这是"用约定维持的一致性"，也是最容易腐烂的一类。真要彻底解决，
// 应该让建布局的代码直接调用本函数来驱动压入顺序 —— 留作后续重构。
// ─────────────────────────────────────────────────────────────────────
D3D12DeviceLayoutParameterMap D3D12Device::BuildParameterMap(const PipelineLayoutDesc& desc)
{
    D3D12DeviceLayoutParameterMap map;

    // ── 【这里修过一次真实的越界 bug，根因值得记下来】────────────
    //
    // 原来写的是：
    //     map.srv.assign(desc.sets.size(), 0xFFFFFFFFu);
    //     ...
    //     map.srv[set_i] = parameter_index++;      // set_i 是**位置**
    //
    // 而 map 的文档（见 d3d12_device.hpp）写的是"**set 值** -> root parameter"。
    // 两者只有在"set 号恰好等于位置"时才一致，也就是**必须从 0 开始连续**。
    //
    // 症状：cube 探针只用 set 0，一直正常。纹理探针改用 set 2
    // （kMaterial，语义上确实是"每材质"该放的位置），于是：
    //     map.srv 只有 1 个元素（因为 desc.sets 只有 1 项）
    //     CreateBindGroup 检查 desc.set(2) >= map.srv.size()(1) -> 拒绝
    // 报错信息是 "set 2 is out of range for this layout" ——
    // 而 layout 里明明就有 set 2，这句话把排查方向完全带偏了。
    //
    // 修法：让实现符合文档 —— 按 set 值索引，并额外记下"哪些 set 存在"。
    // 这样空洞的 set 号（0, 2）也能正确工作，而 set 0/1/2/3 的分区约定
    // 本来就是"按更新频率分区"，中间空一个是很自然的用法。
    //
    // 【为什么不能靠"要求 set 号连续"绕过去】
    // 那等于把"必须用 set 0/1/2"这条限制塞进接口语义，而它没有任何
    // 图形 API 层面的理由 —— D3D12 用 RegisterSpace 表达 set，
    // Vulkan 用 set 号，两边都允许空洞。限制它只会让上层的分区约定
    // （frame/pass/material/bindless）无法按语义命名。
    uint32_t max_set = 0;
    for (const BindingSetDesc& set_desc : desc.sets)
    {
        max_set = (set_desc.set > max_set) ? set_desc.set : max_set;
    }
    const size_t slot_count = desc.sets.empty() ? 0 : static_cast<size_t>(max_set) + 1;

    map.srv.assign(slot_count, 0xFFFFFFFFu);
    map.sampler.assign(slot_count, 0xFFFFFFFFu);
    map.present.assign(slot_count, false);

    uint32_t parameter_index = 0;
    for (const BindingSetDesc& set_desc : desc.sets)
    {
        const size_t slot = static_cast<size_t>(set_desc.set);
        if (slot >= slot_count)
        {
            continue;  // 不可能发生（slot_count 由 max_set 推出），保险起见
        }

        bool has_srv = false;
        bool has_sampler = false;
        for (const BindingDesc& binding : set_desc.bindings)
        {
            if (binding.type == BindingType::Sampler)
            {
                has_sampler = true;
            }
            else
            {
                has_srv = true;
            }
        }

        // 【两个 set 声明了同一个 set 号怎么办】
        // 那是调用方的错误，而且是很隐蔽的错误：后一个会覆盖前一个的
        // root parameter 映射，表现是"某些绑定莫名失效"。这里直接报出来。
        if (map.present[slot])
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] CreatePipelineLayout: set %u is declared more than once. "
                         "The later declaration overwrites the earlier one's root parameter "
                         "mapping; only one of them can work.\n",
                         set_desc.set);
        }
        map.present[slot] = true;

        if (has_srv)
        {
            map.srv[slot] = parameter_index++;
        }
        if (has_sampler)
        {
            map.sampler[slot] = parameter_index++;
        }
    }

    if (!desc.push_constants.empty())
    {
        map.push_constant = parameter_index++;
    }
    return map;
}

// ─────────────────────────────────────────────────────────────────────
// 句柄池访问器（M3 的简单版本）
// ─────────────────────────────────────────────────────────────────────
ShaderHandle D3D12Device::AddShader(D3D12ShaderEntry&& entry)
{
    // 池负责分配槽位与世代
    return m_shaders.Allocate(std::move(entry));
    // generation 固定为 1：M3 阶段池子只增不减，所以"释放后再用"检测不到。
    // M4 的 ResourcePool<T> 会补上 generation 递增与悬垂句柄断言。
}

PipelineLayoutHandle D3D12Device::AddPipelineLayout(D3D12PipelineLayoutEntry&& entry)
{
    // 池负责分配槽位与世代
    return m_pipeline_layouts.Allocate(std::move(entry));
}

PipelineHandle D3D12Device::AddPipeline(D3D12PipelineEntry&& entry)
{
    // 【顺序很重要：先取 hash，再 move entry】
    // content_hash 在 entry 里，而 Allocate 会把 entry 移动走 ——
    // 先 move 再读 hash 会读到移动后的空值，于是 PSO 永远进不了缓存，
    // 表现是"每帧都重新编译 PSO"（每个 PSO 可能 100ms 级开销）。
    //
    // 这个顺序在本次改造里差点被破坏：机械替换把 return 提到了
    // 缓存登记之前，缓存写入成了不可达代码。编译器只报"index 未定义"，
    // 而**真正的问题是 PSO 缓存静默失效** —— 报错位置与危害位置不一致。
    const uint64_t hash = entry.content_hash;

    const PipelineHandle handle = m_pipelines.Allocate(std::move(entry));
    if (hash != 0)
    {
        m_pipeline_cache[hash] = handle;
    }
    return handle;
}

D3D12ShaderEntry* D3D12Device::GetShaderEntry(ShaderHandle handle)
{
    if (m_shaders.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_shaders.Get(handle);
}

D3D12PipelineLayoutEntry* D3D12Device::GetPipelineLayoutEntry(PipelineLayoutHandle handle)
{
    if (m_pipeline_layouts.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_pipeline_layouts.Get(handle);
}

D3D12PipelineEntry* D3D12Device::GetPipelineEntry(PipelineHandle handle)
{
    if (m_pipelines.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_pipelines.Get(handle);
}

// ─────────────────────────────────────────────────────────────────────
// PSO 创建
//
// 【本函数真正的重点不是"能出三角形"，而是缓存与数量控制】
//
// 官方文档给出的量级：*"generating a new PSO on-demand can take
// 100 or more milliseconds"*，而 PSO 编译超过 **20ms** 就判定为卡顿
// （r.PSO.RuntimeCreationHitchThreshold）。
//
// 所以这里的结构是：先用 RenderPipelineDesc 的全部字段算一个 hash，
// 命中就返回已有句柄；未命中才真建，并累计耗时供 --dump-psos 输出。
// 目标是把整帧 PSO 数量控制在两位数。
// ─────────────────────────────────────────────────────────────────────
namespace
{
// FNV-1a 64 位。选它是因为实现短、无依赖、分布够用 ——
// 这里只需要"内容不同则 hash 不同"的工程保证，不需要密码学强度。
void HashCombine(uint64_t& hash, uint64_t value)
{
    constexpr uint64_t kOffset = 1469598103934665603ull;
    constexpr uint64_t kPrime = 1099511628211ull;
    hash ^= value;
    hash *= kPrime;
    (void)kOffset;
}

void HashCombine(uint64_t& hash, const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i)
    {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
}
}  // namespace

PipelineHandle D3D12Device::CreateRenderPipeline(const RenderPipelineDesc& desc)
{
    if (!desc.IsValid())
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline: desc is invalid.\n"
                     "             Needs a valid layout, valid VS and PS handles, and at least\n"
                     "             one color target format.\n");
        return {};
    }

    D3D12ShaderEntry* vs = GetShaderEntry(desc.vs);
    D3D12ShaderEntry* ps = GetShaderEntry(desc.ps);
    D3D12PipelineLayoutEntry* layout = GetPipelineLayoutEntry(desc.layout);
    if (vs == nullptr || ps == nullptr || layout == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateRenderPipeline: a handle does not resolve\n");
        return {};
    }

    // ── 主动校验着色器阶段 ────────────────────────────────────────
    //
    // 把像素着色器当顶点着色器传进管线，画出的东西是错的，
    // 而调试层不会报 —— 因为从 D3D12 角度看，字节码是合法的。
    // 这类错误只能靠我们自己拦。
    if (vs->stage != ShaderStage::Vertex)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline: 'vs' handle is not a vertex shader\n");
        return {};
    }
    if (ps->stage != ShaderStage::Pixel)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline: 'ps' handle is not a pixel shader\n");
        return {};
    }

    // ── 两个"这个引擎还不支持"的字段：Vulkan 侧一直拒绝，D3D12 侧一直接受 ──
    //
    // Vulkan 对这两个字段是**硬拒绝**，因为它那边根本没有实现：
    //     rasterizationSamples 写死 VK_SAMPLE_COUNT_1_BIT
    //     模板测试完全没有实现
    // 而 D3D12 侧是**照单全收**：`pso_desc.SampleDesc = {desc.sample_count, 0}`
    // 与 `StencilEnable = stencil_enable`，然后把它建出来。
    //
    // 【为什么"接受"反而是错的，而不是"能力更强"】
    // 因为在这个引擎里这两条路走不通，跟后端能力无关：
    //   * 全项目的纹理与后备缓冲都是 `SampleDesc{1, 0}` / `VK_SAMPLE_COUNT_1_BIT`，
    //     一张 1x 的渲染目标配一个 4x 的 PSO —— D3D12 会在**绘制时**失败，
    //     报一句与创建点毫无关系的错。
    //   * 深度格式只有 D32_FLOAT（没有模板分量），
    //     给一个没有模板的 DSV 开模板测试同样在绘制时才炸。
    //
    // 也就是说：D3D12 建得出这个 PSO，但**没人能拿它画出东西来**。
    // 于是抽象层取严的那一边 —— 与 BufferUsage（缺陷 34）、
    // pass 内拷贝（第七节）是同一条原则：
    // **只要有一个后端表达不了，宽松就不是抽象层能承诺的东西。**
    if (desc.sample_count != 1)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline: sample_count=%u requested but only 1 is "
                     "supported (every texture and back buffer in this engine is single-sampled, "
                     "so such a PSO could not be drawn with). Vulkan refuses this too.\n",
                     desc.sample_count);
        return {};
    }
    if (desc.depth_stencil.stencil_enable)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline: stencil_enable requested but stencil is "
                     "not implemented (the only depth format is D32_FLOAT, which has no stencil "
                     "component). Vulkan refuses this too.\n");
        return {};
    }

    // ── 缓存键 ───────────────────────────────────────────────────
    //
    // 刻意把**每一个影响 PSO 的字段**都混进来。少混一个就会在参数
    // 不同时复用错误的 PSO，而症状是"画面偶尔不对"——最难查的一类。
    // 顶点布局的每个属性、每个 RT 格式、每个固定功能状态都要算。
    uint64_t hash = 1469598103934665603ull;
    HashCombine(hash, desc.layout.index);
    HashCombine(hash, desc.layout.generation);
    HashCombine(hash, desc.vs.index);
    HashCombine(hash, desc.ps.index);
    HashCombine(hash, desc.vertex_layout.stride);
    for (const VertexAttribute& attr : desc.vertex_layout.attributes)
    {
        HashCombine(hash, attr.location);
        HashCombine(hash, attr.offset);
        HashCombine(hash, static_cast<uint64_t>(attr.format));
    }
    HashCombine(hash, desc.color_count);
    for (uint32_t i = 0; i < desc.color_count; ++i)
    {
        HashCombine(hash, static_cast<uint64_t>(desc.color_formats[i]));
    }
    HashCombine(hash, static_cast<uint64_t>(desc.depth_format));
    HashCombine(hash, desc.sample_count);
    HashCombine(hash, static_cast<uint64_t>(desc.raster.cull_mode));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.fill_mode));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.front_face));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.depth_clip_enable));
    // 【深度偏移三个字段以前没有进哈希，而它们在下面确实被用到了】
    //
    // 这一条是本批最严重的一个缺陷：PSO 缓存**只按这个哈希查表**，
    // 命中就直接返回句柄，**不做完整描述符比对**（Vulkan 侧有
    // `m_pipelines.Matches(...)` 兜一层，D3D12 侧没有）。
    // 于是两个只差 depth_bias 的管线会算出同一个键 ——
    // 第二次请求拿回第一个的 PSO，深度偏移静默失效。
    // 症状是阴影贴图的深度偏移没了（阴影痤疮），而**不报任何错**。
    HashCombine(hash, static_cast<uint64_t>(desc.raster.depth_bias));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.depth_bias_clamp));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.slope_scaled_depth_bias));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_test_enable));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_write_enable));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_compare));
    // 【同一个原因：stencil_enable 在下面被写进 PSO，却没进哈希】
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.stencil_enable));
    for (uint32_t i = 0; i < desc.color_count; ++i)
    {
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].enable));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].src_color));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].dst_color));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].write_mask));
    }

    const auto cached = m_pipeline_cache.find(hash);
    if (cached != m_pipeline_cache.end())
    {
        ++m_pipeline_stats.cache_hit_count;
        return cached->second;
    }

    // ── 未命中：真正创建 ─────────────────────────────────────────
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = layout->root_signature.Get();
    pso_desc.VS = {vs->bytecode.data(), vs->bytecode.size()};
    pso_desc.PS = {ps->bytecode.data(), ps->bytecode.size()};

    // 顶点输入布局
    std::vector<D3D12_INPUT_ELEMENT_DESC> input_elements;
    input_elements.reserve(desc.vertex_layout.attributes.size());

    // 【公共层的校验先跑，D3D12 也一样】
    //
    // 这一条在 D3D12 上**查不出任何 D3D12 的错误** ——
    // 它忽略 location，两个属性都是 0 照样工作。
    // 在这里跑它的理由是：让两个后端对同一份描述给出**一致的裁决**。
    // 如果只有 Vulkan 拒绝，调用方会得到"这个描述在 D3D12 上行、
    // 在 Vulkan 上不行"的结论 —— 而那正是抽象层承诺不会发生的事。
    //
    // 换句话说：**这条校验保护的是抽象层的承诺，不是 D3D12 的正确性。**
    // 一个后端独有的校验会让"跨后端一致"变成一句空话。
    if (const char* why = desc.vertex_layout.ValidateLocationUniqueness())
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateRenderPipeline('%s'): %s. D3D12 ignores location "
                     "(it uses SemanticName + SemanticIndex), so this would work here -- but it "
                     "fails on Vulkan, and the abstract layer must not accept a descriptor that "
                     "only one backend can use.\n",
                     desc.debug_name ? desc.debug_name : "?",
                     why);
        return {};
    }

    for (const VertexAttribute& attr : desc.vertex_layout.attributes)
    {
        if (!ValidateVertexAttribute(attr))
        {
            return {};
        }

        D3D12_INPUT_ELEMENT_DESC element{};
        // SemanticName 必须与 HLSL 里声明的语义名一致。
        // 语义名缺省为 TEXCOORD —— 那只是"总得填点什么"的兜底，
        // 真实用法一律显式给出（POSITION / TEXCOORD / COLOR / NORMAL…）。
        element.SemanticName = attr.semantic ? attr.semantic : "TEXCOORD";
        // 【必须用 semantic_index，不能用 location】
        // 见 VertexAttribute 的说明：location 是输入签名的位置，
        // semantic_index 才是 HLSL 语义里的那个编号。
        // 第二个输入是 TEXCOORD0 而其 location 可能是 1 ——
        // 把 location 当语义索引会得到一个"签名不匹配"的报错，
        // 而那句报错会把人引向着色器侧。
        element.SemanticIndex = attr.semantic_index;
        element.Format = ToDXGIFormat(attr.format);
        element.InputSlot = 0;
        element.AlignedByteOffset = attr.offset;
        element.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        element.InstanceDataStepRate = 0;

        input_elements.push_back(element);
    }
    pso_desc.InputLayout = {input_elements.empty() ? nullptr : input_elements.data(),
                            static_cast<UINT>(input_elements.size())};

    for (uint32_t i = 0; i < desc.color_count && i < 8; ++i)
    {
        pso_desc.RTVFormats[i] = ToDXGIFormat(desc.color_formats[i]);
    }
    pso_desc.NumRenderTargets = desc.color_count;
    pso_desc.DSVFormat = ToDXGIFormat(desc.depth_format);
    pso_desc.SampleDesc = {desc.sample_count, 0};
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.NodeMask = 0;
    // 我们的抽象层只画三角形列表。拓扑类型是 PSO 的一部分，
    // 而具体拓扑（TRIANGLELIST / STRIP）是命令列表状态（IASetPrimitiveTopology）。
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

    pso_desc.RasterizerState.FillMode = (desc.raster.fill_mode == FillMode::Wireframe)
                                          ? D3D12_FILL_MODE_WIREFRAME
                                          : D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = ToCullMode(desc.raster.cull_mode);
    pso_desc.RasterizerState.FrontCounterClockwise =
        (desc.raster.front_face == FrontFace::CounterClockwise);
    pso_desc.RasterizerState.DepthBias = desc.raster.depth_bias;
    pso_desc.RasterizerState.DepthBiasClamp = desc.raster.depth_bias_clamp;
    pso_desc.RasterizerState.SlopeScaledDepthBias = desc.raster.slope_scaled_depth_bias;
    pso_desc.RasterizerState.DepthClipEnable = desc.raster.depth_clip_enable ? TRUE : FALSE;
    pso_desc.RasterizerState.MultisampleEnable = FALSE;
    pso_desc.RasterizerState.AntialiasedLineEnable = FALSE;
    pso_desc.RasterizerState.ForcedSampleCount = 0;
    pso_desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    pso_desc.BlendState.AlphaToCoverageEnable = FALSE;
    pso_desc.BlendState.IndependentBlendEnable = FALSE;
    for (uint32_t i = 0; i < 8; ++i)
    {
        const BlendState& src = desc.blend[i];
        auto& dst = pso_desc.BlendState.RenderTarget[i];
        dst.BlendEnable = src.enable ? TRUE : FALSE;
        dst.LogicOpEnable = FALSE;
        dst.SrcBlend = ToBlend(src.src_color);
        dst.DestBlend = ToBlend(src.dst_color);
        dst.BlendOp = ToBlendOp(src.color_op);
        dst.SrcBlendAlpha = ToBlend(src.src_alpha);
        dst.DestBlendAlpha = ToBlend(src.dst_alpha);
        dst.BlendOpAlpha = ToBlendOp(src.alpha_op);
        dst.LogicOp = D3D12_LOGIC_OP_NOOP;
        dst.RenderTargetWriteMask = src.write_mask;
    }

    pso_desc.DepthStencilState.DepthEnable = desc.depth_stencil.depth_test_enable ? TRUE : FALSE;
    pso_desc.DepthStencilState.DepthWriteMask = desc.depth_stencil.depth_write_enable
                                                  ? D3D12_DEPTH_WRITE_MASK_ALL
                                                  : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso_desc.DepthStencilState.DepthFunc = ToComparisonFunc(desc.depth_stencil.depth_compare);
    pso_desc.DepthStencilState.StencilEnable = desc.depth_stencil.stencil_enable ? TRUE : FALSE;
    pso_desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    pso_desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    pso_desc.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    pso_desc.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pso_desc.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    pso_desc.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pso_desc.DepthStencilState.BackFace = pso_desc.DepthStencilState.FrontFace;

    D3D12PipelineEntry entry;
    const auto create_start = std::chrono::steady_clock::now();
    const HRESULT hr =
        m_device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&entry.pipeline_state));
    const auto create_end = std::chrono::steady_clock::now();

    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateGraphicsPipelineState failed (hr=0x%08lX)\n",
                     static_cast<unsigned long>(hr));
        // 【必须读调试层】E_INVALIDARG 本身不说明原因 ——
        // 真正的原因（输入布局与着色器签名不匹配、格式非法……）
        // 只在 InfoQueue 里。不读它就只能靠猜。
        DumpDebugMessages("CreateGraphicsPipelineState");
        return {};
    }

    entry.layout = desc.layout;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed>";
    entry.content_hash = hash;
    entry.first_used_frame = m_absolute_frame;

    const uint64_t elapsed_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(create_end - create_start).count());

    if (m_caps.debug_layer_enabled)
    {
        // 与上面的 root signature 同一处改动：改用 entry.name 并走
        // 正确的 UTF-8 -> UTF-16 转换。见 d3d12_translate.hpp。
        entry.pipeline_state->SetName(WidenDebugName(entry.name.c_str()).c_str());
    }

    ++m_pipeline_stats.created_count;
    m_pipeline_stats.total_create_ms += elapsed_ms;

    // 超过 20ms 就值得警惕 —— 这是 Epic 官方文档里判定"卡顿"的阈值。
    if (elapsed_ms >= 20)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] WARNING: PSO creation took %llu ms (hitch threshold is 20 ms) "
                     "for '%s'. Consider precaching it during load.\n",
                     static_cast<unsigned long long>(elapsed_ms),
                     entry.name.c_str());
    }

    return AddPipeline(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// BindGroup -> 描述符
//
// 【这是把 BindingSetDesc 的 binding 号落到具体描述符槽位的一步】
//
// 布局那边已经确定：set N 对应 register space N，binding M 就是
// register M。这里做的是**填描述符**：把资源写进堆里对应的槽位。
//
// 【一个必须遵守的约定：描述符顺序必须与 root signature 里
//   descriptor range 的顺序一致】
// D3D12 的 descriptor table 是一个连续区间，着色器按 range 声明
// 逐个取用。所以填描述符时不能按 items 的顺序随便填，必须按
// layout 里 binding 的顺序 —— 否则着色器读到的是别的资源的描述符，
// 而且完全不会报错。
//
// 这里的做法：为每个 item 在描述符堆里**按 binding 升序**排布。
// 教学阶段约定 bindings 在 set 内是连续且从 0 开始的，所以
// binding 号就是带内下标。
// ─────────────────────────────────────────────────────────────────────
BindGroupHandle D3D12Device::CreateBindGroup(const BindGroupDesc& desc)
{
    D3D12PipelineLayoutEntry* layout = GetPipelineLayoutEntry(desc.layout);
    if (layout == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateBindGroup: invalid layout handle\n");
        return {};
    }
    if (desc.set >= layout->map.srv.size() || !layout->map.present[desc.set])
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateBindGroup: set %u is not declared in this layout "
                     "(highest declared set is %zu). A layout must declare every set it will "
                     "be given a bind group for.\n",
                     desc.set,
                     layout->map.srv.size() == 0 ? 0 : layout->map.srv.size() - 1);
        return {};
    }

    // 按类型分成两组：CBV/SRV/UAV 与 Sampler 必须进不同的堆
    std::vector<const BindGroupItem*> srv_items;
    std::vector<const BindGroupItem*> sampler_items;
    for (const BindGroupItem& item : desc.items)
    {
        if (item.type == BindingType::Sampler)
        {
            sampler_items.push_back(&item);
        }
        else
        {
            srv_items.push_back(&item);
        }
    }

    // 【按 binding 升序排布】见函数头的说明 —— 顺序错了不会报错，
    // 只会让着色器读到别的资源。
    const auto by_binding = [](const BindGroupItem* a, const BindGroupItem* b)
    {
        return a->binding < b->binding;
    };
    std::sort(srv_items.begin(), srv_items.end(), by_binding);
    std::sort(sampler_items.begin(), sampler_items.end(), by_binding);

    D3D12BindGroupEntry entry;
    entry.set = desc.set;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed bind group>";

    // ── CBV/SRV/UAV ──────────────────────────────────────────────
    if (!srv_items.empty())
    {
        entry.srv_range = m_descriptor_allocator.AllocatePersistentCbvSrvUav(
            static_cast<uint32_t>(srv_items.size()));
        if (!entry.srv_range.IsValid())
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateBindGroup: descriptor allocation failed\n");
            return {};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE handle = entry.srv_range.cpu;
        const uint32_t increment =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        for (const BindGroupItem* item : srv_items)
        {
            // ── 纹理：CreateShaderResourceView ────────────────────
            //
            // 【SRV 与 CBV 的一个关键差别：状态】
            // CBV 不关心缓冲处于什么状态（常量缓冲创建即可读）。
            // SRV 关心：纹理必须处于 PIXEL_SHADER_RESOURCE /
            // NON_PIXEL_SHADER_RESOURCE 状态才能被采样。
            //
            // 这里**不自动转换**，而是校验并报错。理由与整个同步设计的
            // 取向一致：自动纠正会让调用方永远不知道屏障的存在，
            // 而写错了也不会被发现。见 device.hpp 关于 current_state 的说明。
            if (item->type == BindingType::SampledTexture)
            {
                D3D12TextureEntry* tex = GetTextureEntry(item->texture);
                if (tex == nullptr || tex->resource == nullptr)
                {
                    // 【原来这里只打印然后 continue —— 现在改成让整个调用失败】
                    //
                    // continue 的后果比"少写一个描述符"严重得多：描述符堆的
                    // 内存**不会清零**，而每帧的分配区是复用的 ——
                    // 于是那个槽位里留着的是**上一帧某个别的资源**的描述符。
                    // 着色器会稳定地采样到一张完全无关的纹理，
                    // 而画面看起来"有内容"，只是不对。
                    //
                    // Vulkan 侧对同一个错误是**让整个 CreateBindGroup 失败**
                    // （返回无效句柄）。两个后端必须一致，而且取严的那一边。
                    std::fprintf(stderr,
                                 "[RHI][D3D12] CreateBindGroup: binding %u has an invalid texture. "
                                 "Failing the whole call rather than leaving the descriptor slot "
                                 "untouched -- an untouched slot still holds the previous frame's "
                                 "descriptor, so the shader would read an unrelated resource.\n",
                                 item->binding);
                    return {};
                }

                if (tex->state != ResourceState::ShaderResource)
                {
                    std::fprintf(stderr,
                                 "[RHI][D3D12] CreateBindGroup: texture '%s' is in state %s, "
                                 "not ShaderResource. Sample it only after "
                                 "Transition(..., ShaderResource, ...).\n",
                                 tex->name.c_str(),
                                 ToString(tex->state));
                    // 报错但仍然写入描述符：一个"状态可能不对但内容正确"的
                    // SRV 比一个空描述符更容易看出问题（空描述符会让着色器
                    // 稳定读到 0，那看起来像"纹理是黑的"，指向完全错误的方向）。
                }

                // 教学阶段只做 2D 单 mip 单层 —— 与 CreateTexture 的取舍一致。
                // 【Format 必须显式写出来吗】不写（DXGI_FORMAT_UNKNOWN）时
                // D3D12 会采用资源的格式，但**sRGB 与 UNORM 的取舍会在
                // 这里定型**：如果纹理是 sRGB 格式而你想在着色器里拿到线性值，
                // 就必须在这里指定一个 _UNORM 的格式让它做转换。
                // 现在保持"与资源同格式"，把 sRGB 处理留给 M6 的材质系统 ——
                // 那是一个必须整条链路一起决定的事（采样器、混合、输出编码），
                // 在这里单独做一半会造成更难查的错误。
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = tex->info.format == TextureFormat::Unknown
                               ? DXGI_FORMAT_UNKNOWN
                               : ToDXGIFormat(tex->info.format);
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Texture2D.MostDetailedMip = 0;
                srv.Texture2D.MipLevels = tex->info.mip_levels > 0 ? tex->info.mip_levels : 1;
                srv.Texture2D.PlaneSlice = 0;
                srv.Texture2D.ResourceMinLODClamp = 0.0f;

                m_device->CreateShaderResourceView(tex->resource.Get(), &srv, handle);
                handle.ptr += increment;
                continue;
            }

            ID3D12Resource* resource = ResolveResource(item->buffer);
            if (item->type != BindingType::UniformBuffer)
            {
                // 【还剩下什么会走到这里】
                // StorageBuffer（结构化缓冲）与 StorageTexture（UAV）。
                // 它们要 CreateUnorderedAccessView，而 UAV 牵涉到
                // "资源必须处于 UNORDERED_ACCESS 状态"与"UAV barrier"
                // （读写同一资源时的额外同步），是 M6 计算着色器的事。
                //
                // 【为什么是失败而不是"留空"】与上面无效纹理那一条同一个理由：
                // 留空等于留着上一帧的描述符，着色器读到的是别的资源。
                // Vulkan 侧对"这个绑定类型没实现"同样是让整个调用失败。
                std::fprintf(stderr,
                             "[RHI][D3D12] CreateBindGroup: binding type %d is not implemented yet "
                             "(only UniformBuffer and SampledTexture). Failing the call rather "
                             "than binding %u to a stale descriptor.\n",
                             static_cast<int>(item->type),
                             item->binding);
                return {};
            }

            if (resource == nullptr)
            {
                std::fprintf(stderr,
                             "[RHI][D3D12] CreateBindGroup: binding %u has an invalid buffer. "
                             "Failing the call rather than leaving a stale descriptor.\n",
                             item->binding);
                return {};
            }

            const D3D12BufferEntry* buffer_entry = GetBufferEntry(item->buffer);
            uint64_t size = (item->size != 0) ? item->size : (buffer_entry->size - item->offset);

            // 常量缓冲的 size 必须是 256 的倍数吗？不是 —— 但**起始偏移**
            // 必须是 256 的倍数（D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT）。
            // 这一点决定了每帧常量环缓冲的分配策略。
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
            cbv.BufferLocation = resource->GetGPUVirtualAddress() + item->offset;
            cbv.SizeInBytes = static_cast<UINT>(size);
            m_device->CreateConstantBufferView(&cbv, handle);

            handle.ptr += increment;
        }
    }

    // ── Sampler ──────────────────────────────────────────────────
    if (!sampler_items.empty())
    {
        entry.sampler_range = m_descriptor_allocator.AllocatePersistentSampler(
            static_cast<uint32_t>(sampler_items.size()));
        if (!entry.sampler_range.IsValid())
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateBindGroup: sampler allocation failed\n");
            return {};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE handle = entry.sampler_range.cpu;
        const uint32_t increment =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        for (const BindGroupItem* item : sampler_items)
        {
            D3D12SamplerEntry* sampler = GetSamplerEntry(item->sampler);
            if (sampler == nullptr)
            {
                // 与无效纹理/缓冲同一处改动、同一个理由：留空等于留着
                // 上一帧的描述符，着色器会采样到一张无关的纹理。
                std::fprintf(stderr,
                             "[RHI][D3D12] CreateBindGroup: binding %u has an invalid sampler. "
                             "Failing the call rather than leaving a stale descriptor.\n",
                             item->binding);
                return {};
            }

            // 【注意这里是 ID3D12Device::CreateSampler，不是 RHI 的 CreateSampler】
            // 同名但是两件事：RHI 的那个"创建"一个采样器句柄（在 D3D12 上
            // 只是登记 desc，见 D3D12SamplerEntry 的说明）；这个才是把
            // D3D12_SAMPLER_DESC 真的写进采样器描述符堆。
            //
            // 两者在 D3D12 上必须分开，因为描述符的位置取决于"哪个 BindGroup
            // 引用它"，而一个采样器可以被多个 BindGroup 引用 ——
            // 描述符因此必须每个 BindGroup 写一份，句柄却只有一个。
            //
            // 写法上也要注意：m_device 是 ID3D12Device*（命名容易误导），
            // 而 GetSamplerEntry 是 RHI D3D12Device 的成员 ——
            // 两者不能混用。这里 m_device 是对的，上面 GetSamplerEntry 没有前缀。
            const D3D12_SAMPLER_DESC native_desc =
                ToD3D12SamplerDesc(sampler->desc, sampler->name.c_str());
            m_device->CreateSampler(&native_desc, handle);
            handle.ptr += increment;
        }
    }

    if (m_caps.debug_layer_enabled)
    {
        // 描述符本身不能命名，但记下名字便于日志排查
    }

    return AddBindGroup(std::move(entry));
}

BindGroupHandle D3D12Device::AddBindGroup(D3D12BindGroupEntry&& entry)
{
    // 池负责分配槽位与世代
    return m_bind_groups.Allocate(std::move(entry));
}

D3D12BindGroupEntry* D3D12Device::GetBindGroupEntry(BindGroupHandle handle)
{
    if (m_bind_groups.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_bind_groups.Get(handle);
}

}  // namespace Daedalus::RHI
