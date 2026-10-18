//
// Vulkan 后端：BindGroup（描述符集）
//
// 【这是抽象层与 Vulkan 之间最后一处结构性差异，值得先看清】
//
//   D3D12：描述符是**堆里的位置**。
//          你从一个描述符堆里切一段出来（我们叫 DescriptorRange），
//          然后 vkCmdBindGraphicsRootDescriptorTable 那一类的调用
//          把这个 GPU 指针交给命令列表。
//          **没有"描述符集对象"** —— 绑定就是换一个指针。
//
//   Vulkan：描述符集是**独立对象**。
//          vkAllocateDescriptorSets(descriptorPool, setLayout) 得到
//          一个 VkDescriptorSet，然后 vkUpdateDescriptorSets 往里写，
//          最后 vkCmdBindDescriptorSets(layout, firstSet, set) 绑定。
//          它必须显式分配、显式更新、显式释放（或由池整体重置）。
//
// 【抽象层的 BindGroup 是哪一边的形状】
// BindGroupDesc { layout, set, items[] } -> 一次创建、之后只绑定。
// 这个形状**两边都装得下**：
//   D3D12  创建时把描述符写进持久区，绑定 = 换 GPU 指针
//   Vulkan 创建时分配描述符集并写入，绑定 = vkCmdBindDescriptorSets
//
// 也就是说抽象层选的是"创建时定、绑定时只切指针"这个模型 ——
// 而它恰好是 D3D12 的天然形态。Vulkan 侧要多做两步（分配 + 更新），
// 但那两步都发生在**创建时**，不影响绑定路径的形状。
//
// 【描述符池：本阶段用一个全局池，不按帧分槽】
// D3D12 侧的描述符分配器是**按 frame slot 分槽**的（见
// d3d12_descriptor_allocator）—— 因为描述符堆里的内容在命令列表
// 引用它期间不能改。Vulkan 的描述符集有同样的约束，但我们的
// BindGroup 是**创建时写入、之后只读**的，所以一个全局池就够。
//
// 按帧分槽是"每帧重写描述符"那种模型才需要的。等 M6 的材质系统
// 需要每帧更新描述符时再引入 —— 现在引入只会多一层没人用的结构。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"

#include <cstdio>

namespace Daedalus::RHI
{

namespace
{

// 抽象层的 BindingType -> Vulkan 描述符类型。
//
// 【CombinedTextureSampler 在 Vulkan 上是原生支持的，但我们不用它】
// Vulkan 有 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER，而 D3D12 没有
// 对应物（那边纹理与采样器是两个独立的绑定）。抽象层保留了这个类型，
// 但**两个后端都按"分开的两个绑定"实现** —— 让抽象层偏向 Vulkan
// 就等于让 D3D12 后端无法实现。这是"取交集"的一个具体例子。
VkDescriptorType ToVkDescriptorType(BindingType type)
{
    switch (type)
    {
        case BindingType::UniformBuffer: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case BindingType::StorageBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case BindingType::SampledTexture: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case BindingType::StorageTexture: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case BindingType::Sampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
        case BindingType::CombinedTextureSampler:
            // 不该走到这里 —— CreatePipelineLayout 已经拒绝了这个类型。
            return VK_DESCRIPTOR_TYPE_MAX_ENUM;
    }
    return VK_DESCRIPTOR_TYPE_MAX_ENUM;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 描述符池
//
// 【尺寸怎么给】Vulkan 要求你在创建池时**声明各类描述符的最大数量**，
// 而不是像 D3D12 那样给一个堆的总容量。给少了的后果是
// vkAllocateDescriptorSets 返回 VK_ERROR_OUT_OF_POOL_MEMORY ——
// 而那是个"资源耗尽"错误，排查方向容易跑到别处。
//
// 这里的数字按当前场景的需要给，并留出余量。等描述符需求真的
// 增长时应该做的是**池按需增长或分块**，而不是把这个数字调大 ——
// 一个巨大的静态池会白占显存，而它的大小与实际用量无关。
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::EnsureDescriptorPool()
{
    if (m_descriptor_pool != VK_NULL_HANDLE)
    {
        return true;
    }

    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 256},
    };

    VkDescriptorPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    // 【FREE_DESCRIPTOR_SET 必须开】
    // 不开的话，vkFreeDescriptorSets 是非法的，单个 BindGroup 的销毁
    // 就只能靠 vkResetDescriptorPool —— 而后者会让池里**所有**描述符集
    // 一起失效，于是销毁一个 BindGroup 会连带作废其它还活着的。
    //
    // 那个症状是"销毁 A 之后 B 也不工作了"，极难归因到池的标志位。
    info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    info.maxSets = 512;
    info.poolSizeCount = static_cast<uint32_t>(std::size(sizes));
    info.pPoolSizes = sizes;

    const VkResult r = vkCreateDescriptorPool(m_device, &info, nullptr, &m_descriptor_pool);
    if (r != VK_SUCCESS)
    {
        std::fprintf(
            stderr, "[RHI][Vulkan] vkCreateDescriptorPool failed (%d)\n", static_cast<int>(r));
        m_descriptor_pool = VK_NULL_HANDLE;
        return false;
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] descriptor pool created: maxSets=512, "
                 "ubo/srv/uav/sampler = 256/256/256/256\n");
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// BindGroup 创建
// ─────────────────────────────────────────────────────────────────────
BindGroupHandle VulkanDevice::CreateBindGroup(const BindGroupDesc& desc)
{
    const VulkanPipelineLayoutEntry* layout = m_pipeline_layouts.Get(desc.layout);
    if (layout == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateBindGroup: invalid layout handle\n");
        return {};
    }

    // 【set 号是值，不是下标 —— 与 D3D12 侧那个坑同一个教训】
    // layout->set_layouts 按 set 值索引（空洞填的是空布局），
    // 而 set_present 记录"原本有没有声明过"。
    // 用 srv/sampler 是否为 0xFFFFFFFF 判断会把"声明过但为空"
    // 误判成"没声明过"。
    if (desc.set >= layout->set_layouts.size() || !layout->set_present[desc.set])
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateBindGroup: set %u is not declared in this layout "
                     "(highest declared set is %zu).\n",
                     desc.set,
                     layout->set_layouts.empty() ? 0 : layout->set_layouts.size() - 1);
        return {};
    }

    if (!EnsureDescriptorPool())
    {
        return {};
    }

    VkDescriptorSetLayout set_layout = layout->set_layouts[desc.set];
    if (set_layout == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateBindGroup: set %u has a null layout\n", desc.set);
        return {};
    }

    // ── ① 分配描述符集 ───────────────────────────────────────────
    VkDescriptorSetAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc.descriptorPool = m_descriptor_pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &set_layout;

    VulkanBindGroupEntry entry;
    entry.set = desc.set;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed bind group>";

    VkResult r = vkAllocateDescriptorSets(m_device, &alloc, &entry.set_handle);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkAllocateDescriptorSets('%s') failed (%d). If this is "
                     "VK_ERROR_OUT_OF_POOL_MEMORY, the descriptor pool is exhausted -- see "
                     "EnsureDescriptorPool.\n",
                     entry.name.c_str(),
                     static_cast<int>(r));
        return {};
    }

    // 【VkDescriptorSet 也能命名，而它是最容易被忽略的一个】
    // 因为在 D3D12 那边根本没有对应物 —— 那边"绑一组资源"是一个
    // 根参数加一堆 GPU 虚拟地址，不是对象，所以没有名字可给。
    // 这正是同一个抽象操作在两个后端上**存在形态不同**的例子：
    // Vulkan 有对象可以命名，D3D12 没有。抓帧时看到的那一栏
    // 因此天然是不对称的，而这不是缺陷，是 API 形状的差异。
    ApplyObjectName(
        VK_OBJECT_TYPE_DESCRIPTOR_SET, reinterpret_cast<uint64_t>(entry.set_handle), entry.name);

    // ── ② 写入描述符 ─────────────────────────────────────────────
    //
    // 【这里与 D3D12 侧的一处真实差异：写入是"批量提交"的】
    //   D3D12：CreateConstantBufferView / CreateShaderResourceView
    //          这类调用直接写进描述符堆的指定位置。
    //   Vulkan：先在 CPU 上填一组 VkWriteDescriptorSet，
    //          再一次性 vkUpdateDescriptorSets 提交。
    //
    // 批量的好处是驱动可以合并内部状态更新；代价是调用方要自己
    // 保证 pBufferInfo / pImageInfo 指向的数组**活到调用结束**——
    // 那是很容易写出悬垂指针的地方（它们不是被拷贝的）。
    std::vector<VkDescriptorBufferInfo> buffer_infos;
    std::vector<VkDescriptorImageInfo> image_infos;
    std::vector<VkWriteDescriptorSet> writes;
    buffer_infos.reserve(desc.items.size());
    image_infos.reserve(desc.items.size());
    writes.reserve(desc.items.size());

    for (const BindGroupItem& item : desc.items)
    {
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = entry.set_handle;
        // 【binding 号就是寄存器号 —— 与 D3D12 侧同一个约定】
        write.dstBinding = item.binding;
        write.dstArrayElement = 0;
        // 【BindGroupItem 没有 count 字段】抽象层的一个 BindGroupItem
        // 描述一个绑定，而 bindless 的"无界数组"是通过
        // BindGroupDesc::is_bindless 表达的（M6 才启用）。
        // 所以这里恒为 1 —— 写成 item.count 会编译失败，
        // 而那个失败正好提醒了这件事。
        write.descriptorCount = 1;
        write.descriptorType = ToVkDescriptorType(item.type);

        if (write.descriptorType == VK_DESCRIPTOR_TYPE_MAX_ENUM)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CreateBindGroup('%s'): binding %u has an unsupported "
                         "type (%d). Note CombinedTextureSampler is deliberately unsupported -- "
                         "use SampledTexture + Sampler.\n",
                         entry.name.c_str(),
                         item.binding,
                         static_cast<int>(item.type));
            return {};
        }

        if (item.type == BindingType::UniformBuffer || item.type == BindingType::StorageBuffer)
        {
            const VulkanBufferEntry* b = m_buffers.Get(item.buffer);
            if (b == nullptr || b->buffer == VK_NULL_HANDLE)
            {
                std::fprintf(stderr,
                             "[RHI][Vulkan] CreateBindGroup('%s'): binding %u has an invalid "
                             "buffer\n",
                             entry.name.c_str(),
                             item.binding);
                return {};
            }

            VkDescriptorBufferInfo bi{};
            bi.buffer = b->buffer;
            bi.offset = item.offset;
            // 【size 为 0 表示"到缓冲末尾"】与 D3D12 侧同一个约定。
            // 填 0 而不是实际大小是有意的：它让"只知道句柄不知道大小"
            // 的调用方也能写对。
            bi.range = (item.size != 0) ? item.size : VK_WHOLE_SIZE;
            buffer_infos.push_back(bi);

            write.pBufferInfo = &buffer_infos.back();
        }
        else
        {
            // ── 纹理与采样器 ─────────────────────────────────────────
            //
            // 【Vulkan 与 D3D12 在这一格上的形状差异最大】
            //
            //   D3D12 ：SRV 里**内嵌**格式与维度（CreateShaderResourceView
            //           收一个 D3D12_SHADER_RESOURCE_VIEW_DESC），
            //           采样器则是描述符堆里另一格。
            //   Vulkan：VkDescriptorImageInfo 只是 (sampler, imageView, layout)
            //           三元组 —— **格式不在这里**，它烘在 VkImageView 里
            //           （创建视图时定的），而布局必须**现在**就告诉驱动。
            //
            // 第三项 imageLayout 是 Vulkan 独有的要求，也是最容易漏的：
            // 它必须与"这个 BindGroup 被使用时图像实际所处的 layout"一致。
            // 我们统一用 SHADER_READ_ONLY_OPTIMAL，因为那正是
            // ResourceState::ShaderResource 的映射 —— 也就是说
            // **调用方必须先把纹理 Transition 到 ShaderResource，
            // 再把它放进 BindGroup**。写错的表现是校验层报
            // VUID-VkDescriptorImageInfo-imageLayout-00344，或者在部分
            // 驱动上静默采样到垃圾。
            if (item.type == BindingType::Sampler)
            {
                const SamplerEntry* s = m_samplers.Get(item.sampler);
                if (s == nullptr || s->sampler == VK_NULL_HANDLE)
                {
                    std::fprintf(stderr,
                                 "[RHI][Vulkan] CreateBindGroup('%s'): binding %u has an invalid "
                                 "sampler handle\n",
                                 entry.name.c_str(),
                                 item.binding);
                    return {};
                }

                VkDescriptorImageInfo ii{};
                ii.sampler = s->sampler;
                ii.imageView = VK_NULL_HANDLE;  // 纯采样器绑定没有视图
                ii.imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // 同上，被忽略
                image_infos.push_back(ii);

                write.pImageInfo = &image_infos.back();
            }
            else if (item.type == BindingType::SampledTexture ||
                     item.type == BindingType::StorageTexture)
            {
                const TextureMapEntry* t = m_textures.Get(item.texture);
                if (t == nullptr || t->view == VK_NULL_HANDLE)
                {
                    std::fprintf(stderr,
                                 "[RHI][Vulkan] CreateBindGroup('%s'): binding %u has an invalid "
                                 "texture handle\n",
                                 entry.name.c_str(),
                                 item.binding);
                    return {};
                }

                // 【存储纹理走 GENERAL，采样纹理走 SHADER_READ_ONLY】
                // 这是两个不同的 layout，而不是"随便选一个能用的"。
                // 存储纹理要能被着色器写，而写入要求 GENERAL。
                VkDescriptorImageInfo ii{};
                ii.sampler = VK_NULL_HANDLE;
                ii.imageView = t->view;
                ii.imageLayout = (item.type == BindingType::StorageTexture)
                                   ? VK_IMAGE_LAYOUT_GENERAL
                                   : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                image_infos.push_back(ii);

                write.pImageInfo = &image_infos.back();
            }
            else
            {
                // CombinedTextureSampler 走不到这里 —— ToVkDescriptorType
                // 已经把它判成 MAX_ENUM 并在上面报过错。
                std::fprintf(stderr,
                             "[RHI][Vulkan] CreateBindGroup('%s'): binding %u has an unhandled "
                             "binding type\n",
                             entry.name.c_str(),
                             item.binding);
                return {};
            }
        }

        writes.push_back(write);
    }

    // 【pBufferInfo / pImageInfo 指向 vector 里的元素 —— 这里必须一次提交】
    // 上面的 push_back 可能让 vector 重新分配，从而让先前记录的指针失效。
    // vkUpdateDescriptorSets 读取的是**最终**的指针值，所以只要在
    // 全部 push_back 完成之后才调用它，就是安全的。
    // 反过来（边填边提交）就是一个真实的悬垂指针 bug。
    if (!writes.empty())
    {
        vkUpdateDescriptorSets(
            m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] bind group created: '%s' (set %u, %zu binding(s))\n",
                 entry.name.c_str(),
                 desc.set,
                 desc.items.size());

    return m_bind_groups.Allocate(std::move(entry));
}

// ─────────────────────────────────────────────────────────────────────
// 查询与销毁
// ─────────────────────────────────────────────────────────────────────
const VulkanDevice::VulkanBindGroupEntry*
VulkanDevice::GetBindGroupEntry(BindGroupHandle handle) const
{
    return m_bind_groups.Get(handle);
}

void VulkanDevice::Destroy(BindGroupHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(BindGroupHandle)"))
    {
        return;
    }
    VulkanBindGroupEntry released;
    if (!m_bind_groups.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_bind_groups.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] Destroy(bind group): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    // 【vkFreeDescriptorSets 需要池开了 FREE_DESCRIPTOR_SET 标志】
    // 见 EnsureDescriptorPool —— 没开的话这个调用是非法的，
    // 而校验层会报错；不开标志的实现只能整池重置，那会连带
    // 作废其它还活着的 BindGroup。
    //
    // 【为什么不需要等 GPU】描述符集的内容在绑定时被命令缓冲引用，
    // 而严格说销毁一个"正在被执行的命令缓冲引用"的描述符集是
    // 未定义行为。这里保守地 WaitIdle —— 与 Destroy(pipeline)
    // 同一个判断（Vulkan 侧还没有退役队列）。
    if (released.set_handle != VK_NULL_HANDLE && m_descriptor_pool != VK_NULL_HANDLE)
    {
        WaitIdle();
        vkFreeDescriptorSets(m_device, m_descriptor_pool, 1, &released.set_handle);
    }
}

}  // namespace Daedalus::RHI
