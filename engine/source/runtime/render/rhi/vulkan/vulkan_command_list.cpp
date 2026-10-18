//
// Vulkan 后端：命令录制
//
// 【这个文件里"真的实现"与"报未实现"的分界线是按可验证性划的】
//
//   真的实现（交换链探针覆盖到，有回归保护）：
//     Begin / End / Transition / SetRenderTargets / EndRenderPass
//   报未实现（Vulkan 侧的缓冲、纹理、管线都还没落地）：
//     Draw / SetPipeline / SetBindGroup / Copy* / push constants
//
// 这条分界线的意义：**每一行被实现的代码都有一处断言在检验它**。
// 反过来（先把六种资源类型各做一半）会得到大量没有测试覆盖的代码，
// 而那种代码的 bug 要等到很久以后才以"画面不对"的形式出现。
//
#include "runtime/render/rhi/vulkan/vulkan_command_list.hpp"
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
#include "runtime/render/rhi/vulkan/vulkan_translate.hpp"
#include "runtime/core/thread/thread_affinity.hpp"

#include <cstdio>

namespace Daedalus::RHI
{

VulkanCommandList::VulkanCommandList(VulkanDevice* device, VkCommandBuffer buffer)
    : m_device(device),
      m_buffer(buffer)
{}

VulkanCommandList::~VulkanCommandList() = default;

void VulkanCommandList::NotImplemented(const char* what) const
{
    std::fprintf(stderr,
                 "[RHI][Vulkan] NOT IMPLEMENTED yet: CommandList::%s -- buffers, textures, "
                 "pipelines and bind groups are not available on this backend yet, so there is "
                 "nothing to draw with.\n",
                 what);
}

// ─────────────────────────────────────────────────────────────────────
// 录制状态守卫
// ─────────────────────────────────────────────────────────────────────
//
// 这一处以前是 14 份内联的 `if (!m_recording) { fprintf(...); return; }`。
// 收成一个函数之后，两个后端可以用同一条探针、同一条 grep 检查覆盖度 ——
// 详见头文件里的说明。
//
// 【为什么它是 const】它只读 m_recording，不改任何状态。
// 这一点有意义：守卫不该有副作用（本文件里"误用检测不做补救"那条纪律）。
bool VulkanCommandList::RequireRecording(const char* what) const
{
    // 线程归属（T1）：与 D3D12 侧收在**同一个**咽喉点。
    //
    // 【两个后端在这里必须逐字相同，否则抽象层就漏了】
    // 这段守卫本身存在的理由就是"同一段上层代码，两个后端给出不同的反应"。
    // 归属检查如果只加在一边，那就会重演同一个缺陷 —— 只不过换成了
    // "同一段上层代码，在 D3D12 上报错、在 Vulkan 上静默"。
    //
    // 【为什么排在录制状态之前】见 D3D12 侧同一处的说明：报更根本的那条。
    const ThreadId owner = (m_device != nullptr) ? m_device->GetRenderOwner() : kInvalidThreadId;
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, owner, what))
    {
        return false;
    }

    if (m_recording)
    {
        return true;
    }
    std::fprintf(stderr, "[RHI][Vulkan] %s outside Begin/End\n", what);
    return false;
}

// ─────────────────────────────────────────────────────────────────────
// 录制边界
//
// 【与 D3D12 的一处真实差异：Vulkan 必须显式 Begin/End 命令缓冲】
// D3D12 同样有 Begin/Close，但**分配器与列表的重置是分开的**
// （Reset(allocator) 之后列表就是"打开"状态）。
// Vulkan 的 vkBeginCommandBuffer 每次都要给一个
// VkCommandBufferBeginInfo，其中 flags 决定一次性/可复用等语义。
//
// 我们用 ONE_TIME_SUBMIT：每次录制只提交一次。
// 这与每帧重录的模型一致，也是驱动最容易优化的情形。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::Begin()
{
    if (m_buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CommandList::Begin: null command buffer\n");
        return;
    }

    VkCommandBufferBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    // ONE_TIME_SUBMIT：录制后只提交一次。允许驱动在录制期间做
    // 更激进的内存布局优化（它知道不会有第二次提交）。
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    // 【没有继承的 render pass】我们用 dynamic rendering ——
    // 那正是"抽象层不引入 framebuffer 对象"的落点。
    // 如果这里填了 inheritanceInfo，就说明我们在用传统 render pass，
    // 而那需要 VkFramebuffer 与 VkRenderPass 对象。
    info.pInheritanceInfo = nullptr;

    const VkResult r = vkBeginCommandBuffer(m_buffer, &info);
    if (r != VK_SUCCESS)
    {
        std::fprintf(
            stderr, "[RHI][Vulkan] vkBeginCommandBuffer failed (%d)\n", static_cast<int>(r));
        return;
    }
    m_recording = true;
}

void VulkanCommandList::End()
{
    if (!m_recording)
    {
        // 【只报错、不补救】与 D3D12 侧同一条纪律：误用检测不该有副作用。
        // "补救性地 End 一下"会让一个从未 Begin 过的缓冲被结束，
        // 而那种状态在 Vulkan 上同样是无效的。
        std::fprintf(stderr, "[RHI][Vulkan] CommandList::End called without Begin\n");
        return;
    }

    if (m_in_pass)
    {
        // 【与 D3D12 侧一样在这里收尾，而不是报错】
        // 忘记 EndRenderPass 只是风格问题，不是错误 —— 真正必须报错的是
        // "在 pass 内做 pass 外才允许的事"（拷贝、独立清屏），
        // 那些在各自的函数里报。
        vkCmdEndRendering(m_buffer);
        m_in_pass = false;
    }

    // 【忘记 EndEvent 的标记区也在这里收尾，理由与上面 m_in_pass 相同】
    //
    // 但这里**多报一声**，而不像 m_in_pass 那样静默收尾。
    // 因为一个没关的标记区不报错，只是让抓帧里它后面的所有绘制
    // 都被归到这个名字底下 —— 那是比报错更坏的结果：
    // 抓帧本身还是"能打开"的，只是整份解读全错，
    // 而看图的人不会怀疑分组本身有问题。
    if (m_debug_label_depth > 0)
    {
        // 【措辞与 D3D12 侧刻意保持一致】
        // 两个后端对同一次误用必须给出同一句话 —— 否则验收脚本要写
        // 两条 grep，而上层读日志的人要认两种格式。
        // 这条规则与 ReportMisuse 统一格式是同一个理由：
        // **同一种错误在全项目里应该只有一种说法。**
        std::fprintf(stderr,
                     "[RHI][Vulkan] %u debug label(s) still open when the command list ended -- "
                     "closing them. An unclosed label makes every later draw appear under its "
                     "name in a capture.\n",
                     m_debug_label_depth);
        while (m_debug_label_depth > 0)
        {
            m_device->EndDebugLabel(m_buffer);
            --m_debug_label_depth;
        }
    }

    const VkResult r = vkEndCommandBuffer(m_buffer);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkEndCommandBuffer failed (%d)\n", static_cast<int>(r));
    }
    m_recording = false;
}

// ─────────────────────────────────────────────────────────────────────
// 屏障
//
// 【Vulkan 的 image barrier 比 D3D12 的资源屏障信息量大得多】
//
// D3D12:  ResourceBarrier{ pResource, StateBefore, StateAfter }
// Vulkan: vkCmdPipelineBarrier{
//             srcStageMask, dstStageMask,        <- 在管线的哪一段同步
//             VkImageMemoryBarrier{
//                 oldLayout, newLayout,          <- 内存排布
//                 srcAccessMask, dstAccessMask,  <- 哪一类内存访问
//                 srcQueueFamilyIndex, dstQueueFamilyIndex,
//                 image, subresourceRange
//             }
//         }
//
// 也就是说"资源状态的转换"在 D3D12 上是一条命令、在 Vulkan 上是
// **一个五元组**。抽象层只提供 (before, after)，展开由 ToVkState 做。
//
// 【为什么 oldLayout 要用"实际记录的 layout"而不是调用者说的 before】
// 因为调用者的 before 是**声明**，而 Vulkan 的 oldLayout 必须是**事实** ——
// 规范说：oldLayout 与实际不符是未定义行为（驱动可能按错误布局解释内存）。
// 这也是抽象层把 current_state 暴露出来的意义：让这个不一致可以被发现。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::Transition(TextureHandle texture, ResourceState before, ResourceState after)
{
    if (!RequireRecording("Transition(texture)"))
    {
        return;
    }

    VulkanDevice::ResolvedImage resolved;
    if (!m_device->ResolveImage(texture, resolved))
    {
        std::fprintf(stderr, "[RHI][Vulkan] Transition on an invalid texture handle\n");
        return;
    }

    // 校验调用者的声明（与 D3D12 侧同样的纪律：不符就拒绝，不静默继续）
    //
    // 【这里从前是一个六分支的 lambda，现在调共享的 ToResourceState】
    // 那份 lambda 与 VulkanDevice::GetTextureInfo 里的分支是同一组映射的
    // 两份手写副本。两份副本的危险不在于"写错了"，而在于
    // **加入新状态时只会改一份** —— 那时 Transition 认为状态是 X、
    // GetTextureInfo 说是 Y，于是调用者按查询结果写的 before 被拒绝，
    // 而两个函数各自都"看起来对"。现在只有 vulkan_translate 里那一张表。
    const ResourceState tracked = ToResourceState(resolved.layout);

    // 【有一类"不一致"不是调用者的错，必须排除掉，否则警告会变成噪音】
    //
    // 后备缓冲被 vkAcquireNextImageKHR 拿回来时，layout 有可能是 UNDEFINED
    // —— 规范里"呈现引擎不改变 layout"，所以**第一次**用到这张图时它就是
    // UNDEFINED（之后由我们在 Present 前的那次转换把它留在 PRESENT_SRC_KHR）。
    //
    // 而抽象层的契约是"GetCurrentBackBuffer 返回的图像状态为 Present"，
    // 这个契约在 D3D12 上恰好成立（DXGI 的后备缓冲就是 D3D12_RESOURCE_STATE_PRESENT），
    // 在 Vulkan 上却根本无法由调用者满足 —— 调用者没有办法知道
    // "这张图是第一次被用"。
    //
    // 于是每一次运行、每一张后备缓冲、第一次使用，都会触发一次警告。
    // 一个必然触发的警告等于没有警告，而且会把真正的不一致淹掉。
    //
    // 【为什么这不算"放过一个错误"】因为这两个状态在**转出**这个方向上
    // 语义相同：UNDEFINED 表示内容不可读、可以转到任意 layout，
    // 而调用者用 Present 想表达的正是"我不打算读它的旧内容"。
    // 上面 barrier.oldLayout 用的仍然是真实 layout（UNDEFINED），
    // srcAccessMask 也仍然是 0，所以行为与"图真在 Present"完全一致。
    const bool first_use_of_acquired_image = resolved.is_back_buffer &&
                                             resolved.layout == VK_IMAGE_LAYOUT_UNDEFINED &&
                                             before == ResourceState::Present;

    // 【统计必须在"分支之前"记，否则计数会跟着控制流走】
    // 尤其 total：它要能与 mismatched + first_use 对得上，
    // 所以既不能放在 early return 之后，也不能放进 if 里面。
    ++m_device->m_transition_stats.total;
    if (tracked != before)
    {
        if (first_use_of_acquired_image)
        {
            ++m_device->m_transition_stats.first_use_after_acquire;
        }
        else
        {
            ++m_device->m_transition_stats.mismatched_before;
        }
    }

    if (tracked != before && !first_use_of_acquired_image)
    {
        // 【这里不拒绝，只报出来 —— 与 D3D12 侧不同，理由如下】
        // D3D12 那边我们拒绝（不发屏障），因为调用者给的 StateBefore
        // 会被直接写进屏障结构体，错了就是未定义行为。
        //
        // Vulkan 这边**我们不用调用者的值** —— oldLayout 用的是
        // 后端自己记录的 resolved.layout。所以调用者错了不会造成
        // 未定义行为，只会造成"屏障没有按他以为的方式发生"。
        // 这种情况下"照常执行 + 明确报告"比"拒绝"更有用：
        // 拒绝会让画面停在上一帧，而报告能让人看到真实状态。
        std::fprintf(stderr,
                     "[RHI][Vulkan] Transition: caller says before=%s but the image is actually "
                     "in %s. The barrier uses the REAL layout; fix the call site.\n",
                     ToString(before),
                     ToString(tracked));
    }

    if (before == after)
    {
        return;
    }

    const StateMapping src = ToVkState(before);
    const StateMapping dst = ToVkState(after);

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // 用**实际 layout**，不用调用者的声明 —— 见上面那段说明
    barrier.oldLayout = resolved.layout;
    barrier.newLayout = dst.layout;
    // 【queue family 的 -1 表示"不转移所有权"】
    // 填具体值会触发一次所有权转移，而那需要两端都同步。
    // 单队列阶段统一用 IGNORED。
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = resolved.image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;

    // 【access mask 的一个陷阱：oldLayout 是 UNDEFINED 时 srcAccess 必须为 0】
    // 规范明确要求：UNDEFINED 表示"内容未定义"，所以"之前的访问"
    // 在逻辑上不存在。填非零值会被校验层报错，而且是那种
    // "看起来合理但违反规范"的报错。
    if (resolved.layout == VK_IMAGE_LAYOUT_UNDEFINED)
    {
        barrier.srcAccessMask = 0;
    }
    else
    {
        barrier.srcAccessMask = src.src_access;
    }
    barrier.dstAccessMask = dst.dst_access;

    vkCmdPipelineBarrier(m_buffer,
                         src.src_stage,
                         dst.dst_stage,
                         0,  // dependencyFlags
                         0,
                         nullptr,  // memory barriers
                         0,
                         nullptr,  // buffer barriers
                         1,
                         &barrier);

    // 把新的 layout 回报给设备 —— 下一帧的 Transition 会读它
    m_device->CommitImageLayout(texture, dst.layout);
}

// 【访问器放在这个文件里，因为它读的数由上面那个函数写】
// 分成两个文件会让人以为计数与查询是一对独立的约定，
// 而实际上它们必须一起改（新增一个计数分支就要改这里）。
TransitionStats VulkanDevice::GetTransitionStats() const
{
    return m_transition_stats;
}

// ─────────────────────────────────────────────────────────────────────
// 缓冲的屏障
//
// 【这是整个 Vulkan 后端里"抽象层与 API 形状差异"最干净的一个例子】
//
//   抽象层：Transition(handle, before, after) —— 一个方法，两个 handle 类型
//   D3D12 ：缓冲与图像用**同一个** D3D12_RESOURCE_BARRIER，
//          都有 StateBefore / StateAfter，只有 pResource 不同。
//   Vulkan：两者是**两个不同的结构体**，而且差别不只是字段名：
//
//     VkImageMemoryBarrier   { oldLayout, newLayout, srcAccess, dstAccess, ... }
//     VkBufferMemoryBarrier  {                 srcAccess, dstAccess, offset, size, ... }
//
//   **缓冲区根本没有 layout 这个概念。**
//
// 所以 ToVkState(state).layout 在这里是**无意义的** ——
// 我们只取它的 src/dst stage 与 access 三段。这不是"少写了一个字段"，
// 而是"那个字段在缓冲上不存在"。把它硬塞进 VkBufferMemoryBarrier
// 是编译不过的，而那个编译错误恰好说明了这件事。
//
// 【为什么必须实现它，而不是继续报 NotImplemented】
// 在此之前它是空实现，也就是说**缓冲的同步在 Vulkan 上完全没做**。
// 现在没有暴露问题，只是因为当前的用法（CPU 写完 → 提交 → GPU 读）
// 靠队列提交顺序碰巧成立。一旦出现"GPU 写、GPU 读"
// （compute 写顶点缓冲、多 pass 之间传递中间结果 —— 都是 M6/M7 的事），
// 缺屏障就是**静默的数据竞争**：多数帧正确，压力大时花屏。
// 那种故障的排查成本远高于现在补上它。
//
// 【与 D3D12 侧的对称性】那边会校验 before，这里也必须校验 ——
// "一个后端校验、另一个不校验"本身就是缺陷（见审计文档缺陷 7）。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::Transition(BufferHandle buffer, ResourceState before, ResourceState after)
{
    if (!RequireRecording("Transition(buffer)"))
    {
        return;
    }

    VulkanDevice::VulkanBufferEntry* entry = m_device->GetBufferEntryMutable(buffer);
    if (entry == nullptr || entry->buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] Transition(buffer) on an invalid handle\n");
        return;
    }

    // 【缓冲不接受"图像专有"的状态】
    //
    // RenderTarget / DepthWrite / DepthRead / Present 描述的是图像作为
    // 附着点或呈现目标的角色。一个缓冲说自己"是渲染目标"是调用方的
    // 概念错误，而不是一个可以被翻译成屏障的请求。
    //
    // 从前这个错误无从表达（函数是空实现），现在有了实现就必须拦 ——
    // 否则 ToVkState 会把 RenderTarget 翻成 COLOR_ATTACHMENT_OPTIMAL
    // 那一组 stage/access，发出一条**看起来合理但毫无意义**的屏障，
    // 而真正的用途（比如它其实是个顶点缓冲）反而没有被同步。
    const bool image_only_state =
        (before == ResourceState::RenderTarget || after == ResourceState::RenderTarget ||
         before == ResourceState::DepthWrite || after == ResourceState::DepthWrite ||
         before == ResourceState::DepthRead || after == ResourceState::DepthRead ||
         before == ResourceState::Present || after == ResourceState::Present);
    if (image_only_state)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] Transition(buffer '%s', %s -> %s): RenderTarget / Depth* / "
                     "Present are image-only states; a buffer cannot be in them.\n",
                     entry->name.c_str(),
                     ToString(before),
                     ToString(after));
        return;
    }

    // 校验调用者的声明 —— 与 D3D12 侧同样的纪律：不符就拒绝，不静默继续。
    // 拒绝而不是"用真实值继续"，理由与图像侧相同：让错误立刻不可忽略。
    ++m_device->m_transition_stats.total;
    if (entry->state != before)
    {
        ++m_device->m_transition_stats.mismatched_before;
        std::fprintf(stderr,
                     "[RHI][Vulkan] buffer transition REJECTED -- caller says before=%s, but "
                     "buffer '%s' is actually in %s. No barrier was emitted. Query "
                     "Device::GetBufferInfo(current_state) to check.\n",
                     ToString(before),
                     entry->name.c_str(),
                     ToString(entry->state));
        return;
    }

    if (before == after)
    {
        return;
    }

    // 【src/dst 的 stage 与 access 来自 ToVkState，layout 被丢掉】
    // 见上面的说明：缓冲区没有 layout。这一行是整段注释的落点。
    const StateMapping src = ToVkState(before);
    const StateMapping dst = ToVkState(after);

    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = src.src_access;
    barrier.dstAccessMask = dst.dst_access;
    // 【queue family 的 -1 表示"不转移所有权"】与图像侧同一个决定，
    // 单队列阶段统一用 IGNORED（具体值会触发一次需要两端同步的转移）。
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = entry->buffer;
    // 整块缓冲。Vulkan 允许按 [offset, offset+size) 精确同步，
    // 但抽象层的 Transition 是**整资源**语义（与 D3D12 的
    // D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES 一致），
    // 现在做子区间同步只会让两边的语义出现差异。
    // 等 M7 需要细粒度同步时再引入——那时接口要改，而不是只改这里。
    barrier.offset = 0;
    barrier.size = VK_WHOLE_SIZE;

    // 【stage 掩码在 vkCmdPipelineBarrier 的参数里，不在结构体里】
    // 这是 Vulkan 屏障的一个容易记错的地方：access 在结构体里，
    // stage 在调用参数里，而它们是配套的 —— 只对了一半的屏障
    // 会"看起来加了同步"但实际没有。
    vkCmdPipelineBarrier(m_buffer,
                         src.src_stage,
                         dst.dst_stage,
                         0,  // dependencyFlags
                         0,
                         nullptr,  // memory barriers
                         1,
                         &barrier,  // buffer barriers
                         0,
                         nullptr);  // image barriers

    entry->state = after;
}

// ─────────────────────────────────────────────────────────────────────
// 渲染目标：vkCmdBeginRendering
//
// 【这就是"抽象层不引入 framebuffer 对象"的落点】
//
// 传统 Vulkan 需要：VkRenderPass（描述附着点的格式与 load/store）
//                 + VkFramebuffer（绑定具体的图像视图）
//                 + vkCmdBeginRenderPass
// 三个对象，而且 VkRenderPass 必须在**创建时**就知道格式与 load/store
// 语义 —— 那意味着每换一种附着点组合就要建一个新 render pass。
//
// VK_KHR_dynamic_rendering（1.3 起进核心）把这三步合成一次调用，
// 于是 Vulkan 这边的形状与 D3D12 的 OMSetRenderTargets 几乎一样了。
// 这正是当初敢说"让抽象层站在 D3D12 一侧"的原因 ——
// 那个取舍当时是对未来的一个赌注，现在兑现了。
//
// 【load/store 语义在这里才真正被用到】
// D3D12 后端里 StoreOp 是"只记录不使用"的（D3D12 没有对应概念）。
// 这里 loadOp/storeOp 是 VkRenderingAttachmentInfo 的**必需字段** ——
// 也就是说 RenderTargets 上那两个字段的价值在第二个后端上才体现出来。
// 如果当初没加它们，这个函数就写不出来。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetRenderTargets(const RenderTargets& targets)
{
    if (!RequireRecording("SetRenderTargets"))
    {
        return;
    }
    if (targets.color_count == 0 && !targets.has_depth)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetRenderTargets: no color targets and no depth attachment\n");
        return;
    }

    // 隐式结束上一个 pass —— 与 D3D12 侧同一个决定（显式要求成对调用
    // 太容易漏，而漏掉的表现是 store 语义不生效 / pass 嵌套报错）。
    if (m_in_pass)
    {
        vkCmdEndRendering(m_buffer);
        m_in_pass = false;
    }

    m_color_attachments.clear();
    m_has_depth = false;

    VkExtent2D extent{0, 0};

    // ── 【P2 / M6a-b：深度附着的解析提前到 color 循环之前】──────────
    //
    // 两个理由：
    //   1. depth-only pass（color_count == 0）没有 color 来提供 extent，
    //      而 viewport/scissor 与 VkRenderingInfo 都需要它；
    //   2. 深度附着的 **imageLayout 必须来自实际追踪状态** ——
    //      prepass 写深度时是 DEPTH_ATTACHMENT_OPTIMAL，主通道只读深度时
    //      是 DEPTH_STENCIL_READ_ONLY_OPTIMAL。以前这里写死前者，于是
    //      "深度只读"的主通道在 Vulkan 上会把深度当作可写附件使用 ——
    //      实测画面只剩下清屏色（geometry=0），而 D3D12 看不出来。
    VulkanDevice::ResolvedImage resolved_depth{};
    bool has_resolved_depth = false;
    if (targets.has_depth)
    {
        if (m_device->ResolveImage(targets.depth, resolved_depth))
        {
            const bool layout_ok =
                resolved_depth.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                resolved_depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                resolved_depth.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
                resolved_depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
            if (!layout_ok)
            {
                std::fprintf(stderr,
                             "[RHI][Vulkan] depth target is in layout %d, not a depth attachment "
                             "layout. Did you forget Transition(..., DepthWrite/DepthRead) before "
                             "SetRenderTargets?\n",
                             static_cast<int>(resolved_depth.layout));
                return;
            }
            has_resolved_depth = true;
            extent = {resolved_depth.width, resolved_depth.height};
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] SetRenderTargets: has_depth is set but the depth handle "
                         "does not resolve to an image; the pass will run WITHOUT depth testing.\n");
        }
    }

    for (uint32_t i = 0; i < targets.color_count && i < 8; ++i)
    {
        VulkanDevice::ResolvedImage resolved;
        if (!m_device->ResolveImage(targets.color[i], resolved))
        {
            std::fprintf(
                stderr, "[RHI][Vulkan] SetRenderTargets: target %u is not resolvable\n", i);
            return;
        }

        // 【状态校验】附件必须已经在 COLOR_ATTACHMENT_OPTIMAL。
        // 没转换就用会得到校验层报错 + 驱动按错误布局解释内存。
        // 这与 D3D12 侧的 ValidateAttachmentStates 是同一件事，
        // 而两个后端都需要它 —— 说明它是抽象层的**真实需求**，
        // 不是某个后端的怪癖。
        if (resolved.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] color target %u is in layout %d, not "
                         "COLOR_ATTACHMENT_OPTIMAL. Did you forget "
                         "Transition(..., RenderTarget) before SetRenderTargets?\n",
                         i,
                         static_cast<int>(resolved.layout));
            return;
        }

        VkRenderingAttachmentInfo attach{};
        attach.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attach.imageView = resolved.view;
        attach.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        switch (targets.color_load[i])
        {
            case LoadOp::Load: attach.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; break;
            case LoadOp::Clear:
                attach.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                // 【两层 union，很容易写错】
                //   VkClearValue      是 union { VkClearColorValue color;
                //                               VkClearDepthStencilValue depthStencil; }
                //   VkClearColorValue 是 union { float float32[4]; int32_t int32[4];
                //                                uint32_t uint32[4]; }
                //
                // 所以成员名是 `color.float32[0]`，不是 `color[0]`
                // 也不是 `float32[0]` —— 而**选错成员不会报错**，
                // 只会让驱动按错误的类型解释那 16 个字节。
                // 对 0.0/1.0 这类值恰好等价，所以这种错误能躲过简单用例。
                attach.clearValue.color.float32[0] = targets.color_clear[i][0];
                attach.clearValue.color.float32[1] = targets.color_clear[i][1];
                attach.clearValue.color.float32[2] = targets.color_clear[i][2];
                attach.clearValue.color.float32[3] = targets.color_clear[i][3];
                break;
            case LoadOp::DontCare: attach.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; break;
        }

        // 【StoreOp 在这里是真的有区别的】
        // D3D12 后端里它被记录但不使用（D3D12 没有对应概念）。
        // Vulkan 的 DONT_CARE 允许驱动跳过把 tile 内容写回内存 ——
        // 在移动端 TBDR 架构上是实打实的带宽节省。
        // 这就是当初"字段必须留，D3D12 忽略它是正确翻译"那条判断的兑现。
        attach.storeOp = (targets.color_store[i] == StoreOp::DontCare)
                           ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                           : VK_ATTACHMENT_STORE_OP_STORE;

        m_color_attachments.push_back(attach);
        extent = {resolved.width, resolved.height};
    }

    m_pass_width = extent.width;
    m_pass_height = extent.height;

    // 【viewport 与 scissor 在 pass 之前设】
    // 它们属于命令列表状态（与 D3D12 侧同一个模型），
    // 而且 vkCmdSetViewport 在渲染 pass 内外都可以调用 ——
    // 放在 BeginRendering 之前更清楚：它描述的是"往哪个区域画"，
    // 而那在 pass 开始时就已经确定。
    SetViewportAndScissor(m_pass_width, m_pass_height);

    VkRenderingInfo render_info{};
    render_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render_info.renderArea.offset = {0, 0};
    render_info.renderArea.extent = extent;
    render_info.layerCount = 1;
    render_info.colorAttachmentCount = static_cast<uint32_t>(m_color_attachments.size());
    render_info.pColorAttachments = m_color_attachments.data();
    render_info.pDepthAttachment = nullptr;
    render_info.pStencilAttachment = nullptr;

    // ── 深度附着点 ───────────────────────────────────────────────
    //
    // 【这里曾经写死 nullptr，注释是"等 CreateTexture 落地"】
    // 那是一个诚实的占位，但它的后果值得记：**深度测试完全不生效，
    // 而且不报任何错**。立方体照样画出来（因为探针按面的顺序绘制
    // 且关了剔除），只是遮挡由绘制顺序而不是几何决定 ——
    // 唯一能发现它的是探针里那条"交换绘制顺序，图像必须不变"的断言。
    //
    // 也就是说：一个"等某功能落地"的占位，如果它的失败模式是
    // **静默地少做一件事**，那它就必须配一条能失败的断言，
    // 否则它会一直躺着，直到有人恰好去查那条路径。
    //
    // 【VkRenderingInfo 的深度附着点与颜色附着点形状不同】
    // 颜色的是数组（支持多目标），深度的是单个指针 —— 这与
    // D3D12 的 OMSetRenderTargets 一致（RTV 数组 + 单个 DSV）。
    if (has_resolved_depth)
    {
        m_depth_attachment = VkRenderingAttachmentInfo{};
        m_depth_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        m_depth_attachment.imageView = resolved_depth.view;
        // 【布局来自实际状态，不是写死的】见上面提前解析处的说明。
        m_depth_attachment.imageLayout = resolved_depth.layout;
        m_depth_attachment.loadOp = (targets.depth_load == LoadOp::Clear)
                                        ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                        : VK_ATTACHMENT_LOAD_OP_LOAD;
        m_depth_attachment.storeOp = (targets.depth_store == StoreOp::DontCare)
                                         ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                         : VK_ATTACHMENT_STORE_OP_STORE;
        m_depth_attachment.clearValue.depthStencil.depth = targets.depth_clear_value;
        m_depth_attachment.clearValue.depthStencil.stencil = targets.stencil_clear_value;

        render_info.pDepthAttachment = &m_depth_attachment;
    }

    vkCmdBeginRendering(m_buffer, &render_info);
    m_in_pass = true;
}

void VulkanCommandList::EndRenderPass()
{
    if (!m_in_pass)
    {
        // 幂等：没在 pass 里就什么都不做，不报错
        return;
    }
    vkCmdEndRendering(m_buffer);
    m_in_pass = false;
}

// ─────────────────────────────────────────────────────────────────────
// pass 外的独立清屏
//
// 【这一处曾经被记成"抽象层尚未解决的裂缝"，而它其实不是裂缝】
//
// 原来的说明是这样写的：
//
//     它需要把图像转到 TRANSFER_DST、调用 vkCmdClearColorImage、
//     再转回调用者想要的状态 —— 而"调用者想要的状态"它不知道。
//     D3D12 那边没有这个问题（清屏不改变状态）。
//
// 前半句是对的，**但它选错了 Vulkan 的手段**。
//
// `vkCmdClearColorImage` 确实要求 GENERAL / TRANSFER_DST，而且执行完
// 布局就**留在 TRANSFER_DST** —— 所以它天生会改变状态，与 D3D12 的
// "清屏不改变状态"对不上。
//
// 但 Vulkan 还有另一条路：**一个 loadOp = CLEAR、没有任何绘制的
// render pass**。附着点在 pass 开始时被清除，然后 pass 立刻结束 ——
// 图像留在**附着点布局**，也就是它进来时的布局。
//
//   vkCmdClearColorImage ：要求 TRANSFER_DST，出去还是 TRANSFER_DST
//   loadOp = CLEAR 的空 pass：要求 COLOR_ATTACHMENT_OPTIMAL，
//                              出去还是 COLOR_ATTACHMENT_OPTIMAL
//
// 后者与 D3D12 的语义**逐字对应**（D3D12 侧的前置条件正是
// "必须是 RenderTarget 状态，之后也还是"）。
//
// 【教训】"两个 API 语义不等价"这个结论，有时候不是语义不等价，
// 而是**挑了一个不等价的手段**。在下结论说某件事表达不了之前，
// 先把那个 API 里所有能达成同一效果的路径列一遍。
// 空 pass 这条路一直在那儿，只是第一版没想到。
//
// 【它在 pass 内仍然不能调用】这一点没变：嵌套 pass 不合法，
// 而且 pass 内的附着点布局由外层 pass 决定。想清附着点用
// `RenderTargets::SetColorClear()` —— 那才是两个后端都支持的形状，
// 也是更快的那条路径（驱动有专门的快速清除）。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::ClearRenderTarget(TextureHandle color, const float rgba[4])
{
    // 【这一条守卫是**新加的**，它修的是一个真实可达的 bug】
    //
    // 在此之前这个函数只检查 m_in_pass、句柄、以及画面布局，
    // **没有检查是否在录制中**。而它下面会发出 vkCmdBeginRendering /
    // vkCmdEndRendering —— 在没开始录制的命令缓冲上发这两条命令
    // 本身就是校验错误。
    //
    // 为什么以前没暴露：render_pass_probe 里所有独立清屏都发生在
    // Begin() 之后。也就是说这个洞只有在"忘了 Begin 就清屏"时才走到，
    // 而那时校验层会报一句跟调用点对不上的错。
    //
    // 它与上面 13 处收拢到同一个函数，正是为了让"覆盖度"可数：
    // 漏掉任何一个，探针数出来的条数就对不上。
    if (!RequireRecording("ClearRenderTarget"))
    {
        return;
    }

    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearRenderTarget is not allowed inside a render pass "
                     "(same constraint as D3D12, and here it is a hard Vulkan limitation). "
                     "Use RenderTargets::SetColorClear().\n");
        return;
    }

    VulkanDevice::ResolvedImage resolved{};
    if (!m_device->ResolveImage(color, resolved))
    {
        std::fprintf(stderr, "[RHI][Vulkan] ClearRenderTarget on an invalid target handle\n");
        return;
    }

    // 【前置条件与 D3D12 侧逐字一致】必须是 RenderTarget 状态，
    // 而且清完之后它还是 RenderTarget —— 这正是上面两条路径的差别所在。
    if (resolved.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearRenderTarget -- target is in layout %d, not "
                     "COLOR_ATTACHMENT_OPTIMAL (%d). A standalone clear needs the texture in "
                     "RenderTarget state; afterwards it is still a render target.\n",
                     static_cast<int>(resolved.layout),
                     static_cast<int>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
        return;
    }

    // 【空 pass：只有 loadOp，没有绘制】
    // storeOp 必须是 STORE —— DONT_CARE 会让"清除"这个动作本身失去意义
    // （内容是未定义的，而调用方刚要求把它清成某个值）。
    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = resolved.view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color.float32[0] = rgba[0];
    attachment.clearValue.color.float32[1] = rgba[1];
    attachment.clearValue.color.float32[2] = rgba[2];
    attachment.clearValue.color.float32[3] = rgba[3];

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = {0, 0};
    // 整张纹理。与 D3D12 的 `ClearRenderTargetView(rtv, rgba, 0, nullptr)`
    // 同义 —— 那里传 0 个矩形表示"整个视图"。
    info.renderArea.extent = {resolved.width, resolved.height};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &attachment;

    vkCmdBeginRendering(m_buffer, &info);
    // 【不发任何绘制命令】附着点的 loadOp 在 pass 开始时就执行了，
    // 与有没有绘制无关。这两行之间是空的，而那是**正确**的。
    vkCmdEndRendering(m_buffer);

    // 【状态在进出之间不变】所以**不调用 CommitImageLayout** ——
    // 记一次"状态变了"会让下一次 Transition 的 before 校验拒绝合法调用。
    // D3D12 那边同样不改记账（ClearRenderTargetView 不是状态转换）。
}

void VulkanCommandList::ClearDepth(TextureHandle depth, float value, uint8_t stencil)
{
    // 与 ClearRenderTarget 同一处补上的守卫、同一个理由：
    // 下面同样会发 vkCmdBeginRendering / vkCmdEndRendering。
    if (!RequireRecording("ClearDepth"))
    {
        return;
    }

    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearDepth is not allowed inside a render pass. "
                     "Use RenderTargets::SetDepthClear().\n");
        return;
    }

    VulkanDevice::ResolvedImage resolved{};
    if (!m_device->ResolveImage(depth, resolved))
    {
        std::fprintf(stderr, "[RHI][Vulkan] ClearDepth on an invalid target handle\n");
        return;
    }

    // 与 D3D12 侧同一条件：DepthWrite 或 DepthRead 都可以。
    // 两者的区别是"深度测试要不要写"，而清除本身在两者上都合法。
    if (resolved.layout != VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL &&
        resolved.layout != VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearDepth -- target is in layout %d, not "
                     "DEPTH_ATTACHMENT_OPTIMAL (%d) / DEPTH_READ_ONLY_OPTIMAL (%d).\n",
                     static_cast<int>(resolved.layout),
                     static_cast<int>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL),
                     static_cast<int>(VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL));
        return;
    }

    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = resolved.view;
    // 【布局用进来时那个】DepthRead 进来的就按只读附着点清 ——
    // 声明成 DEPTH_ATTACHMENT_OPTIMAL 会与图像的实际布局不符，
    // 而那条校验层错误读起来像是"你写错了布局"，不是"状态不对"。
    attachment.imageLayout = resolved.layout;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.depthStencil.depth = value;
    attachment.clearValue.depthStencil.stencil = stencil;

    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea.offset = {0, 0};
    info.renderArea.extent = {resolved.width, resolved.height};
    info.layerCount = 1;
    info.colorAttachmentCount = 0;
    info.pColorAttachments = nullptr;
    info.pDepthAttachment = &attachment;

    vkCmdBeginRendering(m_buffer, &info);
    vkCmdEndRendering(m_buffer);
}

// ─────────────────────────────────────────────────────────────────────
// viewport / scissor —— 【NDC 的 y 轴约定差异在这里处理】
//
// 【这是一个真实的、必须显式处理的差异，也是移植时最容易漏的一处】
//
//   D3D：   NDC 的 y 轴**向上**，viewport 变换把 y=+1 映到窗口顶部
//   Vulkan：NDC 的 y 轴**向下**，viewport 变换把 y=+1 映到窗口底部
//
// 同一个顶点着色器（输出 y=+0.7 期望出现在屏幕上方）在两个 API 上
// 会得到**上下颠倒**的结果。而它不会报任何错 —— 只是画面反了。
//
// 【两种修法，我们选后者】
//   a) 让上层为 Vulkan 改着色器/矩阵 —— 那就违背了"上层代码不改一行"，
//      而且会把后端差异泄漏到抽象层。
//   b) **在 viewport 里翻转 y**：把 viewport 的 y 起点设为 height，
//      高度设为 -height。这是负高度 viewport，等价于把 NDC 的 y 轴
//      翻过来，于是 Vulkan 的映射结果与 D3D 一致。
//
// 【负高度 viewport 的合法性】我第一版担心它需要 VK_KHR_maintenance1。
// 实测在本机（Vulkan 1.3 + 校验层）**没有任何校验错误** ——
// 说明该能力在 1.3 上已经是核心行为。如果哪天在别的设备上
// 校验层报错，改法是给 DeviceCaps 加一个能力位，而不是无条件翻转。
//
// 【为什么 viewport.MinDepth/MaxDepth 也要注意】
// D3D 的深度范围是 [0, 1]，Vulkan 也是 [0, 1] —— 这里**没有**差异
// （GL 才是 [-1, 1]）。但把它显式写出来，免得以后有人以为有差异。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetViewportAndScissor(uint32_t width, uint32_t height)
{
    VkViewport viewport{};
    viewport.x = 0.0f;
    // y 从 height 开始、高度为负 —— 见上面那段说明
    viewport.y = static_cast<float>(height);
    viewport.width = static_cast<float>(width);
    viewport.height = -static_cast<float>(height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    vkCmdSetViewport(m_buffer, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = {width, height};
    vkCmdSetScissor(m_buffer, 0, 1, &scissor);
}

// ─────────────────────────────────────────────────────────────────────
// 管线绑定
//
// 【SetPipelineLayout 在 Vulkan 上几乎什么都不做，而这值得说清】
//
// D3D12 需要 SetGraphicsRootSignature —— 它是**必需的一步**，
// 因为 root signature 独立于 PSO 存在，而描述符表的绑定要通过它生效。
//
// Vulkan 的 vkCmdBindPipeline 已经把 pipeline layout 包含在 PSO 里了，
// 所以这里**没有对应的 Vulkan 命令**。我们只记下句柄 ——
// 因为 SetBindGroup 需要它来调 vkCmdBindDescriptorSets
// （那个函数要显式的 layout 参数）。
//
// 【这是抽象层取"并集"的一处：多出来的那一步在一个后端上是空操作】
// 它不违反中立性（中性 = 两个后端都能表达），但它解释了
// 为什么 Vulkan 后端的某些函数"看起来什么都没做"。
//
// 【为什么仍然要校验】如果调用方设了一个无效 layout，
// 之后的 SetBindGroup 会用一个空 layout 去绑描述符集 ——
// 那在 Vulkan 上是校验层错误，而不是静默失败。
// 在这里拦下来，报错能直接指向设 layout 的那一行。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetPipelineLayout(PipelineLayoutHandle layout)
{
    if (!RequireRecording("SetPipelineLayout"))
    {
        return;
    }

    const VulkanDevice::VulkanPipelineLayoutEntry* entry = m_device->GetPipelineLayoutEntry(layout);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetPipelineLayout: invalid handle\n");
        return;
    }
    m_current_layout = layout;
}

void VulkanCommandList::SetPipeline(PipelineHandle pipeline)
{
    if (!RequireRecording("SetPipeline"))
    {
        return;
    }

    const VulkanDevice::VulkanPipelineEntry* entry = m_device->GetPipelineEntry(pipeline);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetPipeline: invalid handle\n");
        return;
    }

    // 【检测"换了 PSO 但 layout 不同"这种情况】
    // 抽象层的承诺是"layout 与 pipeline 独立，换 PSO 不作废已绑定的 set"。
    // 而在 Vulkan 上 layout 烘在 PSO 里 —— 如果新 PSO 用的 layout
    // 与之前绑的不是同一个，那么之前绑定的描述符集**语义上已经变了**
    // （虽然 Vulkan 不会报错，因为描述符集的绑定是按 layout 兼容性判断的）。
    //
    // 这里报出来而不是拒绝：多数情况下调用方是成对设的，
    // 而报错能让人发现"我换了 PSO 却忘了重设 layout"。
    if (m_current_layout.IsValid() && entry->layout_handle != m_current_layout)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetPipeline: this PSO uses a different pipeline layout than "
                     "the one currently bound. The abstraction promises that layout and pipeline "
                     "are independent, but Vulkan embeds the layout in the PSO -- rebind "
                     "descriptor sets after this call.\n");
    }

    vkCmdBindPipeline(m_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, entry->pipeline);
}

void VulkanCommandList::Draw(uint32_t vertex_count, uint32_t first_vertex)
{
    if (!RequireRecording("Draw"))
    {
        return;
    }
    if (vertex_count == 0)
    {
        return;
    }

    // 【与 D3D12 侧的一个不对称，值得注意】
    // D3D12 的 Draw 之前必须调 IASetPrimitiveTopology —— 拓扑是
    // **命令列表状态**。而 Vulkan 的拓扑是 **PSO 的一部分**
    // （VkPipelineInputAssemblyStateCreateInfo::topology）。
    //
    // 所以这里什么都不用做。抽象层没有表达拓扑，两个后端都写死
    // TRIANGLELIST —— 一致的缺失好过各自补一半。
    vkCmdDraw(m_buffer, vertex_count, 1, first_vertex, 0);
}

void VulkanCommandList::DrawIndexed(uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    if (!RequireRecording("DrawIndexed"))
    {
        return;
    }
    if (index_count == 0)
    {
        return;
    }
    vkCmdDrawIndexed(m_buffer, index_count, 1, first_index, base_vertex, 0);
}

// ─────────────────────────────────────────────────────────────────────
// 纹理 -> 缓冲（像素回读）
//
// 【这一条在两个后端上都存在，而且都是把"画出来了没有"从假设变成事实的
//   唯一手段 —— 见 d3d12_command_list.cpp 里同样的一段说明】
//
// 【Vulkan 与 D3D12 在这一步上的三处真实差异】
//
// 1) **行距的单位不同，这是最容易写错的一处**
//      D3D12：D3D12_PLACED_SUBRESOURCE_FOOTPRINT::RowPitch 是**字节**
//      Vulkan：VkBufferImageCopy::bufferRowLength 是**纹素**，
//              而且 0 表示"紧凑排布"
//    把字节数填进 bufferRowLength 会让驱动按"每行 N 个纹素"去读 ——
//    对 4 字节格式就是 4 倍行距，读出来的图会严重错位且不报错。
//    我们统一按纹素填，让语义与 D3D12 的"紧凑布局"对齐。
//
// 2) **源图像必须处于 TRANSFER_SRC_OPTIMAL**
//      D3D12：必须处于 COPY_SOURCE（同样的要求，但它是资源状态）
//      Vulkan：是**布局**，而布局转换必须显式发出
//    所以这里要插一次 image barrier，转完再转回来。
//
// 3) **目标缓冲必须 HOST_VISIBLE**
//      D3D12：必须落在 READBACK 堆上（那里也校验）
//      Vulkan：必须是 host-visible 且最好 coherent
//    两者都需要校验，否则症状都是"拷贝执行了、Map 也成功了、
//    但读出来全是 0"—— 与"拷贝没执行"完全无法区分。
//
// 【为什么这个函数是"状态保持"的，以及为什么那不需要改接口】
//
// 我一开始认为这里有一处接口裂缝：TextureCopy 里没有"拷完之后要什么状态"，
// 而 Vulkan 必须显式转回某个布局。
//
// 但再想一层就清楚了：**两个后端上的 CopyTextureToBuffer 都是状态保持的。**
//   D3D12：CopyTextureRegion 不改变资源状态（规范如此）
//   Vulkan：我们把布局保存下来、拷完转回去
// 于是"拷完的状态 = 拷前的状态"是一条**两个后端都成立**的语义，
// 不需要在 TextureCopy 里加字段。
//
// 而"拷前是什么状态"由后端的 current_state 记账回答 ——
// 那正是缺陷 6 补上的那个查询字段的用途。**不需要新字段，
// 需要的是让后端有权威的状态来源。**
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::CopyTextureToBuffer(const TextureCopy& region)
{
    if (!RequireRecording("CopyTextureToBuffer"))
    {
        return;
    }

    // 【这个守卫此前缺失，而它是被"同一段上层代码跑第二个后端"抓出来的】
    //
    // D3D12 侧的 CopyTextureToBuffer **一直有这个守卫**，Vulkan 侧没有。
    // 于是同一段代码在 D3D12 上被正确拒绝、在 Vulkan 上照发命令 ——
    // 而这个函数内部会发**两条屏障 + 一条拷贝**，三条都不允许出现在
    // render pass 内。所以一次误用会产出 6 条校验层错误：
    //
    //   VUID-vkCmdPipelineBarrier-None-09553     can not be called inside
    //                                            a dynamic rendering instance
    //   VUID-vkCmdPipelineBarrier-None-09554     只能含 memory barrier
    //   VUID-vkCmdPipelineBarrier-srcStageMask-09556
    //   VUID-vkCmdCopyImageToBuffer-renderpass   must only be called outside
    //   （两条屏障各三条，加上拷贝一条）
    //
    // 【它为什么一直没被发现】
    // 因为在此之前 `--render-pass-probe` 是 **D3D12 专属**的。
    // 它里面有一节专门在 pass 内调这三个命令，验证它们被拒绝 ——
    // 而那一节在 Vulkan 上从来没跑过。
    //
    // > 把同一段上层代码跑在第二个后端上，是发现"两个后端约束不一致"
    // > 唯一可靠的手段。这不是理论 —— 这一条就是这么被抓到的。
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyTextureToBuffer is not allowed inside a render pass "
                     "(the internal barriers and the copy all require being outside one). "
                     "Call EndRenderPass() first.\n");
        return;
    }

    VulkanDevice::ResolvedImage resolved;
    if (!m_device->ResolveImage(region.texture, resolved))
    {
        std::fprintf(stderr, "[RHI][Vulkan] CopyTextureToBuffer: invalid texture handle\n");
        return;
    }

    // ── 目标缓冲必须是 host-visible ──────────────────────────────
    const VulkanDevice::VulkanBufferEntry* dst = m_device->GetBufferEntry(region.dst_buffer);
    if (dst == nullptr || dst->buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CopyTextureToBuffer: invalid destination buffer\n");
        return;
    }
    if (!dst->host_visible)
    {
        std::fprintf(
            stderr,
            "[RHI][Vulkan] CopyTextureToBuffer('%s'): the destination is DEVICE_LOCAL "
            "memory. The copy would succeed but the CPU could never read it -- the "
            "symptom is identical to 'the copy never ran'. Add BufferUsage::CpuWritable.\n",
            dst->name.c_str());
        return;
    }

    // ── 行距（单位：纹素）────────────────────────────────────────
    //
    // 后端决定行距（调用方不给，见 readback.hpp 的说明）。
    // Vulkan 没有 D3D12 的 256 字节约束，所以用紧凑行距。
    // 【这里原来是本文件里最假的一段代码，而且编译器一直在说】
    //
    // 改之前写的是：
    //     const uint32_t bytes_per_pixel = [&]
    //     {
    //         switch (resolved.is_back_buffer ? B8G8R8A8_UNORM : Unknown)
    //         {
    //             default: return 4u;
    //         }
    //     }();
    //
    // 那个 switch **只有 default**，所以它恒等于 4 —— 不管纹理是什么格式。
    // 它长得像"按格式分派"，实际什么也没分派。
    //
    // 编译器每轮构建都在报 C4065: "switch statement contains 'default' but
    // no 'case' labels"，而它被当成背景噪音过滤掉了。这与项目里记过的
    // 第 10 条教训是同一件事：**一条被过滤掉的警告，与一条不存在的警告，
    // 后果完全一样。**
    //
    // 那个 C4065 指向的正是一个真实缺陷：读回一张 R8_UNORM(1 字节) 或
    // R16G16B16A16_FLOAT(8 字节) 的纹理时，行距按 4 字节算 —— 解出来的
    // 像素整体错位，而且不报错。
    //
    // 现在改走公共层的 GetFormatByteSize（那张表覆盖每一个枚举值）。
    //
    // 【0 必须单独拦掉，不能靠后面的除法】未知格式会返回 0，
    // 而下面有一处 `row_pitch_bytes / bytes_per_pixel` —— 直接除就是
    // 整数除零。旧代码"恒为 4"反而掩盖了这个可能。
    const TextureFormat src_format = m_device->GetTextureInfo(region.texture).format;
    const uint32_t bytes_per_pixel = GetFormatByteSize(src_format);
    if (bytes_per_pixel == 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyTextureToBuffer: texture format %d has no defined byte "
                     "size, so the row pitch cannot be computed.\n",
                     static_cast<int>(src_format));
        return;
    }

    const uint32_t tight_pitch = region.width * bytes_per_pixel;
    const uint32_t row_pitch_bytes =
        (region.desired_row_pitch != 0) ? region.desired_row_pitch : tight_pitch;

    // ── 目标缓冲够不够大 ─────────────────────────────────────────
    //
    // 【这个检查 D3D12 侧一直有，Vulkan 侧一直没有】
    // 于是同一段"缓冲开小了"的调用代码：
    //     D3D12  拒绝执行并报出需要多少字节
    //     Vulkan **照发拷贝命令** —— GPU 往缓冲末尾之外写
    // 装校验层时会得到一句与调用点对不上的 VUID，没装校验层时
    // 就是静默的内存破坏。
    //
    // 这一条是本轮对齐两个后端时补上的。它同时说明一件事：
    // **同一个检查在两个后端上只写了一遍，是很常见的漏法** ——
    // 因为写第二个后端时，脑子里想的是"这个 API 的拷贝怎么写"，
    // 而不是"上一个后端还检查了什么"。
    const VulkanDevice::VulkanBufferEntry* dst_entry = m_device->GetBufferEntry(region.dst_buffer);
    if (dst_entry != nullptr)
    {
        const uint64_t needed =
            static_cast<uint64_t>(row_pitch_bytes) * region.height * region.depth;
        if (region.dst_offset + needed > dst_entry->size)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] CopyTextureToBuffer: readback buffer '%s' is too small: "
                         "need %llu bytes at offset %llu, but the buffer is %llu bytes.\n"
                         "             Use QueryTextureCopyRequirements() to size it.\n",
                         dst_entry->name.c_str(),
                         static_cast<unsigned long long>(needed),
                         static_cast<unsigned long long>(region.dst_offset),
                         static_cast<unsigned long long>(dst_entry->size));
            return;
        }
    }

    // ── dst_offset 的对齐要求（P1c-1：来自公共结构，不再写死 4）──
    // Vulkan：VkBufferImageCopy::bufferOffset 必须是纹素块大小的倍数
    // （非压缩格式即 4）；D3D12 是 512。同一个 offset 在两边合法性不同，
    // 所以规则由 `QueryTextureCopyRequirements().dst_offset_alignment`
    // 回报，本函数用同一份规则校验。
    const uint32_t dst_alignment =
        m_device->QueryTextureCopyRequirements(region).dst_offset_alignment;
    if (dst_alignment != 0 && (region.dst_offset % dst_alignment) != 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyTextureToBuffer: dst_offset %llu is not a multiple of %u "
                     "(%s requires it).\n",
                     static_cast<unsigned long long>(region.dst_offset),
                     dst_alignment,
                     "VkBufferImageCopy::bufferOffset");
        return;
    }

    // 【bufferRowLength 是纹素，不是字节】见函数头第 1 条。
    // 行距恰好等于紧凑值时填 0 —— 那是 Vulkan 表达"紧凑排布"的方式，
    // 而且比填一个恰好相等的值更明确。
    const uint32_t row_length_texels =
        (row_pitch_bytes == tight_pitch) ? 0u : (row_pitch_bytes / bytes_per_pixel);

    // ── 状态转换：转出去，拷，转回来 ─────────────────────────────
    const VkImageLayout original_layout = resolved.layout;
    const bool need_transition = (original_layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    if (need_transition)
    {
        const StateMapping src_map = ToVkState(ResourceState::CopySrc);

        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = original_layout;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = resolved.image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = region.mip_level;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = region.array_slice;
        barrier.subresourceRange.layerCount = 1;
        // 【UNDEFINED 时 srcAccessMask 必须为 0】规范要求 ——
        // "之前的访问"在逻辑上不存在。校验层会直接报错。
        barrier.srcAccessMask = (original_layout == VK_IMAGE_LAYOUT_UNDEFINED)
                                  ? 0
                                  : static_cast<VkAccessFlags>(VK_ACCESS_MEMORY_WRITE_BIT);
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        vkCmdPipelineBarrier(m_buffer,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             src_map.dst_stage,
                             0,
                             0,
                             nullptr,
                             0,
                             nullptr,
                             1,
                             &barrier);
    }

    // ── 拷贝 ─────────────────────────────────────────────────────
    VkBufferImageCopy copy{};
    copy.bufferOffset = region.dst_offset;
    copy.bufferRowLength = row_length_texels;  // 纹素（0 = 紧凑）
    copy.bufferImageHeight = 0;  // 0 = 紧凑
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = region.mip_level;
    copy.imageSubresource.baseArrayLayer = region.array_slice;
    copy.imageSubresource.layerCount = 1;
    copy.imageOffset = {static_cast<int32_t>(region.x),
                        static_cast<int32_t>(region.y),
                        static_cast<int32_t>(region.z)};
    copy.imageExtent = {region.width, region.height, region.depth};

    vkCmdCopyImageToBuffer(
        m_buffer, resolved.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buffer, 1, &copy);

    // ── 转回原布局（状态保持）────────────────────────────────────
    if (need_transition)
    {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = original_layout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = resolved.image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = region.mip_level;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = region.array_slice;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        // 【转回 UNDEFINED 时 dstAccessMask 必须为 0】与上面同理的对称情况：
        // 转入 UNDEFINED 表示"内容不再有意义"，没有任何后续访问需要可见性。
        barrier.dstAccessMask = (original_layout == VK_IMAGE_LAYOUT_UNDEFINED)
                                  ? 0
                                  : static_cast<VkAccessFlags>(VK_ACCESS_MEMORY_READ_BIT |
                                                               VK_ACCESS_MEMORY_WRITE_BIT);

        vkCmdPipelineBarrier(m_buffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0,
                             0,
                             nullptr,
                             0,
                             nullptr,
                             1,
                             &barrier);
    }

    // layout 没变，所以不需要 CommitImageLayout —— 这正是"状态保持"的好处：
    // 后端内部的记账不需要更新，也就不会因为漏更新而与现实脱节。
    //
    // 【但行距要记下来】MapBuffer 会把它回报给调用方（见 MappedBuffer::row_pitch）。
    m_device->SetReadbackRowPitch(region.dst_buffer, row_pitch_bytes);
}

// ─────────────────────────────────────────────────────────────────────
// 未实现部分
//
// 它们依赖"Vulkan 侧的纹理与描述符集"。
// 逐个报明确的名字，而不是笼统的"未实现"—— 排查时能直接看出
// 是哪一个环节缺失。
// ─────────────────────────────────────────────────────────────────────
// ─────────────────────────────────────────────────────────────────────
// BindGroup 绑定
//
// 【与 D3D12 侧的一处真实差异，而它解释了为什么这个函数在两边形状不同】
//
//   D3D12：SetGraphicsRootDescriptorTable(root_param_index, gpu_handle)
//          参数是**该 set 对应的 root parameter 下标**，由 layout 决定。
//          所以 D3D12 侧必须先 SetPipelineLayout，否则不知道往哪个下标塞。
//
//   Vulkan：vkCmdBindDescriptorSets(bindPoint, layout, firstSet, setCount,
//                                   pDescriptorSets, dynamicOffsetCount, ...)
//          参数是**显式的 pipeline layout 对象 + set 号**。
//
// 两者都需要 layout —— 但 D3D12 需要的是"从 layout 推出的下标"，
// 而 Vulkan 需要的是"layout 对象本身"。所以我们在
// SetPipelineLayout 里存下句柄（那里已经校验过），这里直接用它。
//
// 【firstSet 就是抽象层的 set 号】
// Vulkan 的 set 号直接对应抽象层的 set 号 —— 不需要 D3D12 那种
// RegisterSpace 的翻译。这是设计文档决策 4 说的"set 分区在 Vulkan 上
// 是一等概念"的直接体现。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetBindGroup(uint32_t set, BindGroupHandle group)
{
    if (!RequireRecording("SetBindGroup"))
    {
        return;
    }

    const VulkanDevice::VulkanPipelineLayoutEntry* layout =
        m_device->GetPipelineLayoutEntry(m_current_layout);
    if (layout == nullptr)
    {
        // 【这是一个真实的顺序错误，不是防御性代码】
        // vkCmdBindDescriptorSets 需要显式的 layout 参数，所以
        // SetPipelineLayout 必须在前。而**这个报错在 D3D12 上不存在**
        // （那边的报错是"绑到了错误的 root parameter 上"）——
        // 也就是说同一处误用在两个后端上的症状不同，
        // 而这个更明确。
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetBindGroup before SetPipelineLayout. Vulkan's "
                     "vkCmdBindDescriptorSets needs an explicit layout, so the layout must be "
                     "bound first.\n");
        return;
    }

    const VulkanDevice::VulkanBindGroupEntry* entry = m_device->GetBindGroupEntry(group);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetBindGroup: invalid handle\n");
        return;
    }
    if (entry->set != set)
    {
        // 【set 号必须与 BindGroup 创建时声明的一致】
        // 绑错 set 号在 D3D12 上表现为"着色器读到别的资源"，
        // 而 Vulkan 这边 vkCmdBindDescriptorSets 是按下标绑的 ——
        // 绑错位置同样不会报错，只是着色器读到的 set 内容不对。
        // 这里提前拦下来。
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetBindGroup: binding group '%s' was created for set %u but "
                     "is being bound at set %u.\n",
                     entry->name.c_str(),
                     entry->set,
                     set);
        return;
    }

    vkCmdBindDescriptorSets(m_buffer,
                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                            layout->layout,
                            set,
                            1,
                            &entry->set_handle,
                            0,
                            nullptr);  // 无动态偏移
}
// ─────────────────────────────────────────────────────────────────────
// push constant
//
// 【与 D3D12 的 root constants 是同一个概念的两种形状】
//
//   D3D12 ：SetGraphicsRoot32BitConstants(rootIndex, count, data, offset)
//           —— 按 **32 位字**计数，写进 b 寄存器，不占 RegisterSpace
//   Vulkan：vkCmdPushConstants(layout, stageFlags, offset, size, data)
//           —— 按**字节**计数，而且需要 layout 与 stageFlags
//
// 三个参数在 Vulkan 上必须由后端提供，而抽象层的签名
// `SetPushConstants(data, size)` 一个都没有：
//   layout       -> m_current_layout（SetPipelineLayout 已经记下来了）
//   stageFlags   -> 布局创建时声明的掩码（存在 layout entry 里）
//   offset       -> 恒为 0（抽象层一次写完整段）
//
// 【为什么抽象层不该暴露 stageFlags】
// 因为 D3D12 那边没有这个概念 —— 它的可见性由 b 寄存器的使用决定，
// 不由调用方声明。加进接口就等于把一个只有一个后端需要的字段
// 推给所有后端，而那正是抽象层要挡掉的东西。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetPushConstants(const void* data, uint32_t size)
{
    if (!RequireRecording("SetPushConstants"))
    {
        return;
    }

    if (data == nullptr || size == 0)
    {
        return;
    }

    if (!m_current_layout.IsValid())
    {
        // 【必须先绑管线布局】与 SetBindGroup 同一个前提，理由也相同：
        // vkCmdPushConstants 要一个 VkPipelineLayout，而它只能来自
        // 调用方先前绑定的那个。"先设 layout 再设参数"是显式绑定模型的
        // 直接后果，两个后端一致。
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetPushConstants: no pipeline layout is bound. "
                     "Call SetPipelineLayout() first.\n");
        return;
    }

    const VulkanDevice::VulkanPipelineLayoutEntry* layout =
        m_device->GetPipelineLayoutEntry(m_current_layout);
    if (layout == nullptr || layout->layout == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetPushConstants: the bound layout handle is stale\n");
        return;
    }

    if (layout->push_constant_size == 0)
    {
        // 【布局没声明 push constant range 就推不进去】
        // Vulkan 要求写入的区间必须落在布局声明的范围内，否则报
        // VUID-vkCmdPushConstants-offset-01795 一类。这里提前给出
        // 能指出根因的报错：**是布局没声明，不是数据有问题。**
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetPushConstants: the bound layout '%s' declares no push "
                     "constant range, so there is nowhere to push %u bytes into. Add a "
                     "PushConstantRange to PipelineLayoutDesc.\n",
                     layout->name.c_str(),
                     size);
        return;
    }

    if (size > layout->push_constant_size)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetPushConstants: %u bytes exceeds what the bound layout "
                     "'%s' declares (%u).\n",
                     size,
                     layout->name.c_str(),
                     layout->push_constant_size);
        return;
    }

    // 【size 必须是 4 的倍数】规范要求（Vulkan 的 push constant 按
    // 4 字节字对齐）。抽象层在 PushConstantRange 的注释里也写了
    // "必须是 4 的倍数"，但那是注释、不是检查 —— 所以这里必须拦。
    if ((size % 4) != 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetPushConstants: size %u is not a multiple of 4. Vulkan "
                     "push constants are addressed in 4-byte words.\n",
                     size);
        return;
    }

    vkCmdPushConstants(m_buffer,
                       layout->layout,
                       layout->push_constant_stages,
                       0,  // offset：抽象层一次写完整段
                       size,
                       data);
}

// ─────────────────────────────────────────────────────────────────────
// 顶点缓冲 / 索引缓冲的绑定
//
// 【与 D3D12 最大的结构差异：stride 不在绑定里，而在 PSO 里】
//
// D3D12：IASetVertexBuffers 收一个 D3D12_VERTEX_BUFFER_VIEW，里面同时有
//        BufferLocation / SizeInBytes / **StrideInBytes**。
//        —— 也就是说 stride 是**绑定时的参数**。
// Vulkan：vkCmdBindVertexBuffers 只收 (VkBuffer, offset) 两个数组，
//        stride 在 **VkVertexInputBindingDescription** 里，是
//        **管线创建时**的参数，每个 binding 号一个。
//
// 这个差异有一个直接可见的后果：
//   D3D12 上"同一个 PSO 配不同 stride 的缓冲"是**能跑的**（画出错位的
//   图形），Vulkan 上根本表达不出来 —— 换 stride 必须换 PSO。
// 而 D3D12 后端恰恰利用了这一点：它在绑定时把 entry->stride 填进 view，
// 于是 stride 错了不报错、只是图形错位。
//
// **Vulkan 这边没有这个自由度，反而是好事**：stride 只有一个来源
// （PSO 的输入布局），不存在"两个来源不一致"这种故障模式。
//
// 【usage 检查在两个后端上强度不同，而这个不同是真实的】
//   D3D12：BufferUsage 只是提示（缓冲在哪个堆上），不匹配仍然能跑，
//          所以那边只提示不拦。
//   Vulkan：VkBufferUsageFlags 是创建时定死的，缺了 VERTEX_BUFFER_BIT
//          就是**校验层错误 + 未定义行为**。所以这里必须拦。
// 同一个抽象概念在两个后端上一个是建议、一个是硬约束 ——
// 这正是"抽象层定边界、后端各自负责把边界翻译对"的意思。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::SetVertexBuffer(uint32_t slot, BufferHandle buffer, uint64_t offset)
{
    if (!RequireRecording("SetVertexBuffer"))
    {
        return;
    }

    const VulkanDevice::VulkanBufferEntry* entry = m_device->GetBufferEntry(buffer);
    if (entry == nullptr || entry->buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetVertexBuffer on an invalid handle\n");
        return;
    }

    if (!HasFlag(entry->usage, BufferUsage::Vertex))
    {
        // 【这是硬错误，不是提示】见上面的说明：
        // 缺 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT 会让 vkCmdBindVertexBuffers
        // 直接违反 VUID-vkCmdBindVertexBuffers-pBuffers-00627。
        std::fprintf(
            stderr,
            "[RHI][Vulkan] SetVertexBuffer: buffer '%s' was not created with "
            "BufferUsage::Vertex, so its VkBuffer lacks VK_BUFFER_USAGE_VERTEX_BUFFER_BIT. "
            "This would be a validation error, not a performance hint. Not binding it.\n",
            entry->name.c_str());
        return;
    }

    if (offset >= entry->size)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetVertexBuffer: offset %llu is past the end of buffer '%s' "
                     "(%llu bytes)\n",
                     static_cast<unsigned long long>(offset),
                     entry->name.c_str(),
                     static_cast<unsigned long long>(entry->size));
        return;
    }

    // 【为什么不需要 size 参数】D3D12 的 view 里有 SizeInBytes（让驱动知道
    // 顶点数据到哪里为止），Vulkan 没有这个字段 —— 顶点数由 Draw 的
    // vertexCount/firstVertex 决定，驱动按 stride 自己算边界。
    // 也就是说 Vulkan 把"缓冲有多长"这件事完全交给了绘制调用。
    const VkDeviceSize vk_offset = offset;
    vkCmdBindVertexBuffers(m_buffer, slot, 1, &entry->buffer, &vk_offset);
}

void VulkanCommandList::SetIndexBuffer(BufferHandle buffer, uint64_t offset, bool index32)
{
    if (!RequireRecording("SetIndexBuffer"))
    {
        return;
    }

    const VulkanDevice::VulkanBufferEntry* entry = m_device->GetBufferEntry(buffer);
    if (entry == nullptr || entry->buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetIndexBuffer on an invalid handle\n");
        return;
    }

    if (!HasFlag(entry->usage, BufferUsage::Index))
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetIndexBuffer: buffer '%s' was not created with "
                     "BufferUsage::Index, so its VkBuffer lacks VK_BUFFER_USAGE_INDEX_BUFFER_BIT. "
                     "Not binding it.\n",
                     entry->name.c_str());
        return;
    }

    if (offset >= entry->size)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] SetIndexBuffer: offset %llu is past the end of buffer '%s' "
                     "(%llu bytes)\n",
                     static_cast<unsigned long long>(offset),
                     entry->name.c_str(),
                     static_cast<unsigned long long>(entry->size));
        return;
    }

    // 【索引格式：与 D3D12 同一个枚举值、不同拼写】
    // D3D12 的 DXGI_FORMAT_R32_UINT / R16_UINT 在这里变成
    // VK_INDEX_TYPE_UINT32 / UINT16 —— 一个 int 换成一个枚举。
    // 抽象层用 bool index32 表达它，因为只有两种选择；
    // 而两个后端各自把它翻译成自己的形状。
    const VkIndexType type = index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    vkCmdBindIndexBuffer(m_buffer, entry->buffer, offset, type);
}

// ─────────────────────────────────────────────────────────────────────
// 缓冲 -> 缓冲拷贝
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::CopyBuffer(BufferHandle dst, BufferHandle src, const BufferCopy& region)
{
    // 【录制守卫放在最前面 —— 与 D3D12 侧同序】
    //
    // 顺序不是风格问题：如果两个后端把这两个守卫写反，
    // 同一次误用（既没 Begin 又在 pass 内）会给出**两句不同的报错**，
    // 而"同一句话"正是这些检查能被一条 grep 覆盖的前提。
    // 前一轮在 CopyTextureToBuffer 上已经吃过一次"顺序让一条检查
    // 被另一条掩盖"的亏（缺陷 44），这里一并统一。
    if (!RequireRecording("CopyBuffer"))
    {
        return;
    }

    // 【拷贝不能在 pass 内 —— 这一条与 D3D12 侧逐字相同】
    //
    // D3D12 没有这个限制，所以漏掉检查的代码在 D3D12 上完全正常；
    // 而 Vulkan 规定 vkCmdCopyBuffer 必须在 render pass 之外。
    // D3D12 侧那条检查的注释里写着"现在报错，是把这个发现提前到
    // 重构成本最低的时候" —— 这里就是那个判断的兑现处：
    // **同一个约束在两个后端上都拦，调用方才不会写出只在一边能跑的代码。**
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyBuffer is not allowed inside a render pass. "
                     "Call EndRenderPass() first.\n");
        return;
    }

    const VulkanDevice::VulkanBufferEntry* dst_entry = m_device->GetBufferEntry(dst);
    const VulkanDevice::VulkanBufferEntry* src_entry = m_device->GetBufferEntry(src);
    if (dst_entry == nullptr || dst_entry->buffer == VK_NULL_HANDLE || src_entry == nullptr ||
        src_entry->buffer == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CopyBuffer on an invalid handle\n");
        return;
    }

    if (region.size == 0)
    {
        // 【这条注释以前写着"与 D3D12 侧同一个判断"，而那是假的】
        //
        // D3D12 侧当时**根本没有**这条检查。一条描述不存在的检查的注释，
        // 比没有注释更坏 —— 读的人会据此认为两边一致，于是不再去看另一边。
        // 前一轮已经补上了 D3D12 侧的那一条，现在这句话才成立。
        std::fprintf(stderr, "[RHI][Vulkan] CopyBuffer: size is 0 (nothing would be copied)\n");
        return;
    }

    // 【范围检查：抽象层不做，但这里做了】
    // 越界的拷贝在 D3D12 上由调试层报，在 Vulkan 上是
    // VUID-vkCmdCopyBuffer-srcOffset-00113 一类的校验错误。
    // 提前报出来的好处是能指出**是哪个缓冲、越界多少** ——
    // 校验层只会给一个句柄。
    if (region.src_offset + region.size > src_entry->size ||
        region.dst_offset + region.size > dst_entry->size)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CopyBuffer('%s' -> '%s'): %llu bytes at src+%llu / dst+%llu "
                     "runs past the end (src=%llu bytes, dst=%llu bytes)\n",
                     src_entry->name.c_str(),
                     dst_entry->name.c_str(),
                     static_cast<unsigned long long>(region.size),
                     static_cast<unsigned long long>(region.src_offset),
                     static_cast<unsigned long long>(region.dst_offset),
                     static_cast<unsigned long long>(src_entry->size),
                     static_cast<unsigned long long>(dst_entry->size));
        return;
    }

    VkBufferCopy vk_region{};
    vk_region.srcOffset = region.src_offset;
    vk_region.dstOffset = region.dst_offset;
    vk_region.size = region.size;

    // 【与 D3D12 的一处真实差异：行距对齐】
    // D3D12 的纹理上传要求 staging 缓冲的行距按 256 字节对齐
    // （D3D12_TEXTURE_DATA_PITCH_ALIGNMENT），所以那边有一整套
    // 逐行重排的代码。**缓冲到缓冲的拷贝没有这个要求** ——
    // 对齐约束属于"纹理 ↔ 缓冲"，不属于"缓冲 ↔ 缓冲"。
    // 也就是说这块代码比 D3D12 侧短，不是因为简化，是因为约束不同。
    vkCmdCopyBuffer(m_buffer, src_entry->buffer, dst_entry->buffer, 1, &vk_region);

    // 【这里不更新 src/dst 的记账状态】
    //
    // 拷贝本身不改变"这个缓冲是做什么用的"——它只是往 dst 写了数据。
    // D3D12 侧的 CopyBuffer 同样不改状态：那边改状态的是
    // CopyTextureToBuffer 走的 Transition。**两个后端在这里一致**，
    // 而一致是刻意的：如果一边改记账、另一边不改，
    // 调用方按 GetBufferInfo 写的 before 就会在其中一边被拒。
    //
    // 代价是调用方必须自己 Transition 到 CopyDst / CopySrc 再拷 ——
    // 而那正是抽象层"显式同步"的意图（见 device.hpp 缺陷 6 的说明）。
}

// 调试标记：VK_EXT_debug_utils 的 vkCmdBeginDebugUtilsLabelEXT。
// 它的收益与 D3D12 的 PIX marker 一样是"在 RenderDoc 里按名字看 pass"。
//
// 【这一对函数能验证到什么，值得先写清楚】
// 它**没有返回值可断言** —— 标记不会改变任何像素，也没有任何 API
// 能把"当前有哪些标记区"读回来。所以"标记对不对"这件事本身
// 是断言不了的。能断言的是它的**结构性约束**，一共两条：
//   1) 标记区必须配对。多一个 End 或少一个 End，校验层会报
//      VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01912。
//      下面我们自己先查一遍，所以这条在没装校验层时也成立。
//   2) 下标不能在没在录制的命令缓冲上发（见 m_recording 检查）。
// 这两条都**能**被破坏、也**能**被观察到，所以不是空话。
// 而"RenderDoc 里真的能看到分组"只能靠人眼在抓帧里确认 ——
// 这部分我不会假装它被自动验证了。
void VulkanCommandList::BeginEvent(const char* name)
{
    // 【措辞统一到 `<操作名> outside Begin/End`】
    // 这里原来是 "CommandList::BeginEvent('...') outside a recording command
    // buffer -- dropped."，与其余 13 处不同、也与 D3D12 侧不同。
    // 结果是验收脚本没法用一条匹配覆盖它 —— 而**统一措辞本身就是这条
    // 检查能成立的前提**：同一种错误在全项目里应该只有一种说法。
    if (!RequireRecording("BeginEvent"))
    {
        return;
    }

    // 【失败时不增加深度，这一步是关键】
    // 没装调试工具时 BeginDebugLabel 返回 false，什么也没记录。
    // 如果这里仍然 ++，那么配对的 EndEvent 就会发出一个
    // **没有对应开始**的 vkCmdEndDebugUtilsLabelEXT —— 校验层会报错，
    // 而这个错误完全是我们在记账里造出来的，跟调用方无关。
    if (!m_device->BeginDebugLabel(m_buffer, name))
    {
        return;
    }
    ++m_debug_label_depth;
}

void VulkanCommandList::EndEvent()
{
    if (m_debug_label_depth == 0)
    {
        // 【自己先报，不等校验层】
        // 校验层报的是"有一个结束没有开始"，而它不知道是谁写的。
        // 这里报的是"调用方多调了一次 EndEvent"，能被直接定位。
        std::fprintf(stderr, "[RHI][Vulkan] CommandList::EndEvent without a matching BeginEvent\n");
        return;
    }

    m_device->EndDebugLabel(m_buffer);
    --m_debug_label_depth;
}

}  // namespace Daedalus::RHI
