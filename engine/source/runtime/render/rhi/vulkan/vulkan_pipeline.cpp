//
// Vulkan 后端：着色器、管线布局、图形管线（PSO）
//
// 【这个文件是抽象层第二处真正的证伪点】
//
// 交换链那一轮验证的是"呈现路径能不能中立"。这里验证的是
// **"管线与绑定模型能不能中立"** —— 而那才是抽象层设计的核心
// （设计文档决策 4：set 0/1/2/3 按更新频率分区）。
//
// D3D12 侧的对应物是 root signature + PSO。Vulkan 侧是
// VkDescriptorSetLayout + VkPipelineLayout + VkPipeline。两者的
// **结构差异比交换链那部分大得多**：
//
//   D3D12                          Vulkan
//   ------                         -------
//   root signature 是"扁平"的      descriptor set layout 是**分层**的
//   （只有 register + space）      （set 号是真实的一层）
//   描述符表用描述符堆的 GPU 地址  描述符集是**独立对象**，需要分配
//   PSO 与 root signature 分开建   VkPipeline 里内嵌 pipeline layout
//   静态采样器可以写进 root sig    采样器只能是描述符或 immutable sampler
//
// 抽象层的 set 0/1/2/3 分区在 D3D12 上要映射到 RegisterSpace，
// 在 Vulkan 上**直接就是 set 号** —— 后者反而更自然。
// 这是"抽象层的分区本来就是照现代 API 的形状设计的"的一个直接证据。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"
#include "runtime/render/rhi/vulkan/vulkan_translate.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

namespace
{

// ── 内容哈希（PSO 缓存键）─────────────────────────────────────────
//
// 【与 D3D12 侧同一套做法：让缓存键与 PSO 的定义强制同步】
//
// D3D12 侧的理由写在 d3d12_device.hpp 里："新增一个字段就会自动
// 进入缓存键，不会出现'忘了把新状态加进 hash 导致复用错误的 PSO'
// 这类隐蔽 bug"。这里照做。
//
// **必须包含所有影响 PSO 的字段** —— 漏一个的后果是两种不同的
// 管线状态被判定为同一个，于是复用到一个错误的 PSO。而那个症状是
// "某些物体用了错误的渲染状态"，极难归因到缓存。
void HashCombine(uint64_t& seed, uint64_t value)
{
    // 与 D3D12 侧同一个混合函数（boost::hash_combine 的形式）。
    // 用它而不是简单异或：异或对"成对出现的相同字段"不敏感
    // （a^b^a^b == 0），而那正是 PSO 描述里很常见的形态。
    seed ^= value + 0x9E3779B97F4A7C15ull + (seed << 6) + (seed >> 2);
}

uint64_t ComputePipelineHash(const RenderPipelineDesc& desc)
{
    uint64_t hash = 0;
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
        // 【semantic_index 也要进 hash】它在 D3D12 上真的影响输入布局
        // （见 d3d12_pipeline.cpp 里那处修正）。Vulkan 的输入布局
        // 只用 location，但**缓存键必须是两个后端语义的并集** ——
        // 否则同一个键在 D3D12 上对应两种不同的 PSO。
        HashCombine(hash, attr.semantic_index);
    }

    HashCombine(hash, desc.color_count);
    for (uint32_t i = 0; i < desc.color_count && i < 8; ++i)
    {
        HashCombine(hash, static_cast<uint64_t>(desc.color_formats[i]));
    }
    HashCombine(hash, static_cast<uint64_t>(desc.depth_format));
    HashCombine(hash, desc.sample_count);

    HashCombine(hash, static_cast<uint64_t>(desc.raster.cull_mode));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.fill_mode));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.front_face));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.depth_clip_enable));
    HashCombine(hash, static_cast<uint64_t>(desc.raster.depth_bias));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_test_enable));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_write_enable));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.depth_compare));
    HashCombine(hash, static_cast<uint64_t>(desc.depth_stencil.stencil_enable));

    for (uint32_t i = 0; i < desc.color_count && i < 8; ++i)
    {
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].enable));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].src_color));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].dst_color));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].color_op));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].src_alpha));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].dst_alpha));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].alpha_op));
        HashCombine(hash, static_cast<uint64_t>(desc.blend[i].write_mask));
    }
    return hash;
}

// ─────────────────────────────────────────────────────────────────────
// 抽象层的枚举 -> Vulkan 管线状态
//
// 【为什么这些"翻译"比 D3D12 那边长】
// D3D12 与抽象层的枚举**形状更接近**（都是微软体系的命名习惯），
// 所以那边的翻译表多半是 1:1。Vulkan 的对应物分散在
// VkPipelineRasterizationStateCreateInfo / VkPipelineDepthStencilStateCreateInfo /
// VkPipelineColorBlendAttachmentState 三个结构里，而且**默认值全是零**
// —— 而 Vulkan 的零值几乎都不是合法值（例如 VkBlendFactor 的 0 是
// ZERO，恰好合法；但 VkCompareOp 的 0 是 NEVER，很可能不是你想要的）。
//
// 所以这里的纪律是：**每个字段都显式赋值，不依赖零初始化。**
// 这与 D3D12 那边的经验相反（那边 {} 初始化后大部分字段正好是想要的默认值），
// 是最容易从 D3D12 移植过来时踩的坑。
// ─────────────────────────────────────────────────────────────────────

VkCullModeFlags ToVkCullMode(CullMode mode)
{
    switch (mode)
    {
        case CullMode::None: return VK_CULL_MODE_NONE;
        case CullMode::Front: return VK_CULL_MODE_FRONT_BIT;
        case CullMode::Back: return VK_CULL_MODE_BACK_BIT;
    }
    return VK_CULL_MODE_NONE;
}

VkPolygonMode ToVkPolygonMode(FillMode mode)
{
    switch (mode)
    {
        case FillMode::Solid: return VK_POLYGON_MODE_FILL;
        // 【需要 fillModeNonSolid 特性】我们在 CreateLogicalDevice 里
        // 开了它（features.fillModeNonSolid = VK_TRUE）。
        // 忘了开的症状是 vkCreateGraphicsPipelines 返回
        // VK_ERROR_FEATURE_NOT_PRESENT，而那句话不会说"是哪个特性"。
        case FillMode::Wireframe: return VK_POLYGON_MODE_LINE;
    }
    return VK_POLYGON_MODE_FILL;
}

VkFrontFace ToVkFrontFace(FrontFace face)
{
    switch (face)
    {
        case FrontFace::Clockwise: return VK_FRONT_FACE_CLOCKWISE;
        case FrontFace::CounterClockwise: return VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }
    return VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

VkCompareOp ToVkCompareOp(CompareOp op)
{
    switch (op)
    {
        case CompareOp::Never: return VK_COMPARE_OP_NEVER;
        case CompareOp::Less: return VK_COMPARE_OP_LESS;
        case CompareOp::Equal: return VK_COMPARE_OP_EQUAL;
        case CompareOp::LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case CompareOp::Greater: return VK_COMPARE_OP_GREATER;
        case CompareOp::NotEqual: return VK_COMPARE_OP_NOT_EQUAL;
        case CompareOp::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case CompareOp::Always: return VK_COMPARE_OP_ALWAYS;
    }
    return VK_COMPARE_OP_ALWAYS;
}

VkBlendFactor ToVkBlendFactor(BlendFactor f)
{
    switch (f)
    {
        case BlendFactor::Zero: return VK_BLEND_FACTOR_ZERO;
        case BlendFactor::One: return VK_BLEND_FACTOR_ONE;
        case BlendFactor::SrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
        case BlendFactor::InvSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case BlendFactor::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case BlendFactor::InvSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::DstColor: return VK_BLEND_FACTOR_DST_COLOR;
        case BlendFactor::InvDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case BlendFactor::DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case BlendFactor::InvDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}

VkBlendOp ToVkBlendOp(BlendOp op)
{
    switch (op)
    {
        case BlendOp::Add: return VK_BLEND_OP_ADD;
        case BlendOp::Subtract: return VK_BLEND_OP_SUBTRACT;
        case BlendOp::ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case BlendOp::Min: return VK_BLEND_OP_MIN;
        case BlendOp::Max: return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}

// 抽象层的格式 -> VkFormat。用 vulkan_translate.hpp 里的那一份。

const char* ShaderStageName(ShaderStage stage)
{
    switch (stage)
    {
        case ShaderStage::Vertex: return "vertex";
        case ShaderStage::Pixel: return "pixel";
        case ShaderStage::Compute: return "compute";
        default: return "?";
    }
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 着色器
//
// 【Vulkan 与 D3D12 在"着色器对象"上的差异很小】
// 两边都是"把字节码包成一个对象，等建管线时用"：
//   D3D12：ID3DBlob（我们只存裸字节）
//   Vulkan：VkShaderModule（由 vkCreateShaderModule 创建，需要显式销毁）
//
// 【真正不同的是字节码格式】
// D3D12 吃 DXIL/DXBC，Vulkan 吃 SPIR-V。我们的 shader 加载器按文件内容
// 识别格式（magic 'DXIL' / 'DXBC'），而 **SPIR-V 的 magic 是 0x07230203**
// —— 加载器目前不认识它。所以 CreateShader 这一侧要按
// ShaderBytecodeFormat 决定，而探针也要知道该加载哪个文件。
//
// 好消息是同一份 HLSL 用 dxc -spirv 能编出 SPIR-V（见 CMakeLists），
// 不需要维护两份着色器源码。这一点对"证伪抽象边界"很重要：
// 如果两个后端要两份源码，"着色器接口是否中立"就被绕过去了。
// ─────────────────────────────────────────────────────────────────────
ShaderHandle VulkanDevice::CreateShader(const ShaderDesc& desc)
{
    if (desc.bytecode == nullptr || desc.size == 0)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateShader: empty bytecode\n");
        return {};
    }

    // 【校验字节码的 magic】Vulkan 只吃 SPIR-V，而把 DXIL 交给
    // vkCreateShaderModule 会得到一个含糊的失败（或者更糟：
    // 有些驱动会在流水线创建时才报错）。在这里提前拦下来，
    // 报错能直接指出"你给错了格式"。
    if (desc.size >= 4)
    {
        const uint8_t* b = static_cast<const uint8_t*>(desc.bytecode);
        const uint32_t magic = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
                               (static_cast<uint32_t>(b[2]) << 16) |
                               (static_cast<uint32_t>(b[3]) << 24);
        constexpr uint32_t kSpirvMagic = 0x07230203u;
        if (magic != kSpirvMagic)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateShader('%s'): bytecode magic is 0x%08X, not SPIR-V "
                         "(0x%08X). Did you load the .dxil file instead of the .spv one? "
                         "Vulkan cannot consume DXIL.\n",
                         desc.debug_name ? desc.debug_name : "?",
                         magic,
                         kSpirvMagic);
            return {};
        }
    }

    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = desc.size;
    // 【codeSize 必须能被 4 整除，而且指针必须 4 字节对齐】
    // SPIR-V 是 32 位字流，所以这条约束是格式本身的。我们读文件时
    // 用的是 vector<uint8_t>，它的分配满足最大对齐 —— 但如果
    // 哪天改成"从大缓冲里切片"，这条就会变成陷阱。
    info.pCode = reinterpret_cast<const uint32_t*>(desc.bytecode);

    if ((desc.size % 4) != 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateShader('%s'): bytecode size %zu is not a multiple of 4 "
                     "(SPIR-V is a stream of 32-bit words)\n",
                     desc.debug_name ? desc.debug_name : "?",
                     desc.size);
        return {};
    }

    VulkanShaderEntry entry;
    entry.stage = desc.stage;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed shader>";
    // 【入口点名必须由调用方给出，不能写死 "main"】
    //
    // 这一处是我在泛化 triangle 探针时撞到的真实错误。第一版
    // SetPipeline 里写死了 pName = "main"，因为 D3D 那边
    // ShaderDesc::entry_point 只是**装饰性**的（DXIL 的入口名烘在
    // 字节码里，D3D12 创建 PSO 时不需要它）。而 Vulkan 的
    // pName 是**硬性要求** —— 它必须是 SPIR-V 里 OpEntryPoint 的名字。
    //
    // 而 dxc 编 SPIR-V 时用的入口名是 **HLSL 里的函数名**（VSMain/PSMain），
    // 不是 "main"。于是校验层报：
    //     VUID-VkPipelineShaderStageCreateInfo-pName-00707
    //     pName `main` entrypoint not found for stage VK_SHADER_STAGE_VERTEX_BIT
    //
    // 教训：一个在 A 后端上"有字段但没人读"的东西，在 B 后端上
    // 可能是必需的。**跨后端移植时，那些被忽略的字段是第一批要检查的。**
    entry.entry_point = (desc.entry_point != nullptr) ? desc.entry_point : "main";

    const VkResult r = vkCreateShaderModule(m_device, &info, nullptr, &entry.module);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateShaderModule('%s', %s): %s\n",
                     entry.name.c_str(),
                     ShaderStageName(desc.stage),
                     // VkResultName 在 vulkan_swapchain.cpp 的匿名 namespace 里，
                     // 这里只能打数字 —— 而这正说明它也该进翻译头。
                     // 记下来，不改（它只是诊断可读性，不是正确性）。
                     "failed");
        std::fprintf(stderr, "             (VkResult = %d)\n", static_cast<int>(r));
        return {};
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] shader module created: %s (%s, %zu bytes)\n",
                 entry.name.c_str(),
                 ShaderStageName(desc.stage),
                 desc.size);

    // 【VkShaderModule 也要命名，尽管它不在公共层的句柄类型里】
    // 公共层没有 ShaderHandle::SetObjectName 这个重载，所以模块名
    // 只能在这里给 —— 而它在抓帧里恰恰是最该看懂的：一个匿名 shader
    // module 会让"这个 PSO 到底用了哪个着色器"变成只能靠猜。
    ApplyObjectName(
        VK_OBJECT_TYPE_SHADER_MODULE, reinterpret_cast<uint64_t>(entry.module), entry.name);

    return m_shaders.Allocate(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 管线布局
//
// 【这里就是抽象层 set 模型的落点，值得逐层看清】
//
// 抽象层：PipelineLayoutDesc.sets[N] = { set = N, bindings = [...] }
//   -> Vulkan：一个 VkDescriptorSetLayout（含 N 个 VkDescriptorSetLayoutBinding）
//              + 一个 VkPipelineLayout（引用所有 set layout）
//   -> D3D12 ：一个 root signature（含若干 D3D12_DESCRIPTOR_RANGE，
//              每条 range 的 RegisterSpace = set 号）
//
// 【Vulkan 这边的形状反而更贴合抽象层】
// set 号在 Vulkan 里**直接就是 set 号** —— 不需要像 D3D12 那样
// 映射成 RegisterSpace 再翻译回来。设计文档决策 4 说
// "set 0/1/2/3 按更新频率分区"，那个分区在 Vulkan 上是一等概念，
// 在 D3D12 上是靠 RegisterSpace 借来的。
//
// 这解释了为什么那个分区"看起来那么自然"——它本来就是照
// 现代 API（尤其 Vulkan）的形状设计的。
// ─────────────────────────────────────────────────────────────────────
PipelineLayoutHandle VulkanDevice::CreatePipelineLayout(const PipelineLayoutDesc& desc)
{
    VulkanPipelineLayoutEntry layout_entry;
    layout_entry.name = desc.debug_name ? desc.debug_name : "<unnamed layout>";

    // ── ① 每个 set 一个 VkDescriptorSetLayout ─────────────────────
    //
    // 【set 号可能有空洞】抽象层允许只用 set 2（每材质）。
    // 所以这里按"最大 set 号 + 1"建数组，空位用 VK_NULL_HANDLE ——
    // 而 VkPipelineLayoutCreateInfo 要求 pSetLayouts 里的每个都有效，
    // 所以空位要填一个**空布局**（不是 nullptr）。
    //
    // 这与 D3D12 侧那个"map.srv 按 set 值索引而不是按位置"的
    // 坑是同一个问题的两面：**set 号是值，不是下标。**
    uint32_t max_set = 0;
    for (const BindingSetDesc& set_desc : desc.sets)
    {
        max_set = (set_desc.set > max_set) ? set_desc.set : max_set;
    }
    const size_t slot_count = desc.sets.empty() ? 0 : static_cast<size_t>(max_set) + 1;

    std::vector<VkDescriptorSetLayout> set_layouts(slot_count, VK_NULL_HANDLE);
    std::vector<bool> set_present(slot_count, false);

    for (const BindingSetDesc& set_desc : desc.sets)
    {
        const size_t slot = static_cast<size_t>(set_desc.set);
        if (slot >= slot_count)
        {
            continue;
        }
        if (set_present[slot])
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreatePipelineLayout('%s'): set %u is declared twice. "
                         "The later one overwrites the earlier one's layout.\n",
                         layout_entry.name.c_str(),
                         set_desc.set);
        }
        set_present[slot] = true;

        std::vector<VkDescriptorSetLayoutBinding> bindings;
        bindings.reserve(set_desc.bindings.size());

        for (const BindingDesc& b : set_desc.bindings)
        {
            VkDescriptorSetLayoutBinding vb{};
            // 【binding 号就是寄存器号 —— 与 D3D12 侧同一个约定】
            // 见 common.hlsli：register(tM) 对应 binding M。
            vb.binding = b.binding;
            vb.descriptorCount = (b.count == kUnboundedArray) ? 0 : b.count;
            vb.stageFlags = VK_SHADER_STAGE_ALL;  // 见下
            vb.pImmutableSamplers = nullptr;

            switch (b.type)
            {
                case BindingType::UniformBuffer:
                    vb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    break;
                case BindingType::StorageBuffer:
                    vb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    break;
                case BindingType::SampledTexture:
                    vb.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    break;
                case BindingType::StorageTexture:
                    vb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    break;
                case BindingType::Sampler: vb.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; break;
                case BindingType::CombinedTextureSampler:
                    // 【这里有一处真实的结构差异】
                    // D3D12 里"纹理+采样器"天然是两个绑定（SRV 表 + 采样器堆），
                    // 而 Vulkan 有 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                    // 把两者合成一个描述符。
                    //
                    // 抽象层选择保留 CombinedTextureSampler 这个类型，
                    // 但**在两个后端上都按"分开的两个绑定"实现** ——
                    // 因为 D3D12 做不到合并，而让抽象层偏向 Vulkan
                    // 就等于让 D3D12 后端无法实现。
                    // 这是"取交集"的一个具体例子。
                    std::fprintf(stderr,
                                 "[RHI][Vulkan] CombinedTextureSampler is not supported: the "
                                 "abstraction keeps texture and sampler as separate bindings "
                                 "(D3D12 cannot combine them). Use SampledTexture + Sampler.\n");
                    vkDestroyDescriptorSetLayout(m_device,
                                                 layout_entry.set_layouts.empty()
                                                     ? VK_NULL_HANDLE
                                                     : layout_entry.set_layouts[0],
                                                 nullptr);
                    return {};
            }

            // 【stageFlags 用 ALL 是刻意的保守选择】
            // 抽象层没有表达"这个绑定只在哪个阶段可见"的字段。
            // 用 ALL 是唯一正确的翻译 —— 收缩到具体阶段需要
            // 上层告诉我们（而那是 M6 材质系统才有的信息）。
            //
            // 代价是：某些驱动会因此认为所有阶段都可能访问这个描述符，
            // 从而减少优化机会。收益是**不会因为猜错阶段而让着色器
            // 读到空描述符** —— 那个症状是"全黑"，很难归因。
            bindings.push_back(vb);
        }

        VkDescriptorSetLayoutCreateInfo set_info{};
        set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        set_info.bindingCount = static_cast<uint32_t>(bindings.size());
        set_info.pBindings = bindings.empty() ? nullptr : bindings.data();

        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        const VkResult r = vkCreateDescriptorSetLayout(m_device, &set_info, nullptr, &set_layout);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkCreateDescriptorSetLayout(set %u) failed (%d)\n",
                         set_desc.set,
                         static_cast<int>(r));
            return {};
        }
        // 【这里曾经是 push_back —— 而那是一个与 D3D12 侧一模一样的缺陷】
        //
        // 同一个函数里有**两个 set_layouts**，而它们的下标含义不同：
        //   set_layouts[slot]             局部变量，**按 set 值索引**，
        //                                 size = max_set + 1（空洞留空）
        //   layout_entry.set_layouts      成员，曾经按**声明顺序**追加，
        //                                 size = 声明的 set 个数
        //
        // 只声明了 `set = 2` 一个 set 时，两者分别是 size 3 与 size 1。
        // 而 CreateBindGroup 里写的是 `layout->set_layouts[desc.set]` ——
        // 用 set 值去索引一个按顺序排的数组，于是 set 2 落到越界，
        // 被那句边界检查拦下并报成"set 2 is not declared in this layout"。
        // **报错信息把人指向"布局没声明这个 set"，而布局声明了。**
        //
        // D3D12 侧修过同一个东西：CreateBindGroup 拿 set 号去索引
        // 一个按位置排的 map.srv，症状是 "set 2 is out of range"。
        // 两个后端、两个文件、同一种错误 —— 说明它不是笔误，
        // **而是"同一个概念有两套下标"这个结构本身的必然产物。**
        //
        // 所以修法不是"把 push_back 改成 resize 再赋值"，
        // 而是**让成员直接采用局部那份已经正确的数组**：
        // 一个概念只保留一套下标，从源头上不可能再对不上。
        set_layouts[slot] = set_layout;
    }

    // 空位填一个空布局（见上面的说明）
    for (size_t i = 0; i < slot_count; ++i)
    {
        if (set_layouts[i] != VK_NULL_HANDLE)
        {
            continue;
        }
        VkDescriptorSetLayoutCreateInfo empty_info{};
        empty_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        empty_info.bindingCount = 0;
        empty_info.pBindings = nullptr;
        vkCreateDescriptorSetLayout(m_device, &empty_info, nullptr, &set_layouts[i]);
    }

    // 【顺手修掉的一处泄漏】从前成员里只有"真实声明过的"那些布局，
    // 而空洞里的空布局只存在于局部变量里 —— 它们从来没被销毁过。
    // 现在成员是完整的那份，销毁路径自然覆盖到它们。
    layout_entry.set_layouts = set_layouts;
    layout_entry.set_present = set_present;

    // ── ② push constants ─────────────────────────────────────────
    //
    // 【与 D3D12 的对照】D3D12 的 root constants 走 b 寄存器、
    // 不占 RegisterSpace；Vulkan 的 push constants 有一个**显式的
    // stageFlags + offset + size** 三元组。
    //
    // 【为什么只支持一个范围】抽象层的 PushConstantRange 是数组，
    // 而 Vulkan 允许多个（只要不重叠）。我们按顺序累加 offset ——
    // 与 D3D12 侧的 push_constant_size 累加是同一个模型。
    std::vector<VkPushConstantRange> push_ranges;
    uint32_t push_offset = 0;
    for (const PushConstantRange& pc : desc.push_constants)
    {
        if (pc.size == 0)
        {
            continue;
        }
        VkPushConstantRange range{};
        // 【VK_SHADER_STAGE_ALL 是有意的宽，不是偷懒】
        // 抽象层的 PushConstantRange 里**没有 stage 字段** ——
        // 调用方只说"这 64 字节是每 draw 变化的常量"，不说它给谁用。
        // 于是两个选择：
        //   a) 在抽象层加一个 stage 字段 —— 把 Vulkan 的概念推给所有后端，
        //      而 D3D12 的 root constants 根本没有这个概念（那边按
        //      b 寄存器可见性决定，不按阶段）
        //   b) 布局声明成 ALL，写入时也用 ALL
        // 选 b。代价是着色器编译器的可见性检查会宽松一些（一段声明给
        // 顶点用的常量若被像素着色器读到，不会在这里被拦），
        // 收益是抽象层不引入一个只有一个后端需要的字段。
        // **这正是"抽象层取两个 API 的并集"的反面用法：这里取的是交集。**
        range.stageFlags = VK_SHADER_STAGE_ALL;
        range.offset = push_offset;
        range.size = pc.size;
        push_ranges.push_back(range);
        // 并集：SetPushConstants 一次写完整段，所以只需要一个掩码
        layout_entry.push_constant_stages |= range.stageFlags;
        push_offset += pc.size;
    }
    layout_entry.push_constant_size = push_offset;

    // 【push constant 有硬上限】Vulkan 保证至少 128 字节，
    // 我们的设备报 256。超了会在 vkCreatePipelineLayout 失败 ——
    // 而这里的检查能给出一条明确的报错。
    if (push_offset > m_caps.max_push_constant_size)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreatePipelineLayout('%s'): %u bytes of push constants exceeds "
                     "the device limit (%u).\n",
                     layout_entry.name.c_str(),
                     push_offset,
                     m_caps.max_push_constant_size);
        return {};
    }

    // ── ③ VkPipelineLayout ───────────────────────────────────────
    VkPipelineLayoutCreateInfo layout_info{};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = static_cast<uint32_t>(set_layouts.size());
    layout_info.pSetLayouts = set_layouts.empty() ? nullptr : set_layouts.data();
    layout_info.pushConstantRangeCount = static_cast<uint32_t>(push_ranges.size());
    layout_info.pPushConstantRanges = push_ranges.empty() ? nullptr : push_ranges.data();

    const VkResult r =
        vkCreatePipelineLayout(m_device, &layout_info, nullptr, &layout_entry.layout);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreatePipelineLayout('%s') failed (%d)\n",
                     layout_entry.name.c_str(),
                     static_cast<int>(r));
        return {};
    }

    ApplyObjectName(VK_OBJECT_TYPE_PIPELINE_LAYOUT,
                    reinterpret_cast<uint64_t>(layout_entry.layout),
                    layout_entry.name);

    std::fprintf(stderr,
                 "[RHI][Vulkan] pipeline layout created: '%s' -- %zu set(s) (max set %u), "
                 "%zu push constant range(s), %u bytes\n",
                 layout_entry.name.c_str(),
                 desc.sets.size(),
                 desc.sets.empty() ? 0u : max_set,
                 push_ranges.size(),
                 push_offset);

    return m_pipeline_layouts.Allocate(std::move(layout_entry));
}

// ─────────────────────────────────────────────────────────────────────
// 图形管线
//
// 【Vulkan 与 D3D12 在 PSO 上最大的一处结构差异】
//
//   D3D12：PSO 与 root signature 是**两个对象**，PSO 持有指向
//          root signature 的指针。换 root signature 要重建 PSO。
//   Vulkan：VkPipeline **内嵌** pipeline layout（vkCreateGraphicsPipelines
//          的参数之一）。也就是说 Vulkan 的 PSO 天然把两者绑在一起。
//
// 抽象层把 layout 与 pipeline 做成**两个独立句柄**（设计决策 4），
// 理由写在 command_list.hpp：分开才能做到"换 PSO 不作废已绑定的 set"。
//
// 在 Vulkan 上，这个分离**只能靠后端自己维持**：
//   * 我们持有 VkPipelineLayout 对象（引用计数由我们管）
//   * 每个 PSO 在创建时引用它的 layout
//   * SetPipeline 时不重新绑 layout —— 因为 Vulkan 的
//     vkCmdBindPipeline 已经隐含了 layout（它烘在 PSO 里）
//
// 换句话说：**Vulkan 不需要 vkCmdBindDescriptorSets 之外的
// "绑 layout"这一步**，而 D3D12 需要（SetGraphicsRootSignature）。
// 所以 SetPipelineLayout 在 Vulkan 后端里几乎是空操作 ——
// 但它在抽象层里必须存在，因为 D3D12 需要它。
//
// 这是"抽象层取两个 API 的并集"的一处：多出来的那一步在
// 一个后端上是空操作。它不违反中立性（中性 = 两个后端都能表达），
// 但它解释了为什么 Vulkan 后端的某些函数"看起来什么都没做"。
// ─────────────────────────────────────────────────────────────────────
PipelineHandle VulkanDevice::CreateRenderPipeline(const RenderPipelineDesc& desc)
{
    if (!desc.IsValid())
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateRenderPipeline: desc is not valid\n");
        return {};
    }

    const VulkanPipelineLayoutEntry* layout = m_pipeline_layouts.Get(desc.layout);
    if (layout == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateRenderPipeline: invalid layout handle\n");
        return {};
    }
    const VulkanShaderEntry* vs = m_shaders.Get(desc.vs);
    const VulkanShaderEntry* ps = m_shaders.Get(desc.ps);
    if (vs == nullptr || ps == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateRenderPipeline: invalid shader handle\n");
        return {};
    }

    // ── PSO 缓存查询（与 D3D12 侧同构）───────────────────────────
    //
    // 【为什么这一条在 Vulkan 上同样重要】
    // PSO 数量是本项目定为一等 KPI 的指标 —— Epic 提到按需创建
    // 可能 100ms+。而**如果只有一个后端做缓存，那条 KPI 就只在
    // 一个后端上成立**，于是"PSO 数量两位数"这个目标变成了
    // "在 D3D12 上两位数"。
    //
    // 探针里那条 identical desc reuses the cached PSO 断言
    // 现在两个后端都跑，正是为了逼出这种不一致。
    const uint64_t content_hash = ComputePipelineHash(desc);
    {
        const auto it = m_pipeline_cache.find(content_hash);
        if (it != m_pipeline_cache.end())
        {
            // 命中：但**必须确认句柄仍然有效** —— 缓存里可能留着一个
            // 已销毁 PSO 的句柄（槽位被回收、世代变了）。
            // 只查表不校验世代会让"销毁 PSO 之后又拿到一个悬垂句柄"，
            // 而那正是句柄系统最常见的 bug 类型。
            if (m_pipelines.Matches(it->second))
            {
                ++m_pipeline_stats.cache_hit_count;
                std::fprintf(stderr,
                             "[RHI][Vulkan] pipeline cache HIT for '%s'\n",
                             desc.debug_name ? desc.debug_name : "?");
                return it->second;
            }
            // 悬垂句柄：清掉这条缓存项，走下面的重建路径
            m_pipeline_cache.erase(it);
        }
    }

    // 【着色器阶段必须匹配】把 PS 当 VS 传会得到一个"能创建但画不出
    // 东西"的管线，而报错要到很久以后才出现。这里直接拦下来。
    if (vs->stage != ShaderStage::Vertex || ps->stage != ShaderStage::Pixel)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateRenderPipeline: shader stages are wrong "
                     "(vs=%s ps=%s). Expected Vertex + Pixel.\n",
                     ShaderStageName(vs->stage),
                     ShaderStageName(ps->stage));
        return {};
    }

    // ── ① 可编程阶段 ─────────────────────────────────────────────
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs->module;
    // 【用着色器自带的入口名，不写死 "main"】见 CreateShader 里的说明。
    stages[0].pName = vs->entry_point.c_str();

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = ps->module;
    stages[1].pName = ps->entry_point.c_str();

    // ── ② 顶点输入 ───────────────────────────────────────────────
    //
    // 【stride == 0 且有属性时的情况值得说清】
    // 抽象层允许"没有顶点缓冲"（三角形靠 SV_VertexID）。
    // 那时 stride = 0 且 attributes 为空 —— Vulkan 允许
    // vertexBindingDescriptionCount = 0，而且此时
    // pVertexBindingDescriptions 必须为 nullptr（不是指向空数组）。
    std::vector<VkVertexInputBindingDescription> vertex_bindings;
    std::vector<VkVertexInputAttributeDescription> vertex_attributes;

    if (desc.vertex_layout.stride > 0 && !desc.vertex_layout.attributes.empty())
    {
        // 【公共层的校验先跑】见 VertexLayout::ValidateLocationUniqueness。
        // 这里不重复实现判断，只是把它的结论翻译成一条带上下文的报错 ——
        // 判断留在公共层，两个后端才能得到完全一致的裁决。
        if (const char* why = desc.vertex_layout.ValidateLocationUniqueness())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateRenderPipeline('%s'): %s. Vulkan uses "
                         "VkVertexInputAttributeDescription::location as the only key, so "
                         "duplicates are a validation error -- and the shader's other inputs "
                         "would have nothing bound to them.\n",
                         desc.debug_name ? desc.debug_name : "?",
                         why);
            return {};
        }

        VkVertexInputBindingDescription binding{};
        binding.binding = 0;
        binding.stride = desc.vertex_layout.stride;
        binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        vertex_bindings.push_back(binding);

        for (const VertexAttribute& a : desc.vertex_layout.attributes)
        {
            VkVertexInputAttributeDescription attr{};
            // 【location 与 semantic_index 是两件事 —— 这里只用到 location】
            // 见 d3d12_pipeline.cpp 里那处修正：D3D12 的 INPUT_ELEMENT_DESC
            // 需要**两个**字段（SemanticName + SemanticIndex），
            // 而 Vulkan 只需要一个 location。
            //
            // 也就是说 D3D12 需要的那个 semantic_index 在 Vulkan 上
            // **根本不存在** —— 这是抽象层"两个 API 取并集"的又一例：
            // 我们保留了 D3D12 需要而 Vulkan 不需要的字段。
            // 代价是 Vulkan 后端忽略它；收益是接口不必猜后端。
            attr.location = a.location;
            attr.binding = 0;
            attr.format = ToVkFormat(a.format);
            attr.offset = a.offset;

            if (attr.format == VK_FORMAT_UNDEFINED)
            {
                std::fprintf(stderr,
                             "[RHI][Vulkan] CreateRenderPipeline: vertex attribute at location %u "
                             "('%s') has no VkFormat mapping\n",
                             a.location,
                             a.semantic ? a.semantic : "?");
                return {};
            }
            vertex_attributes.push_back(attr);
        }
    }

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertex_input.vertexBindingDescriptionCount = static_cast<uint32_t>(vertex_bindings.size());
    vertex_input.pVertexBindingDescriptions =
        vertex_bindings.empty() ? nullptr : vertex_bindings.data();
    vertex_input.vertexAttributeDescriptionCount = static_cast<uint32_t>(vertex_attributes.size());
    vertex_input.pVertexAttributeDescriptions =
        vertex_attributes.empty() ? nullptr : vertex_attributes.data();

    // ── ③ 输入装配 ───────────────────────────────────────────────
    //
    // 【拓扑是抽象层没有表达的东西，而这是个真实的缺口】
    // 抽象层的 RenderPipelineDesc 里**没有 topology 字段** ——
    // 三角形与立方体都假定 TRIANGLELIST。
    //
    // D3D12 那边是在 Draw 里调 IASetPrimitiveTopology(TRIANGLELIST)
    // 写死的（见 d3d12_command_list.cpp 的 DrawIndexed）。
    // 所以这里同样写死 TRIANGLELIST，保持一致 ——
    // **两个后端一致地缺失同一个能力，好过各自补一半。**
    // 加拓扑支持时两个后端要一起改（那是 M6 的事）。
    VkPipelineInputAssemblyStateCreateInfo input_assembly{};
    input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    input_assembly.primitiveRestartEnable = VK_FALSE;

    // ── ④ viewport / scissor ─────────────────────────────────────
    //
    // 【抽象层没有表达 viewport —— 那是刻意的，也是必须的】
    // 见 d3d12_command_list.cpp 的 SetRenderTargets：viewport 与
    // scissor 属于**命令列表状态**，在设置渲染目标时按目标尺寸算出。
    // 所以 PSO 里它们是**动态状态**（dynamic state），
    // 由 vkCmdSetViewport / vkCmdSetScissor 在录制时设置。
    //
    // 【Vulkan 与 D3D12 在这里有一个必须处理的差异】
    //   D3D12 的 viewport 是**必填的命令列表状态**（忘了设就是空画面）
    //   Vulkan 的 viewport 可以烘进 PSO（静态）或标为动态
    // 我们选动态 —— 与 D3D12 侧同一个模型，于是两个后端的
    // "viewport 从哪来"答案是同一个。
    VkPipelineViewportStateCreateInfo viewport_state{};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = 1;
    viewport_state.scissorCount = 1;
    // pViewports / pScissors 留空 —— 因为是动态的

    VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_state{};
    dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic_state.dynamicStateCount = 2;
    dynamic_state.pDynamicStates = dynamic_states;

    // ── ⑤ 光栅化 ─────────────────────────────────────────────────
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.depthClampEnable = VK_FALSE;
    raster.rasterizerDiscardEnable = VK_FALSE;
    raster.polygonMode = ToVkPolygonMode(desc.raster.fill_mode);
    raster.cullMode = ToVkCullMode(desc.raster.cull_mode);
    raster.frontFace = ToVkFrontFace(desc.raster.front_face);
    // 【depthBiasEnable 必须显式设】Vulkan 的深度偏移是**可选特性**，
    // 而深度偏移参数只在 enable 为真时生效。D3D12 那边只要
    // DepthBias 非零就生效 —— 又一处"零值不是默认值"的差异。
    raster.depthBiasEnable =
        (desc.raster.depth_bias != 0 || desc.raster.slope_scaled_depth_bias != 0.0f ||
         desc.raster.depth_bias_clamp != 0.0f)
            ? VK_TRUE
            : VK_FALSE;
    raster.depthBiasConstantFactor = static_cast<float>(desc.raster.depth_bias);
    raster.depthBiasClamp = desc.raster.depth_bias_clamp;
    raster.depthBiasSlopeFactor = desc.raster.slope_scaled_depth_bias;
    // lineWidth 只能为 1.0，除非开 wideLines 特性。
    // 填其它值在没开特性时是校验层错误。
    raster.lineWidth = 1.0f;

    // ── ⑥ 多重采样 ───────────────────────────────────────────────
    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisample.sampleShadingEnable = VK_FALSE;
    multisample.minSampleShading = 1.0f;
    multisample.pSampleMask = nullptr;
    multisample.alphaToCoverageEnable = VK_FALSE;
    multisample.alphaToOneEnable = VK_FALSE;
    // 【sample_count 字段：以前是"警告之后忽略"，现在改成拒绝】
    //
    // 旧写法只打印一句 "the value is ignored" 就继续往下走，
    // **返回一个能用的管线句柄** —— 调用方拿到的是一个 1x 的 PSO，
    // 而他要求的是 2x。也就是说"要求"与"结果"不一致，而程序照常运行。
    //
    // 为什么改成拒绝：D3D12 侧以前是**照单全收**（`SampleDesc = {sample_count, 0}`），
    // 建出一个 1x 渲染目标配不上的 PSO，到绘制时才炸。两个后端一个忽略、
    // 一个接受，**没有一个是"明确拒绝"** —— 而抽象层对同一个描述必须给出同一个结果。
    //
    // 取严的那一边：这个引擎里所有纹理与后备缓冲都是单采样的，
    // 所以 2x 的 PSO 谁也画不出来。拒绝比"忽略"诚实，也比"接受"安全。
    //
    // 【这一条是本轮被自己的探针抓出来的】我的检查清单扫描只看了
    // `if (...)` 存在与否，没看**里面有没有 return** —— 于是它把
    // "打印一句"当成了"拒绝"。第 6 条元教训（一条只打印、不改变控制流的
    // 检查等于没检查）就写在这个仓库里，而我在读扫描结果时没应用它。
    if (desc.sample_count != 1)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateRenderPipeline: sample_count=%u requested but only 1 "
                     "(no MSAA) is implemented. Refusing rather than ignoring: every texture "
                     "and back buffer here is single-sampled, so such a PSO could not be drawn "
                     "with.\n",
                     desc.sample_count);
        return {};
    }

    // ── ⑦ 深度/模板 ──────────────────────────────────────────────
    VkPipelineDepthStencilStateCreateInfo depth_stencil{};
    depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    // 【这些字段的默认值陷阱】VkPipelineDepthStencilStateCreateInfo 的
    // 零初始化会把 depthCompareOp 设成 VK_COMPARE_OP_NEVER（值 0）——
    // 那是"永远不通过"，与"不测深度"的表现**看起来一样**（什么都画不出来
    // 或者什么都通过，取决于你怎么读），但原因完全不同。
    // 所以下面每个字段都显式赋值。
    const bool has_depth = (desc.depth_format != TextureFormat::Unknown);
    depth_stencil.depthTestEnable =
        (has_depth && desc.depth_stencil.depth_test_enable) ? VK_TRUE : VK_FALSE;
    depth_stencil.depthWriteEnable =
        (has_depth && desc.depth_stencil.depth_write_enable) ? VK_TRUE : VK_FALSE;
    depth_stencil.depthCompareOp =
        has_depth ? ToVkCompareOp(desc.depth_stencil.depth_compare) : VK_COMPARE_OP_ALWAYS;
    depth_stencil.depthBoundsTestEnable = VK_FALSE;
    depth_stencil.minDepthBounds = 0.0f;
    depth_stencil.maxDepthBounds = 1.0f;
    // 【模板测试目前不支持 —— 与 sample_count 同一处改动、同一个理由】
    // 旧写法只打印一句 "ignored" 就继续，返回一个**没开模板的**管线，
    // 而调用方要求的是开模板。现在两个后端一致地拒绝。
    if (desc.depth_stencil.stencil_enable)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateRenderPipeline: stencil_enable requested but stencil "
                     "state is not implemented (the only depth format is D32_FLOAT, which has no "
                     "stencil component). Refusing rather than ignoring.\n");
        return {};
    }
    depth_stencil.stencilTestEnable = VK_FALSE;

    // ── ⑧ 颜色混合 ───────────────────────────────────────────────
    std::vector<VkPipelineColorBlendAttachmentState> blend_attachments;
    blend_attachments.reserve(desc.color_count);
    for (uint32_t i = 0; i < desc.color_count && i < 8; ++i)
    {
        VkPipelineColorBlendAttachmentState bs{};
        bs.blendEnable = desc.blend[i].enable ? VK_TRUE : VK_FALSE;
        bs.srcColorBlendFactor = ToVkBlendFactor(desc.blend[i].src_color);
        bs.dstColorBlendFactor = ToVkBlendFactor(desc.blend[i].dst_color);
        bs.colorBlendOp = ToVkBlendOp(desc.blend[i].color_op);
        bs.srcAlphaBlendFactor = ToVkBlendFactor(desc.blend[i].src_alpha);
        bs.dstAlphaBlendFactor = ToVkBlendFactor(desc.blend[i].dst_alpha);
        bs.alphaBlendOp = ToVkBlendOp(desc.blend[i].alpha_op);
        // 【write_mask 必须显式给出】零初始化会让它变成"不写任何通道" ——
        // 表现是完全黑屏，而没有任何报错。抽象层的 write_mask 默认 0x0F。
        bs.colorWriteMask = desc.blend[i].write_mask;
        blend_attachments.push_back(bs);
    }

    VkPipelineColorBlendStateCreateInfo color_blend{};
    color_blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    color_blend.logicOpEnable = VK_FALSE;
    color_blend.logicOp = VK_LOGIC_OP_COPY;
    color_blend.attachmentCount = static_cast<uint32_t>(blend_attachments.size());
    color_blend.pAttachments = blend_attachments.empty() ? nullptr : blend_attachments.data();

    // ── ⑨ dynamic rendering 的格式声明 ───────────────────────────
    //
    // 【这是 dynamic rendering 唯一"像传统 render pass"的地方】
    // 它要求 PSO 在创建时声明**附着点的格式**（这样驱动能提前编译），
    // 而附着点本身在录制时给出。
    //
    // 这与 D3D12 的 RTVFormats[] / DSVFormat 是同一个模型 ——
    // 也就是说抽象层的 color_formats[] / depth_format 在两个后端上
    // 语义完全一致。**这是抽象层设计得对的一处直接证据**：
    // 那两个字段当初是照 D3D12 写的，而 Vulkan 恰好也需要同样的信息。
    std::vector<VkFormat> color_formats;
    color_formats.reserve(desc.color_count);
    for (uint32_t i = 0; i < desc.color_count && i < 8; ++i)
    {
        color_formats.push_back(ToVkFormat(desc.color_formats[i]));
    }

    VkPipelineRenderingCreateInfo rendering_info{};
    rendering_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering_info.colorAttachmentCount = static_cast<uint32_t>(color_formats.size());
    rendering_info.pColorAttachmentFormats = color_formats.empty() ? nullptr : color_formats.data();
    rendering_info.depthAttachmentFormat =
        has_depth ? ToVkFormat(desc.depth_format) : VK_FORMAT_UNDEFINED;
    rendering_info.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;

    // ── ⑩ 组装 ───────────────────────────────────────────────────
    VkGraphicsPipelineCreateInfo pipeline_info{};
    pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    // pNext 挂上 dynamic rendering 的格式声明
    pipeline_info.pNext = &rendering_info;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth_stencil;
    pipeline_info.pColorBlendState = &color_blend;
    pipeline_info.pDynamicState = &dynamic_state;
    // 【Vulkan 的 PSO 内嵌 layout —— 见函数头的说明】
    pipeline_info.layout = layout->layout;
    pipeline_info.renderPass = VK_NULL_HANDLE;  // dynamic rendering 不用它
    pipeline_info.subpass = 0;
    pipeline_info.basePipelineHandle = VK_NULL_HANDLE;
    pipeline_info.basePipelineIndex = -1;

    VulkanPipelineEntry entry;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed pipeline>";
    entry.layout_handle = desc.layout;

    // 计时：PSO 创建是渲染启动阶段最贵的一步（Epic 提到按需创建
    // 可能 100ms+），所以它的耗时是一等 KPI。与 D3D12 侧同一个理由。
    const auto create_start = std::chrono::steady_clock::now();

    const VkResult r = vkCreateGraphicsPipelines(
        m_device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &entry.pipeline);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateGraphicsPipelines('%s') failed (%d). "
                     "Common causes: a format has no VkFormat mapping, the layout has a binding "
                     "the shader does not declare, or a required feature was not enabled at "
                     "device creation.\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        return {};
    }

    const auto create_end = std::chrono::steady_clock::now();
    const uint64_t elapsed_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(create_end - create_start).count());
    ++m_pipeline_stats.created_count;
    m_pipeline_stats.total_create_ms += elapsed_ms;

    // 【PSO 的命名要放在这里 —— 在耗时才计完、警告可能发出之前】
    // 因为下面那条 ">= 20 ms" 的警告里就打了 entry.name。
    // 如果命名失败（没装校验层）它照样打名字，所以两者互不依赖；
    // 但把命名放在计时之前、创建之后，语义上最清楚：
    // **对象一存在就有名字。**
    ApplyObjectName(
        VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<uint64_t>(entry.pipeline), entry.name);

    // 【与 D3D12 侧一样，超过 20ms 就警告】
    // PSO 创建是"平时看不见、偶发卡顿"的典型来源：它在渲染启动阶段
    // 一次性发生，而那一刻的卡顿很容易被归因到别处。
    if (elapsed_ms >= 20)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] PSO '%s' took %llu ms to create (>= 20 ms). "
                     "PSO creation is the usual cause of first-frame hitches.\n",
                     entry.name.c_str(),
                     static_cast<unsigned long long>(elapsed_ms));
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] pipeline created: %s (%u color target(s), depth=%s, %llu ms)\n",
                 entry.name.c_str(),
                 desc.color_count,
                 has_depth ? "yes" : "no",
                 static_cast<unsigned long long>(elapsed_ms));

    // 【登记进缓存 —— 顺序不能反】
    // 必须先 Allocate 拿到句柄、再写缓存。反过来会写进一个
    // 还没确定的句柄。而这里曾经在 D3D12 侧差点出问题：
    // 一次机械替换把 return 提到了缓存写入之前，缓存登记成了
    // 不可达代码 —— 编译器只报"index 未定义"，而真正的问题是
    // **PSO 缓存静默失效**（每帧重新编译，每个可能 100ms+）。
    const PipelineHandle handle = m_pipelines.Allocate(std::move(entry));
    m_pipeline_cache[content_hash] = handle;
    return handle;
}

PipelineStats VulkanDevice::GetPipelineStats() const
{
    return m_pipeline_stats;
}

// ─────────────────────────────────────────────────────────────────────
// 条目查询（命令列表用）
// ─────────────────────────────────────────────────────────────────────
const VulkanDevice::VulkanShaderEntry* VulkanDevice::GetShaderEntry(ShaderHandle handle) const
{
    return m_shaders.Get(handle);
}

const VulkanDevice::VulkanPipelineLayoutEntry*
VulkanDevice::GetPipelineLayoutEntry(PipelineLayoutHandle handle) const
{
    return m_pipeline_layouts.Get(handle);
}

const VulkanDevice::VulkanPipelineEntry* VulkanDevice::GetPipelineEntry(PipelineHandle handle) const
{
    return m_pipelines.Get(handle);
}

// ─────────────────────────────────────────────────────────────────────
// 销毁：着色器 / 管线 / 管线布局
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::Destroy(ShaderHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(ShaderHandle)"))
    {
        return;
    }
    VulkanShaderEntry released;
    if (!m_shaders.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_shaders.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(shader): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }
    // 【为什么这里不需要延迟销毁】VkShaderModule 只在
    // vkCreateGraphicsPipelines 期间被读取 —— 管线建好之后它就
    // 不再被引用了，规范明确允许立即销毁。
    //
    // 这是"哪些对象需要等 GPU"的一个具体判断，值得逐个想清楚，
    // 而不是一律塞进退役队列。
    if (released.module != VK_NULL_HANDLE)
    {
        vkDestroyShaderModule(m_device, released.module, nullptr);
    }
}

void VulkanDevice::Destroy(PipelineHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(PipelineHandle)"))
    {
        return;
    }
    VulkanPipelineEntry released;
    if (!m_pipelines.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_pipelines.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(pipeline): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }
    // 【VkPipeline 也可以在录制完成后立即销毁吗？】规范说：
    // 一个管线在**被 vkCmdBindPipeline 引用之后**，只要该命令缓冲
    // 还在执行，就不能销毁 —— 除非等到 GPU 完成。
    //
    // 严格说应该走退役队列。目前 Vulkan 侧还没有退役队列，
    // 所以这里保守地在 WaitIdle 之后销毁 —— 这比立即销毁安全，
    // 代价是销毁会阻塞。等退役队列落地（与 D3D12 侧同构）再改。
    if (released.pipeline != VK_NULL_HANDLE)
    {
        WaitIdle();
        vkDestroyPipeline(m_device, released.pipeline, nullptr);
    }
}

void VulkanDevice::Destroy(PipelineLayoutHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(PipelineLayoutHandle)"))
    {
        return;
    }
    VulkanPipelineLayoutEntry released;
    if (!m_pipeline_layouts.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_pipeline_layouts.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(pipeline layout): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    WaitIdle();

    // 【销毁顺序：先 layout，再 set layout】
    // VkPipelineLayout 引用 VkDescriptorSetLayout，所以要先释放前者。
    // 反过来的话校验层会报"对象仍被引用"。
    if (released.layout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(m_device, released.layout, nullptr);
    }
    for (VkDescriptorSetLayout set_layout : released.set_layouts)
    {
        if (set_layout != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(m_device, set_layout, nullptr);
        }
    }
}

}  // namespace Daedalus::RHI
