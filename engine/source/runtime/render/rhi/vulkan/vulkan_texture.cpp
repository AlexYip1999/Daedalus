//
// Vulkan 后端：纹理创建与销毁
//
// 【这个文件与 D3D12 侧 d3d12_texture.cpp 的对照，是本项目最集中的
//  "同一个抽象概念在两个 API 上形状不同"的样本】
//
// | 概念 | D3D12 | Vulkan |
// |---|---|---|
// | 资源与内存 | committed resource 一步到位 | VkImage 与 VkDeviceMemory 分开，要自己查需求、选内存类型、bind |
// | 初始状态 | CreateCommittedResource 收一个 creation state | **没有这个概念**，图像永远是 UNDEFINED，要自己发屏障 |
// | 视图 | CreateRenderTargetView / CreateDepthStencilView 写进描述符堆 | VkImageView 是独立对象，且**渲染目标也要一个** |
// | 上传路径 | staging + CopyTextureRegion | staging + vkCmdCopyBufferToImage |
// | 行距对齐 | 256 字节（D3D12_TEXTURE_DATA_PITCH_ALIGNMENT） | 只要满足 bufferImageGranularity，通常宽松得多 |
//
// 其中"没有 creation state"是最值得记住的一条：D3D12 允许你
// **声明**一个资源创建时就处于某个状态，而 Vulkan 要求你**做到**它。
// 后者更接近事实（刚分配的内存本来就没有内容），但要求后端自己想清楚
// "什么时候把 layout 转过去"。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"
#include "runtime/render/rhi/vulkan/vulkan_translate.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

namespace
{

// 深度/模板格式要选 DEPTH 的 aspect，颜色格式选 COLOR。
//
// 【为什么这件事不能靠格式名字猜】D32_FLOAT 显然只可能是深度，
// 但将来加入 D24_UNORM_S8_UINT 时就是 DEPTH|STENCIL 两位。
// 现在只有浮点深度格式，所以按 TextureFormat 判断即可 ——
// 等到引入模板时这里必须改，而改的地方**只有这一处**（两个后端各一处）。
bool IsDepthTextureFormat(TextureFormat format)
{
    return format == TextureFormat::D32_FLOAT;
}

// 【这个函数的意义在于"只有一个地方决定 aspect"】
// 创建视图、创建期屏障、上传拷贝三处都要 aspect，而三处标错
// 都是硬错误（校验层直接拒绝）。让它们都调这一个函数，
// 将来加入模板格式时只需要改这一处 —— 而如果三处各写一个三元表达式，
// 漏改一处的症状是"纹理创建成功但当作深度用时完全没有深度测试"。
VkImageAspectFlags TextureAspect(TextureFormat format)
{
    return IsDepthTextureFormat(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 创建
// ─────────────────────────────────────────────────────────────────────
TextureHandle VulkanDevice::CreateTexture(const TextureDesc& desc)
{
    if (desc.width == 0 || desc.height == 0)
    {
        std::fprintf(
            stderr, "[RHI][Vulkan] CreateTexture: zero extent (%ux%u)\n", desc.width, desc.height);
        return {};
    }

    const VkFormat format = ToVkFormat(desc.format);
    if (format == VK_FORMAT_UNDEFINED)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateTexture: format %s is not a valid texture format\n",
                     ToString(desc.format));
        return {};
    }

    const bool is_depth = IsDepthTextureFormat(desc.format);

    // ── ① VkImage ────────────────────────────────────────────────
    //
    // 【usage 必须把"将来要拿它做什么"一次说全】
    // D3D12 的 resource flags 只管"能不能建视图"，而 Vulkan 的
    // VkImageUsageFlags 直接约束**每一种用法**：少了
    // COLOR_ATTACHMENT_BIT 就不能当渲染目标（校验层报
    // VUID-VkImageCreateInfo-usage），少了 TRANSFER_DST_BIT
    // 就不能上传。而且它是创建时定死的，事后改不了。
    //
    // 所以这里采取"宁可多标"的策略，但**只多标真正无害的那些**：
    //   SAMPLED      总是加上 —— 纹理就是拿来采样的；
    //   TRANSFER_SRC/DST 总是加上 —— 回读与上传都要用；
    //   附件位按用途加；
    //   STORAGE 只在 allow_uav 时加 —— **它不是无害的**：
    //     带 STORAGE 的图像在很多驱动上会失去压缩，代价是真实的带宽。
    //     这与 d3d12_texture.cpp 里 ALLOW_UNORDERED_ACCESS 同一个道理。
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (is_depth)
    {
        usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    else if (desc.is_render_target)
    {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (desc.allow_uav && !is_depth)
    {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }

    VkImageCreateInfo image_info{};
    image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = format;
    image_info.extent = {desc.width, desc.height, 1};
    image_info.mipLevels = desc.mip_levels;
    image_info.arrayLayers = desc.array_size;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    // 【OPTIMAL 而不是 LINEAR】LINEAR 是给 CPU 直接读写的
    // （相当于 D3D12 的 ROW_MAJOR 布局），GPU 采样它极慢。
    // 教学阶段不需要 CPU 直接映射纹理，所以统一 OPTIMAL。
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = usage;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // 【初始布局只有 UNDEFINED 这一个合法值】
    // 规范要求 initialLayout 必须是 UNDEFINED 或 PREINITIALIZED，
    // 填别的会被校验层直接拒绝。这与 D3D12 的 creation state 形成
    // 鲜明对比 —— 那边你可以声明"它已经处于 PIXEL_SHADER_RESOURCE"。
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    TextureMapEntry entry;
    entry.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    entry.info.width = desc.width;
    entry.info.height = desc.height;
    entry.info.depth = desc.depth;
    entry.info.mip_levels = desc.mip_levels;
    entry.info.array_size = desc.array_size;
    entry.info.format = desc.format;
    entry.info.is_valid = true;
    entry.is_back_buffer = false;
    entry.has_view = true;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed texture>";

    VkResult r = vkCreateImage(m_device, &image_info, nullptr, &entry.image);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateImage('%s', %ux%u %s) failed (%d)\n",
                     entry.name.c_str(),
                     desc.width,
                     desc.height,
                     ToString(desc.format),
                     static_cast<int>(r));
        return {};
    }

    // 与 CreateBuffer 同一处判断、同一个理由：名字在创建时已知，
    // 就在这里交给调试工具。见 vulkan_buffer.cpp 里那段说明。
    ApplyObjectName(VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(entry.image), entry.name);

    // ── ② 分配并绑定内存 ─────────────────────────────────────────
    //
    // 【这是 Vulkan 比 D3D12 多出来的一整段】
    // D3D12 的 CreateCommittedResource 把"资源 + 内存"一步做完，
    // Vulkan 必须：查需求 -> 从物理设备的 memoryTypes 里挑一个
    // -> 分配 -> bind。这三步每一步都可能失败，而且失败原因不同
    // （需求没满足 / 没有合适的内存类型 / 分配不出来），
    // 所以报错要分开报。
    //
    // 【挑 DEVICE_LOCAL】纹理是给 GPU 读的，落在那上面最快。
    // 与 d3d12_texture.cpp 里"DEFAULT 堆"是同一个决定。
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(m_device, entry.image, &req);

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(m_physical_device, &mem_props);

    uint32_t mem_type = UINT32_MAX;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i)
    {
        const bool supported = (req.memoryTypeBits & (1u << i)) != 0;
        const bool wanted =
            (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        if (supported && wanted)
        {
            mem_type = i;
            break;
        }
    }

    if (mem_type == UINT32_MAX)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateTexture('%s'): no DEVICE_LOCAL memory type satisfies "
                     "the image requirements (0x%X)\n",
                     entry.name.c_str(),
                     req.memoryTypeBits);
        vkDestroyImage(m_device, entry.image, nullptr);
        return {};
    }

    VkMemoryAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = req.size;
    alloc_info.memoryTypeIndex = mem_type;

    VkDeviceMemory memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(m_device, &alloc_info, nullptr, &memory);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkAllocateMemory('%s', %llu bytes) failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<unsigned long long>(req.size),
                     static_cast<int>(r));
        vkDestroyImage(m_device, entry.image, nullptr);
        return {};
    }

    r = vkBindImageMemory(m_device, entry.image, memory, 0);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkBindImageMemory('%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyImage(m_device, entry.image, nullptr);
        vkFreeMemory(m_device, memory, nullptr);
        return {};
    }
    entry.memory = memory;

    // ── ③ VkImageView ────────────────────────────────────────────
    //
    // 【为什么渲染目标也要视图】D3D12 里"当渲染目标"是靠 RTV 描述符
    // 表达的，而 Vulkan 的渲染目标在 framebuffer 里就是一个 VkImageView。
    // 所以**两种用途共用同一个视图** —— 这也是为什么这里只有一个
    // view 字段，而 D3D12TextureEntry 里有 rtvs 数组和 dsv。
    VkImageViewCreateInfo view_info{};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = entry.image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = format;
    view_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY};
    // 【aspect 写错是"创建成功但完全不能用"的典型】
    // 颜色图像配 DEPTH aspect 会创建失败；深度图像配 COLOR aspect
    // 在部分驱动上**能创建成功**，然后在渲染时静默失去深度测试。
    view_info.subresourceRange.aspectMask = TextureAspect(desc.format);
    view_info.subresourceRange.baseMipLevel = 0;
    view_info.subresourceRange.levelCount = desc.mip_levels;
    view_info.subresourceRange.baseArrayLayer = 0;
    view_info.subresourceRange.layerCount = desc.array_size;

    r = vkCreateImageView(m_device, &view_info, nullptr, &entry.view);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateImageView('%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyImage(m_device, entry.image, nullptr);
        vkFreeMemory(m_device, memory, nullptr);
        return {};
    }

    // ── ④ 把 layout 变成真的 ─────────────────────────────────────
    //
    // 【顺序很重要：先转 layout，再上传】
    // 上传要求图像处于 TRANSFER_DST_OPTIMAL。反过来（先传再转）
    // 就是"往一张没准备好的图像里写"，校验层会报
    // VUID-vkCmdCopyBufferToImage-dstImageLayout。
    //
    // 【为什么无数据时也要转】见 vulkan_device.hpp 里 OneTimeCommands
    // 的说明：让**记账成真**。不转的话记录的初始状态与物理布局
    // 不一致，于是调用者按查询结果写 before 就会被报成"不符"。
    const VkImageLayout initial_layout = ToVkState(desc.initial_state).layout;
    const VkImageLayout upload_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageAspectFlags aspect = TextureAspect(desc.format);

    if (desc.initial_data != nullptr)
    {
        // 上传路径：UNDEFINED -> TRANSFER_DST ->（拷贝）-> initial_state
        if (!TransitionImageOneTime(
                entry.image, VK_IMAGE_LAYOUT_UNDEFINED, upload_layout, aspect, entry.name.c_str()))
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateTexture('%s'): could not move the image to "
                         "TRANSFER_DST; releasing it.\n",
                         entry.name.c_str());
            vkDestroyImageView(m_device, entry.view, nullptr);
            vkDestroyImage(m_device, entry.image, nullptr);
            vkFreeMemory(m_device, memory, nullptr);
            return {};
        }

        if (!UploadImageViaStaging(entry, desc.initial_data))
        {
            // 【上传失败也返回空句柄，与缓冲侧同一个判断】
            // 一张内容未定义的纹理表现为"采样到全黑"或"采样到垃圾"，
            // 而"创建成功但内容是错的"比"创建失败"难查得多。
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateTexture('%s'): staging upload failed; "
                         "releasing it.\n",
                         entry.name.c_str());
            vkDestroyImageView(m_device, entry.view, nullptr);
            vkDestroyImage(m_device, entry.image, nullptr);
            vkFreeMemory(m_device, memory, nullptr);
            return {};
        }
    }

    // 【第二次转换的 from 必须与上一次的 to 对上】
    // 有上传时是 TRANSFER_DST_OPTIMAL -> initial_layout；
    // 没有上传时是 UNDEFINED -> initial_layout（一步到位）。
    // 写错的表现是校验层报 oldLayout 不符 —— 而那是**真的不符**，
    // 因为物理布局确实不是你以为的那个。
    const VkImageLayout move_from =
        (desc.initial_data != nullptr) ? upload_layout : VK_IMAGE_LAYOUT_UNDEFINED;
    if (!TransitionImageOneTime(entry.image, move_from, initial_layout, aspect, entry.name.c_str()))
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateTexture('%s'): could not move the image to its "
                     "initial layout; releasing it.\n",
                     entry.name.c_str());
        vkDestroyImageView(m_device, entry.view, nullptr);
        vkDestroyImage(m_device, entry.image, nullptr);
        vkFreeMemory(m_device, memory, nullptr);
        return {};
    }

    entry.layout = initial_layout;

    // 【这一行曾经让 Vulkan 的 cube 探针崩了整整一轮】
    //
    // 第一版写的是 `%ux%u %s%s%s` —— 只有 **3** 个 %s，
    // 而字段其实有 4 个（format / 颜色标记 / 深度标记 / 已上传标记）。
    // 于是 10 个参数配 9 个转换，从缺失的那一格开始**全体错位**：
    //   `%u` 读到了 const char*（打印出垃圾数字）
    //   最后一个 `%s` 读到了 desc.array_size（整数 1）当作指针
    //   -> 解引用地址 0x1 -> ucrtbased.dll 里访问违例
    //
    // 【真正值得记的不是这个笔误，而是为什么它花了一整轮才找到】
    // 编译器**早就精确报出来了**，四条：
    //   C4477  format string '%u' requires 'unsigned int', but
    //          variadic argument 7 has type 'const char *'
    //   C4313  '%u' in format string conflicts with argument 7
    //   C4477  format string '%s' requires 'char *', but
    //          variadic argument 9 has type 'unsigned int'
    //   C4474  too many arguments passed for format string
    //
    // 而我每一条构建命令都写着 `... | Select-String -Pattern "error"`。
    // 也就是说：**不是没有检查，是我把检查的输出过滤掉了。**
    // 一条被过滤掉的警告，与一条不存在的警告，后果完全一样。
    //
    // 所以除了修好这一行，CMake 里把那几个 C4xxx 升成了错误 ——
    // 这类警告没有误报，永远指向真 bug，不该靠"记得看"来兜住。
    std::fprintf(stderr,
                 "[RHI][Vulkan] texture created: '%s' %ux%u %s%s%s%s (mips=%u, layers=%u, %s)\n",
                 entry.name.c_str(),
                 desc.width,
                 desc.height,
                 ToString(desc.format),
                 desc.is_render_target ? " [color attachment]" : "",
                 is_depth ? " [depth attachment]" : "",
                 desc.initial_data ? " [uploaded]" : "",
                 static_cast<unsigned>(desc.mip_levels),
                 static_cast<unsigned>(desc.array_size),
                 ToString(desc.initial_state));

    return m_textures.Allocate(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 销毁
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::Destroy(TextureHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(TextureHandle)"))
    {
        return;
    }
    TextureMapEntry released;
    if (!m_textures.Release(handle, released))
    {
        // 【这一处原来是"两种情况共用一句话"，与另外十五个重载都不一样】
        //
        // 原来的写法是一句无条件的
        //     "Destroy(texture): invalid or already-destroyed handle"
        // 而项目里其余每一个 Destroy 重载（两个后端、八种资源）都是**分开**的：
        //     重复销毁（槽位还在、世代没变） -> **静默**
        //     悬垂句柄（槽位已被复用）       -> 报出来，带上 idx/gen
        //
        // 理由写在同一批的其它重载里：重复销毁是上层的常见写法
        // （"路径 A 和路径 B 都负责清理"），报错只会刷屏；
        // 而悬垂句柄意味着**这次 Destroy 释放的是别人的资源** ——
        // 那是真正的 bug，必须报。
        //
        // 原来的写法两头都错：把无害的那半报了（刷屏），
        // 把危险的那半和它混成同一句话（分不出来）。
        if (handle.IsValid() && handle.index < m_textures.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(texture): stale handle (idx=%u gen=%u) -- "
                         "the slot was already released and possibly reused. Destroying with a "
                         "stale handle releases whatever now lives in that slot.\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    if (released.image == VK_NULL_HANDLE)
    {
        return;
    }

    // 【Vulkan 没有退役队列，所以这里必须等】
    // D3D12 侧靠 per-frame fence 判断"GPU 用完了没有"，Vulkan 侧的
    // 等效设施还没做（见 design doc 的 M5 待办）。在那之前保守等待：
    // 立刻销毁一张还在被 GPU 读的纹理是**未定义行为**，
    // 而且校验层只会报一句含糊的 "object is in use"。
    WaitIdle();

    // 【顺序：先视图，后图像】视图引用图像，反过来销毁会留下悬垂引用。
    // 这是 Vulkan 里几乎每条父子关系都成立的规则。
    if (released.has_view && released.view != VK_NULL_HANDLE)
    {
        vkDestroyImageView(m_device, released.view, nullptr);
    }

    // 【后备缓冲的 VkImage 不能销毁】它归交换链所有。
    // 这正是 is_back_buffer 这个标记存在的唯一理由 ——
    // 解析、查询、转换三条路径都不需要它。
    if (!released.is_back_buffer)
    {
        vkDestroyImage(m_device, released.image, nullptr);
        if (released.memory != VK_NULL_HANDLE)
        {
            vkFreeMemory(m_device, released.memory, nullptr);
        }
    }
}

}  // namespace Daedalus::RHI
