//
// Vulkan 后端：缓冲与内存分配
//
// 【这一块是 Vulkan 与 D3D12 差异最大的地方，值得先看清再写】
//
//   D3D12：资源与内存是**一起**创建的
//          CreateCommittedResource(heap_props, desc, ...) 一次搞定，
//          你只说"我要 DEFAULT/UPLOAD/READBACK 堆"，驱动负责一切。
//
//   Vulkan：资源与内存是**分开**的
//          vkCreateBuffer        -> 只创建一个"句柄"，还不占内存
//          vkGetBufferMemoryRequirements -> 问它需要什么内存
//          vkAllocateMemory      -> 分配一块内存
//          vkBindBufferMemory    -> 把两者绑起来
//
// 多出来的这三步不是仪式 —— 它们让 **内存别名（aliasing）** 成为可能：
// 多个资源可以绑到同一块内存的不同偏移上（显存复用），
// 也可以绑到同一偏移上（原地复用，例如把一张纹理的内存当作
// 一个 staging 缓冲用）。D3D12 的 committed resource 做不到这些，
// 那需要 ID3D12Heap + CreatePlacedResource（我们没有用）。
//
// 【本阶段的选择：一个资源一块内存（不别名）】
// 别名是 M7 render graph 的事（UE 文档警告别名后 "prior art contents
// will be garbage"）。现在做它只会引入"资源之间互相踩内存"这类
// 极难归因的错误。
//
// 【但"分开"这件事本身必须体现出来】—— 因为它解释了为什么
// Vulkan 侧需要 memory type 的选择逻辑，而 D3D12 侧只需要三个枚举。
// ─────────────────────────────────────────────────────────────────────
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

namespace
{

// ─────────────────────────────────────────────────────────────────────
// 内存类型选择
//
// 【这是 Vulkan 独有的一步，D3D12 完全没有对应物】
//
// 物理设备报告一组"内存类型"（memory types），每个有自己的
// 属性位（DEVICE_LOCAL / HOST_VISIBLE / HOST_COHERENT / HOST_CACHED）
// 和所属的堆（heap）。资源对内存有**要求**（memoryTypeBits 掩码），
// 而我们在这个掩码里挑一个满足需求的。
//
// 【三条规则，按优先级】
//   1) CPU 要读写的（回读、常量缓冲）-> 必须 HOST_VISIBLE，
//      且**优先 HOST_COHERENT** —— 不 coherent 的话写完之后要
//      手动 vkFlushMappedMemoryRanges，而忘了 flush 的表现是
//      "GPU 读到旧数据"，极难查。
//   2) 只要 GPU 快的（顶点、纹理）-> 优先 DEVICE_LOCAL。
//   3) 两者都要（集成显卡上常常是同一块内存）-> 优先 DEVICE_LOCAL
//      且 HOST_VISIBLE。
//
// 【为什么不用"设备本地且主机可见"就万事大吉】
// 独显上那通常**不存在** —— 显存不是 CPU 能寻址的。
// 所以回读缓冲与常量缓冲只能落在系统内存里（HOST_VISIBLE），
// 而顶点缓冲落在显存里（DEVICE_LOCAL）+ 上传中转。
// 这与 D3D12 的 UPLOAD/DEFAULT 二分是同一件事的两个名字。
// ─────────────────────────────────────────────────────────────────────
struct MemorySelection
{
    uint32_t type_index{0xFFFFFFFFu};
    bool coherent{false};
};

MemorySelection ChooseMemoryType(VkPhysicalDevice physical_device,
                                 uint32_t type_bits,
                                 bool need_host_visible,
                                 bool prefer_device_local)
{
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(physical_device, &mem);

    MemorySelection best;
    int best_score = -1;

    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
    {
        if ((type_bits & (1u << i)) == 0)
        {
            continue;  // 资源不接受这个类型
        }

        const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
        const bool host_visible = (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        const bool host_coherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        const bool device_local = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;

        if (need_host_visible && !host_visible)
        {
            continue;
        }

        // 打分：满足硬需求的类型里，按"我们更想要什么"排序。
        int score = 0;
        if (need_host_visible && host_coherent)
        {
            score += 4;
        }  // 省掉 flush
        if (prefer_device_local && device_local)
        {
            score += 2;
        }
        // 不需要 host 可见时，device_local 是唯一重要的
        if (!need_host_visible && device_local)
        {
            score += 4;
        }

        if (score > best_score)
        {
            best_score = score;
            best.type_index = i;
            best.coherent = host_coherent;
        }
    }

    return best;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 缓冲创建
// ─────────────────────────────────────────────────────────────────────
BufferHandle VulkanDevice::CreateBuffer(const BufferDesc& desc)
{
    if (desc.size == 0)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateBuffer: size is 0\n");
        return {};
    }

    // ── 用途决定内存属性 ─────────────────────────────────────────
    //
    // 【与 D3D12 的 ChooseHeapType 是同一个判断，只是换了一套机制】
    // D3D12：返回一个堆类型枚举，CreateCommittedResource 用它。
    // Vulkan：没有堆类型，只有一个**属性组合**要在 memory type 里挑。
    //
    // 判定规则与 D3D12 侧逐条对应：
    //   CpuWritable + CopyDst  -> 回读缓冲（CPU 读、GPU 写）
    //   CpuWritable            -> 每帧写一次的常量环缓冲
    //   其余                    -> 显存（顶点、索引、纹理）
    const bool cpu_writable = HasFlag(desc.usage, BufferUsage::CpuWritable);
    const bool copy_dst = HasFlag(desc.usage, BufferUsage::CopyDst);

    // 【回读缓冲也必须 HOST_VISIBLE】它是 CPU 读的 —— 而
    // "CPU 读"与"CpuWritable"在抽象层里共用同一个标志位。
    // 这是抽象层的一处**真实粗糙**：D3D12 那边靠 heap type 区分
    // UPLOAD 与 READBACK，而抽象层只给了 CpuWritable 一个标志。
    // 我们沿用 D3D12 侧的判据（CpuWritable + CopyDst = 回读），
    // 于是两个后端语义一致 —— 一致的粗糙好过各自精确。
    const bool need_host_visible = cpu_writable;

    VkBufferCreateInfo buffer_info{};
    buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_info.size = desc.size;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // 【usage 位必须覆盖实际用途】漏一个的症状是校验层报错或者
    // 驱动拒绝 —— 而 vkCreateBuffer 成功不等于它能被用在那个用途上。
    buffer_info.usage = 0;
    if (HasFlag(desc.usage, BufferUsage::Vertex))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::Index))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::Constant))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::ShaderResource))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::UnorderedAccess))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::CopySrc))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if (HasFlag(desc.usage, BufferUsage::CopyDst))
    {
        buffer_info.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }

    // ── 一个"后端自己该加的"位 ───────────────────────────────────
    //
    // 带 initial_data 的 device-local 缓冲要经 staging 上传，而
    // vkCmdCopyBuffer 的**目标必须带 TRANSFER_DST** —— 少了它校验层报
    // VUID-vkCmdCopyBuffer-dstBuffer-00120。
    //
    // 【为什么不让调用方去传 BufferUsage::CopyDst】
    // 因为"这个缓冲会被当作拷贝目标"这件事**不是调用方的意图**，
    // 而是本后端实现上传的方式造成的。D3D12 上根本没有这个概念：
    // CopyBufferRegion 对任何缓冲都能用，不需要任何 flag。
    //
    // 也就是说：抽象层的 BufferUsage 表达的是"上层要拿它做什么"
    // （顶点 / 索引 / 常量 / 着色器资源），而 TRANSFER_DST 是
    // **Vulkan 特有的、由实现细节派生出来的要求**。
    // 把后者推到调用方，等于要求调用方知道"这个后端用 staging 上传" ——
    // 抽象边界立刻破掉，而且换一个后端（D3D12）时那个参数就是噪音。
    //
    // 【这与 SetVertexBuffer 的 usage 检查不矛盾】
    // 那里拦的是"调用方说的用途与缓冲实际能力不符"（Vertex 位是
    // 调用方自己声明的），是调用方的错；这里补的是调用方无从声明的位。
    // 判据很简单：**这个信息调用方有没有？** 有就该他声明，没有就该后端补。
    if (desc.initial_data != nullptr && !need_host_visible)
    {
        buffer_info.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }

    if (buffer_info.usage == 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateBuffer('%s'): usage is empty. Vulkan requires at least "
                     "one usage bit -- there is no 'untyped buffer'.\n",
                     desc.debug_name ? desc.debug_name : "?");
        return {};
    }

    VulkanBufferEntry entry;
    entry.size = desc.size;
    entry.stride = desc.stride;
    entry.usage = desc.usage;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed buffer>";

    // 初始状态：调用公共层的 InitialBufferState —— 与 D3D12 侧**同一个函数**。
    //
    // 【这里原本是手写的另一套判据】
    // 它只看 `BufferUsage::CopyDst`，而 D3D12 侧看的是堆类型
    // （READBACK 堆，条件是 `CpuWritable && CopyDst`）。
    // 两边在"带 CopyDst 但不带 CpuWritable"时答案不同 ——
    // 而这个函数收进公共层之后，那种分歧在结构上就不可能出现。
    // 完整说明见 types.hpp 的 InitialBufferState。
    entry.state = InitialBufferState(desc.usage);

    VkResult r = vkCreateBuffer(m_device, &buffer_info, nullptr, &entry.buffer);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateBuffer('%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        return {};
    }

    // 【创建成功的那一刻就命名 —— 而不是等调用方再调一次 SetObjectName】
    //
    // 理由与 D3D12 侧一致（那边从第一天起就是在这里 SetName 的）：
    // debug_name 在**创建时就已经知道了**，让调用方为了抓帧好看
    // 再补一次 SetObjectName，等于把"默认就没有名字"当成常态。
    //
    // 而这一步的成本是零：没装校验层时 ApplyObjectName 直接早退。
    // 所以这里不需要 `if (m_caps.debug_layer_enabled)` ——
    // 判断在 ApplyObjectName 里，只有一处。
    ApplyObjectName(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<uint64_t>(entry.buffer), entry.name);

    // ── 查询内存要求并分配 ───────────────────────────────────────
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(m_device, entry.buffer, &req);

    const MemorySelection sel = ChooseMemoryType(m_physical_device,
                                                 req.memoryTypeBits,
                                                 need_host_visible,
                                                 /*prefer_device_local=*/!need_host_visible);
    if (sel.type_index == 0xFFFFFFFFu)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateBuffer('%s'): no memory type satisfies %s "
                     "(memoryTypeBits=0x%X).\n",
                     entry.name.c_str(),
                     need_host_visible ? "HOST_VISIBLE" : "the resource's requirements",
                     req.memoryTypeBits);
        vkDestroyBuffer(m_device, entry.buffer, nullptr);
        return {};
    }

    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = sel.type_index;

    r = vkAllocateMemory(m_device, &alloc, nullptr, &entry.memory);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkAllocateMemory(%llu bytes, type %u) for '%s' failed (%d)\n",
                     static_cast<unsigned long long>(req.size),
                     sel.type_index,
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, entry.buffer, nullptr);
        return {};
    }

    r = vkBindBufferMemory(m_device, entry.buffer, entry.memory, 0);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkBindBufferMemory('%s') failed (%d)\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        vkDestroyBuffer(m_device, entry.buffer, nullptr);
        vkFreeMemory(m_device, entry.memory, nullptr);
        return {};
    }

    entry.host_visible = need_host_visible;
    entry.coherent = sel.coherent;

    // ── initial_data 上传 ────────────────────────────────────────
    //
    // 【两条路，取决于内存落在哪里 —— 这不是优化，是正确性问题】
    //   HOST_VISIBLE（UPLOAD 堆的对应物）：CPU 直接映射写入。
    //   DEVICE_LOCAL（DEFAULT 堆的对应物）：CPU **寻址不到**，
    //       必须经 staging 缓冲 + 一次提交。见 vulkan_upload.cpp。
    //
    // 【本轮补上了第二条路】在此之前 DEVICE_LOCAL 的 initial_data
    // 只打印一行"staging 路径还没实现"。那行字是诚实的，但它让
    // **整条顶点/索引缓冲路径在 Vulkan 上不可用** —— 立方体探针
    // 要的正是 DEFAULT 堆 + staging。所以它不是"以后再说"，
    // 而是 M4 在 Vulkan 上的前置条件。
    if (desc.initial_data != nullptr)
    {
        if (need_host_visible)
        {
            void* mapped = nullptr;
            r = vkMapMemory(m_device, entry.memory, 0, desc.size, 0, &mapped);
            if (r != VK_SUCCESS)
            {
                std::fprintf(stderr,
                             "[RHI][Vulkan] vkMapMemory('%s') for initial data failed (%d)\n",
                             entry.name.c_str(),
                             static_cast<int>(r));
            }
            else
            {
                std::memcpy(mapped, desc.initial_data, static_cast<size_t>(desc.size));
                // 【coherent 时不需要 flush】不 coherent 的内存必须
                // 显式 flush，否则 GPU 可能读到旧数据 —— 而那个症状
                // 是"数据有时对有时不对"，最难查的一类。
                if (!entry.coherent)
                {
                    VkMappedMemoryRange range{};
                    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                    range.memory = entry.memory;
                    range.offset = 0;
                    range.size = VK_WHOLE_SIZE;
                    vkFlushMappedMemoryRanges(m_device, 1, &range);
                }
                vkUnmapMemory(m_device, entry.memory);
            }
        }
        else if (!UploadBufferViaStaging(
                     entry.buffer, 0, desc.initial_data, desc.size, entry.name.c_str()))
        {
            // 【失败时释放并返回空句柄】与"上传失败但对象有效"不同：
            // 对 DEVICE_LOCAL 缓冲来说，内容没上去就等于这个缓冲
            // 完全没用（它唯一的用途就是喂给 GPU）。返回一个内容
            // 未定义的顶点缓冲只会画出垃圾几何，而且不报错。
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateBuffer('%s'): staging upload failed; "
                         "the buffer is unusable, releasing it.\n",
                         entry.name.c_str());
            vkDestroyBuffer(m_device, entry.buffer, nullptr);
            vkFreeMemory(m_device, entry.memory, nullptr);
            return {};
        }
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] buffer created: '%s' %llu bytes, usage=0x%X, memory type %u "
                 "(%s%s)\n",
                 entry.name.c_str(),
                 static_cast<unsigned long long>(desc.size),
                 static_cast<unsigned>(desc.usage),
                 sel.type_index,
                 need_host_visible ? "host-visible" : "device-local",
                 sel.coherent ? ", coherent" : "");

    return m_buffers.Allocate(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 缓冲查询
// ─────────────────────────────────────────────────────────────────────
Device::BufferInfo VulkanDevice::GetBufferInfo(BufferHandle handle) const
{
    BufferInfo info;
    const VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        return info;
    }
    info.size = entry->size;
    info.usage = entry->usage;
    info.current_state = entry->state;
    info.is_valid = entry->buffer != VK_NULL_HANDLE;
    return info;
}

void VulkanDevice::SetResourceState(BufferHandle handle, ResourceState state)
{
    // 【P1c / R-05：公共写入口】与 Texture 版同义：只更新记账、不插屏障。
    // Vulkan 缓冲没有 layout，状态就是 `VulkanBufferEntry::state` 一处。
    VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry != nullptr)
    {
        entry->state = state;
    }
}

// ─────────────────────────────────────────────────────────────────────
// 映射
//
// 【Vulkan 的映射比 D3D12 更"细"】
//   D3D12：Map(resource, subresource, range, &ptr) —— 整资源
//   Vulkan：vkMapMemory(device, memory, offset, size, flags, &ptr)
//           —— 按**内存**映射，可以映射其中一段
//
// 而且 Vulkan 允许"映射一次、长期持有"（与 D3D12 的常驻映射同理）。
// 我们按 D3D12 侧的形态做：第一次映射时缓存指针，之后直接返回 ——
// 于是两个后端的调用方看到的时序约束完全一样。
//
// 【一个必须自己撞一次的约束】映射需要内存是 HOST_VISIBLE 的。
// 映射一块 DEVICE_LOCAL 内存在 Vulkan 上不是"失败"，而是
// **校验层错误 + 可能返回一个无效指针** —— 比 D3D12 更危险
// （D3D12 的 Map 会直接返回 E_INVALIDARG）。
// 所以这里提前检查并明确报出来。
// ─────────────────────────────────────────────────────────────────────
Device::MappedBuffer VulkanDevice::MapBuffer(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "MapBuffer"))
    {
        return MappedBuffer{};
    }
    MappedBuffer out;

    VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] MapBuffer: invalid handle\n");
        return out;
    }
    if (!entry->host_visible)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] MapBuffer('%s'): this buffer is in DEVICE_LOCAL memory and "
                     "cannot be mapped by the CPU. Add BufferUsage::CpuWritable at creation.\n",
                     entry->name.c_str());
        return out;
    }

    if (entry->mapped == nullptr)
    {
        const VkResult r = vkMapMemory(m_device, entry->memory, 0, entry->size, 0, &entry->mapped);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkMapMemory('%s') failed (%d)\n",
                         entry->name.c_str(),
                         static_cast<int>(r));
            return out;
        }
    }

    out.data = entry->mapped;
    out.size = entry->size;
    // 【行距是**回读路径**填的，不是这里】与 D3D12 侧同一条纪律：
    // 行距由后端在拷贝时决定并回报。Vulkan 的行距约束比 D3D12 宽松
    // （见 QueryTextureCopyRequirements），所以它可能是紧凑值。
    out.row_pitch = entry->readback_row_pitch;
    out.is_valid = true;
    return out;
}

void VulkanDevice::UnmapBuffer(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "UnmapBuffer"))
    {
        return;
    }
    VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr || entry->mapped == nullptr)
    {
        return;
    }

    // 【Vulkan 与 D3D12 在 Unmap 上的一个真实差异】
    //   D3D12 的 Unmap 接受一个"写了哪些字节"的范围，驱动据此 flush。
    //   Vulkan 的 vkUnmapMemory **没有范围参数** —— flush 是单独的
    //   vkFlushMappedMemoryRanges 调用。
    //
    // 所以这里在 unmap 之前 flush（如果内存不 coherent）。
    // 顺序不能反：unmap 之后就不能再 flush 那块映射了。
    if (!entry->coherent)
    {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = entry->memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(m_device, 1, &range);
    }

    vkUnmapMemory(m_device, entry->memory);
    entry->mapped = nullptr;
}

// ─────────────────────────────────────────────────────────────────────
// 回读所需大小
//
// 【Vulkan 这里比 D3D12 简单，而那是一个真实的优势】
//   D3D12：行距必须对齐到 D3D12_TEXTURE_DATA_PITCH_ALIGNMENT（256 字节）
//   Vulkan：只要求"行对齐到格式的最小对齐"（通常 1 或 4 字节），
//           通过 vkGetPhysicalDeviceImageFormatProperties 的
//           bufferRowLength 隐含表达
//
// 所以同一张 1919 宽的纹理，D3D12 需要 7936 字节/行，
// Vulkan 只需要 7676。**这正是当初把 row_pitch 从公共 API 里
// 拿掉、改成"由后端决定并回报"的原因** —— 如果它当初是必填参数，
// 上层就会被迫按 256 对齐，而 Vulkan 上那是纯浪费。
// ─────────────────────────────────────────────────────────────────────
TextureCopyRequirements VulkanDevice::QueryTextureCopyRequirements(const TextureCopy& region) const
{
    TextureCopyRequirements out;

    const TextureMapEntry* entry = m_textures.Get(region.texture);
    if (entry == nullptr || !entry->info.is_valid)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] QueryTextureCopyRequirements: invalid texture handle\n");
        return out;
    }

    // 每像素字节数。与 D3D12 侧同一张表 —— 两边的格式枚举是同一套。
    //
    // 【这张表以前是本文件里手抄的一份，而它对 R32G32B32_FLOAT 是错的】
    // 手抄版没有列这个格式，落到 `default: return 4u`，而正确值是 12。
    // 公共层的 GetFormatByteSize 覆盖每一个枚举值，直接用它。
    const uint32_t bytes_per_pixel = GetFormatByteSize(entry->info.format);
    if (bytes_per_pixel == 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyBufferToTexture('%s'): texture format %d has no defined "
                     "byte size.\n",
                     entry->name.c_str(),
                     static_cast<int>(entry->info.format));
        return out;
    }

    // 【Vulkan 的行距没有 256 约束】用紧凑行距。
    // 调用方明确要求了行距时用它（并自己做对齐）。
    const uint32_t tight_pitch = region.width * bytes_per_pixel;
    out.row_pitch = (region.desired_row_pitch != 0) ? region.desired_row_pitch : tight_pitch;
    out.total_bytes = static_cast<uint64_t>(out.row_pitch) * region.height * region.depth;

    // 【P1c-1 / R-06：VkBufferImageCopy::bufferOffset 必须是 4 的倍数】
    // 与 D3D12 的 512 相差 128 倍 —— 公共层必须能拿到这个数字，
    // 否则同一段调用代码在两边只有一边能跑。
    out.dst_offset_alignment = 4;
    return out;
}

// ─────────────────────────────────────────────────────────────────────
// 条目查询与回读行距
// ─────────────────────────────────────────────────────────────────────
const VulkanDevice::VulkanBufferEntry* VulkanDevice::GetBufferEntry(BufferHandle handle) const
{
    return m_buffers.Get(handle);
}

VulkanDevice::VulkanBufferEntry* VulkanDevice::GetBufferEntryMutable(BufferHandle handle)
{
    return m_buffers.Get(handle);
}

void VulkanDevice::SetReadbackRowPitch(BufferHandle handle, uint32_t row_pitch)
{
    VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry != nullptr)
    {
        entry->readback_row_pitch = row_pitch;
    }
}

// ─────────────────────────────────────────────────────────────────────
// 缓冲销毁
//
// 【Vulkan 的销毁顺序与 D3D12 不同：先 buffer，后 memory】
// D3D12 的 committed resource 是一体的（Release 一次全释放），
// 而 Vulkan 分开创建就要分开销毁 —— 而且**顺序不能反**：
// 释放内存时如果还有缓冲绑在上面，校验层会报
// "memory still bound"。
//
// 【为什么这里立即销毁而不走退役队列】
// 严格说应该等 GPU 用完 —— 而 Vulkan 侧还没有退役队列。
// 现在是 WaitIdle 之后销毁（比立即销毁安全，代价是阻塞）。
// 等退役队列落地（与 D3D12 侧同构）再改。
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::Destroy(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(BufferHandle)"))
    {
        return;
    }
    VulkanBufferEntry released;
    if (!m_buffers.Release(handle, released))
    {
        // 与 D3D12 侧同样的判断：重复 Destroy 是上层的常见写法，不报错；
        // 但**悬垂句柄**（槽位已被复用）值得报 —— 区分方式是
        // "槽位存在但世代不匹配"。
        if (handle.IsValid() && handle.index < m_buffers.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(buffer): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    WaitIdle();

    // 【映射必须解除】否则 vkFreeMemory 会因为"内存仍被映射"而
    // 触发校验层错误。这是一个很容易漏的细节 —— 它只在
    // "缓冲被映射过、又没显式 unmap"时出现。
    if (released.mapped != nullptr)
    {
        vkUnmapMemory(m_device, released.memory);
    }
    if (released.buffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(m_device, released.buffer, nullptr);
    }
    if (released.memory != VK_NULL_HANDLE)
    {
        vkFreeMemory(m_device, released.memory, nullptr);
    }
}

}  // namespace Daedalus::RHI
