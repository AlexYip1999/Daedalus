//
// Vulkan 后端：采样器
//
// 【为什么采样器值得一个自己的文件，而不是留在 vulkan_device.cpp】
//
// 与 buffer / texture / pipeline / bind_group 同一个理由：**每一组
// 内部有一个共同的主题**。采样器的主题是"把抽象层的采样意图翻译成
// Vulkan 的形状"，而那个翻译有四处容易写错的地方（见
// vulkan_translate.hpp 里那四张表的说明）。
//
// 【VkSampler 是本后端最后一个"独立"的资源对象】
// 它不需要描述符集、不需要管线、不需要交换链 —— 只要 VkDevice。
// 这一点与 D3D12 形成真实对照：
//   Vulkan：VkSampler 是对象，CreateSampler 直接建它。
//   D3D12 ：没有采样器对象，只有"采样器描述符"，
//           必须等描述符堆与 BindGroup 就位才能落地。
// 也就是说**同一个抽象接口在两个后端上的可实现顺序不同**，
// 而抽象层的接口形状不该因此改变 —— 两边各自按自己的顺序落地。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"
#include "runtime/render/rhi/vulkan/vulkan_translate.hpp"

#include <cstdio>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 翻译表（四张，逐一说明见 vulkan_translate.hpp）
// ─────────────────────────────────────────────────────────────────────

VkFilter ToVkFilter(SamplerDesc::Filter filter)
{
    switch (filter)
    {
        case SamplerDesc::Filter::Nearest: return VK_FILTER_NEAREST;
        case SamplerDesc::Filter::Linear: return VK_FILTER_LINEAR;
        // 【各向异性在 Vulkan 上不是一种 VkFilter】
        // 它是"用 LINEAR + 打开 anisotropyEnable"。所以这里返回 LINEAR ——
        // 真正的开关在 CreateSampler 里，而它依赖设备是否支持。
        // 如果这一行写成 NEAREST，画面会是"各向异性开了但看起来更糟"。
        case SamplerDesc::Filter::Anisotropic: return VK_FILTER_LINEAR;
    }
    return VK_FILTER_LINEAR;
}

VkSamplerMipmapMode ToVkMipmapMode(SamplerDesc::Filter filter)
{
    // 【VkSamplerMipmapMode 与 VkFilter 是两个枚举，而只有两种取值】
    // 它没有"各向异性"这一档 —— 因为 mip 之间的选择只能是
    // 取最近一层或线性混合两层。所以 Anisotropic 也落到 LINEAR。
    switch (filter)
    {
        case SamplerDesc::Filter::Nearest: return VK_SAMPLER_MIPMAP_MODE_NEAREST;
        case SamplerDesc::Filter::Linear: return VK_SAMPLER_MIPMAP_MODE_LINEAR;
        case SamplerDesc::Filter::Anisotropic: return VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
    return VK_SAMPLER_MIPMAP_MODE_LINEAR;
}

VkSamplerAddressMode ToVkAddressMode(SamplerDesc::AddressMode mode)
{
    switch (mode)
    {
        // 【名字不一一对应，这是最容易按字面直译错的一处】
        // 抽象层的 Wrap 对应 Vulkan 的 **REPEAT**，而不是某个叫 WRAP 的东西。
        // D3D12 那边叫 D3D12_TEXTURE_ADDRESS_MODE_WRAP —— 两个 API
        // 对同一个行为用了不同的词，所以这张表不能靠名字对齐来写。
        case SamplerDesc::AddressMode::Wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case SamplerDesc::AddressMode::Clamp: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case SamplerDesc::AddressMode::Border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case SamplerDesc::AddressMode::Mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

bool IsCompareSampler(SamplerDesc::CompareOp op)
{
    return op != SamplerDesc::CompareOp::None;
}

VkCompareOp ToVkCompareOpForSampler(SamplerDesc::CompareOp op)
{
    switch (op)
    {
        // 【None 落到 ALWAYS 是一个刻意的选择，而不是"没有对应值就随便填"】
        // compareEnable 为 VK_FALSE 时 compareOp **被忽略**，所以填什么
        // 都不影响行为。填 ALWAYS 是因为它是唯一一个"即使被误用也不会
        // 静默丢弃所有采样"的值 —— 如果哪天 compareEnable 被错误地打开，
        // ALWAYS 的表现是"比较永远通过"，比 NEVER（永远不通过、
        // 画面全黑）容易看出问题。
        case SamplerDesc::CompareOp::None: return VK_COMPARE_OP_ALWAYS;
        case SamplerDesc::CompareOp::Less: return VK_COMPARE_OP_LESS;
        case SamplerDesc::CompareOp::LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case SamplerDesc::CompareOp::Greater: return VK_COMPARE_OP_GREATER;
        case SamplerDesc::CompareOp::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    }
    return VK_COMPARE_OP_ALWAYS;
}

// ─────────────────────────────────────────────────────────────────────
// 创建
// ─────────────────────────────────────────────────────────────────────
SamplerHandle VulkanDevice::CreateSampler(const SamplerDesc& desc)
{
    const bool wants_anisotropy = (desc.min_filter == SamplerDesc::Filter::Anisotropic ||
                                   desc.mag_filter == SamplerDesc::Filter::Anisotropic ||
                                   desc.mip_filter == SamplerDesc::Filter::Anisotropic);

    // 【支持的检查必须在创建之前，而且必须是硬拒绝】
    //
    // samplerAnisotropy 是一个**可选**设备特性。没开就设
    // maxAnisotropy > 1 是校验层错误，而更糟的是"降级成 LINEAR"这种
    // 处理 —— 那会让调用方以为各向异性生效了，然后去查为什么
    // 斜视地面的纹理还是糊的。错误的方向比错误本身更贵。
    if (wants_anisotropy && !m_sampler_anisotropy)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateSampler('%s'): Filter::Anisotropic was requested but "
                     "this device does not report samplerAnisotropy. Refusing rather than "
                     "silently degrading to Linear.\n",
                     desc.debug_name ? desc.debug_name : "?");
        return {};
    }

    VkSamplerCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.minFilter = ToVkFilter(desc.min_filter);
    info.magFilter = ToVkFilter(desc.mag_filter);
    info.mipmapMode = ToVkMipmapMode(desc.mip_filter);
    info.addressModeU = ToVkAddressMode(desc.address_u);
    info.addressModeV = ToVkAddressMode(desc.address_v);
    info.addressModeW = ToVkAddressMode(desc.address_w);

    // 【borderColor 只在 CLAMP_TO_BORDER 时被使用，但必须填一个合法值】
    // 零初始化会得到 VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK（值 0），
    // 那正好是"边界外透明黑"—— 对绝大多数用法是对的，所以显式写出来
    // 说明它是**选定的**而不是碰巧的。
    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

    // 【各向异性】
    info.anisotropyEnable = wants_anisotropy ? VK_TRUE : VK_FALSE;
    info.maxAnisotropy = wants_anisotropy ? desc.max_anisotropy : 1.0f;
    // 【maxAnisotropy 的有效范围取决于是否开了各向异性】
    // 关着的时候规范要求它必须是 1.0（不是"随便填"，校验层会报
    // VUID-VkSamplerCreateInfo-anisotropyEnable-01070），所以上面
    // 不是"顺手归一化"，是必须的。

    // 【compareEnable 会改变采样返回的东西】
    // 打开之后采样返回的是**比较结果**（0.0 或 1.0），而不是纹素值。
    // 这是阴影贴图要的行为（硬件 PCF），但如果误开在一个普通采样器上，
    // 画面会变成黑白硬边 —— 所以它必须由 desc.compare 决定，
    // 而不是"默认打开更安全"。
    info.compareEnable = IsCompareSampler(desc.compare) ? VK_TRUE : VK_FALSE;
    info.compareOp = ToVkCompareOpForSampler(desc.compare);

    info.minLod = desc.min_lod;
    info.maxLod = desc.max_lod;

    // 【这三项先按"最保守"填，并把理由写下来】
    //   unnormalizedCoordinates = false：抽象层只用归一化坐标，
    //       打开它会要求 minFilter == magFilter 且 mipmapMode == NEAREST
    //       且 addressMode 必须是 CLAMP_TO_EDGE，约束远多于收益。
    //   mipLodBias = 0：偏置属于材质/shader 的调参，不是采样器的身份。
    //   reductionMode：**不在这个结构里** —— 它住在
    //       VkSamplerReductionModeCreateInfo（pNext 链），
    //       而且需要 VK_EXT_sampler_filter_minmax。我们没开那个扩展，
    //       所以连结构体都不用挂。
    //       这一条曾经写成 `info.reductionMode = ...`，编译报
    //       "is not a member" —— 那个报错正好说明了它不在这一层。
    info.unnormalizedCoordinates = VK_FALSE;
    info.mipLodBias = 0.0f;

    SamplerEntry entry;
    entry.desc = desc;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed sampler>";

    const VkResult r = vkCreateSampler(m_device, &info, nullptr, &entry.sampler);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateSampler('%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        return {};
    }

    // 【采样器以前只能在 SetObjectName 里被命名，现在创建时就有了】
    // 这是"名字在创建时已知"这条规则的最后一块拼图：六种对象类型
    // （buffer / image / shader module / layout / pipeline / sampler）
    // 现在全都在创建成功的那一刻拿到名字。
    ApplyObjectName(VK_OBJECT_TYPE_SAMPLER, reinterpret_cast<uint64_t>(entry.sampler), entry.name);

    std::fprintf(stderr,
                 "[RHI][Vulkan] sampler created: '%s' min=%s mag=%s mip=%s "
                 "addr=(%d,%d,%d) aniso=%.1f compare=%s lod=[%.1f,%.1f]\n",
                 entry.name.c_str(),
                 ToString(desc.min_filter),
                 ToString(desc.mag_filter),
                 ToString(desc.mip_filter),
                 static_cast<int>(info.addressModeU),
                 static_cast<int>(info.addressModeV),
                 static_cast<int>(info.addressModeW),
                 static_cast<double>(info.maxAnisotropy),
                 info.compareEnable ? "on" : "off",
                 static_cast<double>(info.minLod),
                 static_cast<double>(info.maxLod));

    // 【与 D3D12 侧同一行代码 —— 这正是池放在公共层的意义】
    // 句柄的世代由池分配，不再手工写 generation = 1。
    // 于是"释放后再用同一个句柄"这个最常见的句柄 bug，
    // 在两个后端上都能被检测到，而且检测机制是同一份实现。
    return m_samplers.Allocate(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 销毁与命名
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::Destroy(SamplerHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(SamplerHandle)"))
    {
        return;
    }
    SamplerEntry released;
    if (!m_samplers.Release(handle, released))
    {
        // 与 D3D12 侧同样的判断：重复 Destroy 不报错（上层常见写法），
        // 但**悬垂句柄**值得报 —— 区分方式是"槽位存在但世代不匹配"。
        if (handle.IsValid() && handle.index < m_samplers.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(sampler): stale handle (idx=%u gen=%u) -- "
                         "the slot was already released and possibly reused.\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    if (released.sampler == VK_NULL_HANDLE)
    {
        return;
    }

    // 【Vulkan 没有退役队列，所以这里保守等待】
    // 与 Destroy(texture) 同一个判断：一个还在被 GPU 用的采样器
    // 立刻销毁是未定义行为，而校验层只会报一句含糊的 "object is in use"。
    // D3D12 侧的采样器不需要等（那只是描述符内容，不占 GPU 资源），
    // 而 VkSampler 是真的对象 —— 这是"同一个抽象操作在两个后端上
    // 代价不同"的又一例。
    WaitIdle();

    vkDestroySampler(m_device, released.sampler, nullptr);
}

// 【采样器的命名：名字先存在池条目里，再交给调试工具】
//
// D3D12 有 ID3D12Object::SetName，对象自带名字槽位。
// Vulkan 靠 VK_EXT_debug_utils 的 vkSetDebugUtilsObjectNameEXT，
// 而且**只在开启校验层/调试工具时有效** —— 所以名字必须先存在
// 我们自己的条目里。这也是"名字"这个概念在抽象层里必须由我们
// 保管的原因：它是一个跨后端都成立的能力，而两个后端的实现机制不同。
void VulkanDevice::SetObjectName(SamplerHandle handle, const char* name)
{
    SamplerEntry* entry = m_samplers.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetObjectName(sampler): invalid handle\n");
        return;
    }
    entry->name = name ? name : "";

    // 【这一段原来手写了 info 结构体 —— 现在收进 ApplyObjectName】
    //
    // 收拢的收益在这一处体现得最清楚：原来这里要自己判
    // `m_set_object_name_fn != nullptr`，而 CreateBuffer / CreateTexture /
    // CreatePipeline 里各要再判一次。四处各判一次的写法下，
    // **新加第五个命名点时漏判是一个很容易犯、且只在没装校验层的
    // 机器上才暴露的错**。现在判断只有一处。
    ApplyObjectName(
        VK_OBJECT_TYPE_SAMPLER, reinterpret_cast<uint64_t>(entry->sampler), entry->name);
}

}  // namespace Daedalus::RHI
