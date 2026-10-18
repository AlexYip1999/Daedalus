//
// Vulkan 后端：一次性提交（上传与创建期布局转换）
//
// 【这个文件解决的是什么问题】
//
// 有一类 GPU 工作不属于"帧"：把资源初始化好。它必须完成之后
// 调用者才能拿到句柄，而且它发生在帧循环之外（甚至在交换链存在之前）。
// D3D12 侧把它表达成"建 committed resource 时给一个 creation state"
// 加上"建 staging、CopyBufferRegion、然后靠帧循环里的 fence 收敛"。
// Vulkan 没有 creation state 这个概念 —— 图像的初始布局永远是
// UNDEFINED，要变成别的样子只能靠一条 vkCmdPipelineBarrier。
//
// 所以两个后端在**这个位置上形状不同**，而抽象层完全看不见它：
// CreateTexture / CreateBuffer 的签名里没有任何一处提到提交。
// 这正是"抽象边界定死、抽象机制后定"要挡掉的东西 ——
// 上层不该知道有一张图像曾经是 UNDEFINED。
//
// 配套的说明在 vulkan_device.hpp 的 OneTimeCommands 那一段。
//
#include "runtime/function/render/rhi/vulkan/vulkan_device.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

bool VulkanDevice::EnsureOneTimeResources()
{
    if (m_one_time_pool != VK_NULL_HANDLE && m_one_time_fence != VK_NULL_HANDLE)
    {
        return true;
    }
    if (m_device == VK_NULL_HANDLE)
    {
        return false;
    }

    if (m_one_time_pool == VK_NULL_HANDLE)
    {
        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        // 【TRANSIENT 是对的语义】这个池里的命令缓冲活得很短
        // （begin -> 记录几条 -> end -> 提交 -> 等 -> 释放）。
        // 它让驱动可以选择更适合短生命周期命令缓冲的内存。
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool_info.queueFamilyIndex = m_graphics_family;

        const VkResult r = vkCreateCommandPool(m_device, &pool_info, nullptr, &m_one_time_pool);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkCreateCommandPool(one-time) failed (%d)\n",
                         static_cast<int>(r));
            m_one_time_pool = VK_NULL_HANDLE;
            return false;
        }
    }

    if (m_one_time_fence == VK_NULL_HANDLE)
    {
        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        // 【不要 SIGNALED 初值】与帧槽的 fence 相反：那边要 SIGNALED
        // 初值是为了"第一帧不等"，而这里每次提交前都会 vkResetFences，
        // 所以初值无所谓 —— 但显式不设更清楚地表达了"这个 fence
        // 只用来等这一批命令"。
        fence_info.flags = 0;

        const VkResult r = vkCreateFence(m_device, &fence_info, nullptr, &m_one_time_fence);
        if (r != VK_SUCCESS)
        {
            std::fprintf(
                stderr, "[RHI][Vulkan] vkCreateFence(one-time) failed (%d)\n", static_cast<int>(r));
            m_one_time_fence = VK_NULL_HANDLE;
            return false;
        }
    }

    return true;
}

VulkanDevice::OneTimeCommands VulkanDevice::BeginOneTime()
{
    OneTimeCommands batch;
    if (!EnsureOneTimeResources())
    {
        return batch;
    }

    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = m_one_time_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;

    if (vkAllocateCommandBuffers(m_device, &alloc_info, &batch.cmd) != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkAllocateCommandBuffers(one-time) failed\n");
        batch.cmd = VK_NULL_HANDLE;
        return batch;
    }

    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    // 【ONE_TIME_SUBMIT 是准确的声明】这个命令缓冲只提交一次。
    // 它允许驱动跳过"为重复提交保留状态"的那部分开销。
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (vkBeginCommandBuffer(batch.cmd, &begin_info) != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkBeginCommandBuffer(one-time) failed\n");
        vkFreeCommandBuffers(m_device, m_one_time_pool, 1, &batch.cmd);
        batch.cmd = VK_NULL_HANDLE;
        return batch;
    }

    batch.ok = true;
    return batch;
}

bool VulkanDevice::EndOneTime(OneTimeCommands batch, const char* what)
{
    if (!batch.ok || batch.cmd == VK_NULL_HANDLE)
    {
        return false;
    }

    // 【失败路径也要释放命令缓冲】所以这里不用 early return 写成一串
    // "if fail { free; return false; }" —— 用一个 ok 标记走到底，
    // 出口只有一处。少了任何一处 free 都是真实的泄漏，
    // 而校验层只在 vkDestroyDevice 时才报，那时已经看不出是谁漏的。
    bool ok = true;

    if (vkEndCommandBuffer(batch.cmd) != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkEndCommandBuffer(%s) failed\n", what);
        ok = false;
    }

    if (ok)
    {
        // 【提交前必须 reset】fence 在上一批之后处于 signaled 状态，
        // 直接提交会触发 VUID-vkQueueSubmit-fence-00063。
        // 这个坑在帧循环那边踩过一次（见 EndFrame 的说明），
        // 这里是同一个坑的第二个位置 —— 说明它不是"帧循环特有的"，
        // 而是"任何复用的 fence 都有的"。
        if (vkResetFences(m_device, 1, &m_one_time_fence) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkResetFences(%s) failed\n", what);
            ok = false;
        }
    }

    if (ok)
    {
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &batch.cmd;
        // 【没有信号量】这条路径与交换链完全无关：不等任何东西，
        // 也不让任何人等它。同步全部由下面那个 fence 承担 ——
        // "提交之后立刻等它完成"就是全部时序要求。
        submit.waitSemaphoreCount = 0;
        submit.signalSemaphoreCount = 0;

        if (vkQueueSubmit(m_graphics_queue, 1, &submit, m_one_time_fence) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkQueueSubmit(%s) failed\n", what);
            ok = false;
        }
    }

    if (ok)
    {
        // 【无限等待】这批命令只有几条拷贝/屏障，没有窗口依赖，
        // 不可能永远不完成。用超时只会把"驱动挂了"翻译成"超时"，
        // 反而更难查。
        const VkResult r = vkWaitForFences(m_device, 1, &m_one_time_fence, VK_TRUE, UINT64_MAX);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkWaitForFences(%s) failed (%d)\n",
                         what,
                         static_cast<int>(r));
            ok = false;
        }
    }

    vkFreeCommandBuffers(m_device, m_one_time_pool, 1, &batch.cmd);
    return ok;
}

bool VulkanDevice::UploadBufferViaStaging(
    VkBuffer dst, uint64_t dst_offset, const void* data, uint64_t size, const char* name)
{
    if (data == nullptr || size == 0)
    {
        return true;  // 没有东西要传，不是错误
    }

    // ── ① staging 缓冲 ───────────────────────────────────────────
    //
    // 【为什么不能直接 vkMapMemory 写进目标缓冲】
    // 因为目标是 DEVICE_LOCAL 内存 —— CPU 寻址不到它。
    // vkMapMemory 在那种内存上**可能返回一个无效指针而不报错**，
    // 于是 memcpy 到野指针。这不是理论风险：Vulkan 规范里
    // 映射不可见内存是未定义行为，而驱动完全可以"成功返回"。
    // 所以中间必须有一块 HOST_VISIBLE 的缓冲。
    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = size;
    buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer staging = VK_NULL_HANDLE;
    VkResult r = vkCreateBuffer(m_device, &buf_info, nullptr, &staging);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkCreateBuffer('%s') failed (%d)\n",
                     name,
                     static_cast<int>(r));
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(m_device, staging, &req);

    // 找一块 HOST_VISIBLE | HOST_COHERENT 的内存。
    // 【为什么要求 COHERENT】不 coherent 的话 CPU 写完必须
    // vkFlushMappedMemoryRanges，否则 GPU 可能读到旧数据 ——
    // 而那个症状是"数据有时对有时不对"。staging 只活几微秒，
    // 不值得为它引入一次显式 flush 的机会。
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = UINT32_MAX;

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(m_physical_device, &mem_props);

    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i)
    {
        const bool supported = (req.memoryTypeBits & (1u << i)) != 0;
        const VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        const bool wanted = (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
                            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        if (supported && wanted)
        {
            alloc.memoryTypeIndex = i;
            break;
        }
    }

    if (alloc.memoryTypeIndex == UINT32_MAX)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] no HOST_VISIBLE|HOST_COHERENT memory type for staging "
                     "buffer '%s'\n",
                     name);
        vkDestroyBuffer(m_device, staging, nullptr);
        return false;
    }

    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(m_device, &alloc, nullptr, &staging_memory);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkAllocateMemory('%s') failed (%d)\n",
                     name,
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, staging, nullptr);
        return false;
    }
    vkBindBufferMemory(m_device, staging, staging_memory, 0);

    void* mapped = nullptr;
    r = vkMapMemory(m_device, staging_memory, 0, size, 0, &mapped);
    if (r != VK_SUCCESS || mapped == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkMapMemory('%s') failed (%d)\n",
                     name,
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, staging, nullptr);
        vkFreeMemory(m_device, staging_memory, nullptr);
        return false;
    }
    std::memcpy(mapped, data, static_cast<size_t>(size));
    vkUnmapMemory(m_device, staging_memory);

    // ── ② 提交拷贝，并在同一次提交里让写入对后续工作可见 ──────────
    OneTimeCommands batch = BeginOneTime();
    bool ok = batch.ok;

    if (ok)
    {
        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = dst_offset;
        region.size = size;
        vkCmdCopyBuffer(batch.cmd, staging, dst, 1, &region);

        // 【这一条屏障是补上的，而它曾经缺失】
        //
        // 缺它的症状是"看起来完全正常"：拷贝发出去了，fence 也等到了，
        // 后面 GPU 读这个缓冲**多数时候**读到的是新数据。
        // 因为 vkWaitForFences 只保证"写入对**主机**可见" ——
        // 它是 host 侧的同步点。而后续提交里的着色器读，是**设备侧**的
        // 读取，两者之间并没有建立内存依赖。
        //
        // Vulkan 里跨提交的设备侧可见性靠的是屏障（或信号量）。
        // 我们的这条一次性提交没有信号量（signalSemaphoreCount = 0），
        // 所以必须在**同一次提交内**发一条屏障，把 TRANSFER_WRITE
        // 变成后续所有阶段可读。
        //
        // 【与 D3D12 的对照】那边的 UploadBufferInitialData 收一个
        // "最终状态"，在拷贝之后发一条 COPY_DEST -> 最终状态的屏障。
        // 两个后端做的是同一件事，只是 Vulkan 这里没有"状态"可声明，
        // 只能直接表达成 stage/access 的转换。
        //
        // 【为什么必须发生在同一次提交里】
        // 放到外面（比如靠调用方的 Transition）不行：调用方拿到句柄时
        // 上传早已完成，它无从知道需要补这样一条屏障。
        // **后端自己的实现细节造成的同步需求，必须由后端自己满足。**
        VkBufferMemoryBarrier avail{};
        avail.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        avail.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        avail.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        avail.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        avail.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        avail.buffer = dst;
        avail.offset = dst_offset;
        avail.size = size;

        // dst 阶段取 ALL_COMMANDS：上传的缓冲可能被当作顶点 / 索引 /
        // 常量 / 存储缓冲中的任何一种，而**这个函数不知道**（desc 在
        // 调用方手里）。与其让每个调用点传一个 stage 进来，不如在这里
        // 用最宽的掩码 —— 代价是一次多余的同步，收益是它不可能漏。
        vkCmdPipelineBarrier(batch.cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0,
                             0, nullptr,
                             1, &avail,
                             0, nullptr);
    }

    ok = EndOneTime(batch, name) && ok;

    // ── ③ 拆掉 staging ───────────────────────────────────────────
    //
    // 【顺序是安全的】EndOneTime 内部已经 vkWaitForFences 等到拷贝
    // 完成，"拷贝完成"就意味着 staging 缓冲不再被 GPU 使用。
    // 这里不需要额外的 WaitIdle —— 那会顺带把整条队列也等干净，
    // 代价远大于收益。
    vkDestroyBuffer(m_device, staging, nullptr);
    vkFreeMemory(m_device, staging_memory, nullptr);

    if (!ok)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging upload for '%s' FAILED; "
                     "the destination contents are undefined\n",
                     name);
    }
    return ok;
}

// ─────────────────────────────────────────────────────────────────────
// 图像：创建期布局转换
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::TransitionImageOneTime(VkImage image,
                                          VkImageLayout from,
                                          VkImageLayout to,
                                          VkImageAspectFlags aspect,
                                          const char* name)
{
    if (image == VK_NULL_HANDLE)
    {
        return false;
    }

    // 【from == to 时什么都不做，但**不能**改成"跳过整条提交"】
    // 一次 vkCmdPipelineBarrier 里 srcLayout == dstLayout 是合法的
    // （它退化成一次纯内存依赖），但它是多余的。真正要小心的是
    // 调用者期待"这次调用之后 layout 就是 to" —— 那在 from == to 时
    // 本来就成立，所以直接返回是安全的。
    if (from == to)
    {
        return true;
    }

    OneTimeCommands batch = BeginOneTime();
    if (!batch.ok)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] TransitionImageOneTime('%s'): could not begin a "
                     "command buffer\n",
                     name);
        return false;
    }

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    // 整个 mip 链与全部数组层一起转 —— 创建期的图像还没被任何人用过，
    // 分部分转只会制造"某几层是 UNDEFINED"的中间态。
    barrier.subresourceRange.aspectMask = aspect;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

    // 【srcAccessMask 的规则】from 是 UNDEFINED 时必须是 0 ——
    // "之前的访问"在逻辑上不存在。这条在 vulkan_command_list.cpp 的
    // Transition 里也写过一次，两处是同一个规范要求。
    barrier.srcAccessMask = (from == VK_IMAGE_LAYOUT_UNDEFINED) ? 0 : VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;

    // 【阶段用 ALL_COMMANDS】创建期不需要精细同步（前面没有任何
    // 未完成的工作），用最宽的阶段掩码既正确又省得想错。
    // 帧内的转换则必须精确 —— 见 vulkan_command_list.cpp 的 ToVkState。
    vkCmdPipelineBarrier(batch.cmd,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0,
                         0,
                         nullptr,
                         0,
                         nullptr,
                         1,
                         &barrier);

    if (!EndOneTime(batch, name))
    {
        std::fprintf(
            stderr, "[RHI][Vulkan] TransitionImageOneTime('%s'): submit/wait failed\n", name);
        return false;
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 图像：创建期上传
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::UploadImageViaStaging(const TextureMapEntry& entry, const void* data)
{
    if (data == nullptr)
    {
        return true;
    }

    // 【与 D3D12 侧最省事的一处差异：行距】
    // D3D12 的 CopyTextureRegion 要求 staging 里每一行按
    // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT（256 字节）对齐，
    // 于是上传紧凑数据必须**逐行拷贝**并重排行距
    // （见 d3d12_texture.cpp 的 UploadTextureInitialData）。
    //
    // Vulkan 的 VkBufferImageCopy 用 bufferRowLength **以纹素为单位**
    // 描述行距，而且允许为 0 —— 0 的含义就是"紧密排布"。
    // 于是这里可以把整块数据一次 memcpy 进 staging，不需要重排。
    // 少掉的那段逐行拷贝代码不是"简化"，是两个 API 的约束本来就不同。

    // 每个像素的字节数。mip 0 的大小就是整块数据的下界。
    const uint32_t bytes_per_pixel = [&]
    {
        switch (entry.info.format)
        {
            case TextureFormat::R8_UNORM: return 1u;
            case TextureFormat::R8G8B8A8_UNORM:
            case TextureFormat::R8G8B8A8_UNORM_SRGB:
            case TextureFormat::B8G8R8A8_UNORM:
            case TextureFormat::B8G8R8A8_UNORM_SRGB:
            case TextureFormat::R16G16_FLOAT:
            case TextureFormat::R32_FLOAT:
            case TextureFormat::D32_FLOAT: return 4u;
            case TextureFormat::R16_FLOAT: return 2u;
            case TextureFormat::R16G16B16A16_FLOAT: return 8u;
            case TextureFormat::R32G32_FLOAT: return 8u;
            case TextureFormat::R32G32B32_FLOAT: return 12u;
            case TextureFormat::R32G32B32A32_FLOAT: return 16u;
            default: return 0u;
        }
    }();

    if (bytes_per_pixel == 0 || entry.info.mip_levels != 1 || entry.info.array_size != 1)
    {
        // 【明确不支持而不是猜】mip 链与数组层的紧凑布局有多种约定，
        // "猜一种"会得到方向错误的排查。当前 TextureDesc::initial_data
        // 的注释已经写明"仅支持紧凑布局的整块上传（教学够用）"。
        std::fprintf(stderr,
                     "[RHI][Vulkan] UploadImageViaStaging('%s'): only single-mip, single-layer "
                     "uploads are supported (mips=%u, layers=%u, %u bytes/px)\n",
                     entry.name.c_str(),
                     static_cast<unsigned>(entry.info.mip_levels),
                     static_cast<unsigned>(entry.info.array_size),
                     bytes_per_pixel);
        return false;
    }

    const uint64_t size = static_cast<uint64_t>(entry.info.width) * entry.info.height *
                          entry.info.depth * bytes_per_pixel;

    // ── staging 缓冲（与缓冲上传同一套步骤，只是用途位不同）─────
    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = size;
    buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer staging = VK_NULL_HANDLE;
    VkResult r = vkCreateBuffer(m_device, &buf_info, nullptr, &staging);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkCreateBuffer(image '%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(m_device, staging, &req);

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(m_physical_device, &mem_props);

    uint32_t mem_type = UINT32_MAX;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i)
    {
        const bool supported = (req.memoryTypeBits & (1u << i)) != 0;
        const VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        if (supported && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0)
        {
            mem_type = i;
            break;
        }
    }
    if (mem_type == UINT32_MAX)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] no HOST_VISIBLE|HOST_COHERENT memory for staging "
                     "image '%s'\n",
                     entry.name.c_str());
        vkDestroyBuffer(m_device, staging, nullptr);
        return false;
    }

    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = mem_type;

    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(m_device, &alloc, nullptr, &staging_memory);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkAllocateMemory(image '%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, staging, nullptr);
        return false;
    }
    vkBindBufferMemory(m_device, staging, staging_memory, 0);

    void* mapped = nullptr;
    r = vkMapMemory(m_device, staging_memory, 0, size, 0, &mapped);
    if (r != VK_SUCCESS || mapped == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] staging vkMapMemory(image '%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, staging, nullptr);
        vkFreeMemory(m_device, staging_memory, nullptr);
        return false;
    }
    std::memcpy(mapped, data, static_cast<size_t>(size));
    vkUnmapMemory(m_device, staging_memory);

    // ── 提交 vkCmdCopyBufferToImage ──────────────────────────────
    OneTimeCommands batch = BeginOneTime();
    bool ok = batch.ok;

    if (ok)
    {
        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        // 【0 表示"紧密排布"，单位是纹素而不是字节】
        // 这是与 D3D12 的 RowPitch（字节、必须 256 对齐）最容易混的一处。
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = (entry.info.format == TextureFormat::D32_FLOAT)
                                               ? VK_IMAGE_ASPECT_DEPTH_BIT
                                               : VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {entry.info.width, entry.info.height, entry.info.depth};

        vkCmdCopyBufferToImage(
            batch.cmd, staging, entry.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    ok = EndOneTime(batch, entry.name.c_str()) && ok;

    vkDestroyBuffer(m_device, staging, nullptr);
    vkFreeMemory(m_device, staging_memory, nullptr);
    return ok;
}

}  // namespace Daedalus::RHI
