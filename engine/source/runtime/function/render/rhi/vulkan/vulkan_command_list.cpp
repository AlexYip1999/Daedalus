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
#include "runtime/function/render/rhi/vulkan/vulkan_command_list.hpp"
#include "runtime/function/render/rhi/vulkan/vulkan_device.hpp"
#include "runtime/function/render/rhi/vulkan/vulkan_translate.hpp"

#include <cstdio>

namespace Daedalus::RHI
{


VulkanCommandList::VulkanCommandList(VulkanDevice* device, VkCommandBuffer buffer)
    : m_device(device)
    , m_buffer(buffer)
{
}

VulkanCommandList::~VulkanCommandList() = default;

void VulkanCommandList::NotImplemented(const char* what) const
{
    std::fprintf(stderr,
                 "[RHI][Vulkan] NOT IMPLEMENTED yet: CommandList::%s -- buffers, textures, "
                 "pipelines and bind groups are not available on this backend yet, so there is "
                 "nothing to draw with.\n", what);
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

    VkCommandBufferBeginInfo info{ };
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
        std::fprintf(stderr, "[RHI][Vulkan] vkBeginCommandBuffer failed (%d)\n", static_cast<int>(r));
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] Transition outside Begin/End\n");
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
    const bool first_use_of_acquired_image =
        resolved.is_back_buffer &&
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
                     ToString(before), ToString(tracked));
    }

    if (before == after)
    {
        return;
    }

    const StateMapping src = ToVkState(before);
    const StateMapping dst = ToVkState(after);

    VkImageMemoryBarrier barrier{ };
    barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // 用**实际 layout**，不用调用者的声明 —— 见上面那段说明
    barrier.oldLayout           = resolved.layout;
    barrier.newLayout           = dst.layout;
    // 【queue family 的 -1 表示"不转移所有权"】
    // 填具体值会触发一次所有权转移，而那需要两端都同步。
    // 单队列阶段统一用 IGNORED。
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image               = resolved.image;
    barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel   = 0;
    barrier.subresourceRange.levelCount     = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount     = 1;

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
                         0,                       // dependencyFlags
                         0, nullptr,              // memory barriers
                         0, nullptr,              // buffer barriers
                         1, &barrier);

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

void VulkanCommandList::Transition(BufferHandle buffer, ResourceState before, ResourceState after)
{
    // 【缓冲的屏障与图像不同，而抽象层把它们写成了同一个方法】
    // Vulkan 的缓冲区没有 layout —— 它只需要
    // VkBufferMemoryBarrier{ srcAccessMask, dstAccessMask, offset, size }。
    // D3D12 那边缓冲与图像用同一个 ResourceBarrier 结构（都有 StateBefore/After）。
    //
    // 这是抽象层"两个 API 取交集"的一处体现：方法签名一样，
    // 两个后端的实现形状不同。
    (void)buffer;
    (void)before;
    (void)after;
    NotImplemented("Transition(buffer)");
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetRenderTargets outside Begin/End\n");
        return;
    }
    if (targets.color_count == 0)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetRenderTargets: no color targets\n");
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

    VkExtent2D extent{ 0, 0 };

    for (uint32_t i = 0; i < targets.color_count && i < 8; ++i)
    {
        VulkanDevice::ResolvedImage resolved;
        if (!m_device->ResolveImage(targets.color[i], resolved))
        {
            std::fprintf(stderr, "[RHI][Vulkan] SetRenderTargets: target %u is not resolvable\n", i);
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
                         i, static_cast<int>(resolved.layout));
            return;
        }

        VkRenderingAttachmentInfo attach{ };
        attach.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attach.imageView   = resolved.view;
        attach.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        switch (targets.color_load[i])
        {
            case LoadOp::Load:     attach.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;     break;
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
        extent = { resolved.width, resolved.height };
    }

    m_pass_width  = extent.width;
    m_pass_height = extent.height;

    // 【viewport 与 scissor 在 pass 之前设】
    // 它们属于命令列表状态（与 D3D12 侧同一个模型），
    // 而且 vkCmdSetViewport 在渲染 pass 内外都可以调用 ——
    // 放在 BeginRendering 之前更清楚：它描述的是"往哪个区域画"，
    // 而那在 pass 开始时就已经确定。
    SetViewportAndScissor(m_pass_width, m_pass_height);

    VkRenderingInfo render_info{ };
    render_info.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render_info.renderArea.offset    = { 0, 0 };
    render_info.renderArea.extent    = extent;
    render_info.layerCount           = 1;
    render_info.colorAttachmentCount = static_cast<uint32_t>(m_color_attachments.size());
    render_info.pColorAttachments    = m_color_attachments.data();
    render_info.pDepthAttachment     = nullptr;
    render_info.pStencilAttachment   = nullptr;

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
    if (targets.has_depth)
    {
        VulkanDevice::ResolvedImage depth{ };
        if (m_device->ResolveImage(targets.depth, depth))
        {
            m_depth_attachment = VkRenderingAttachmentInfo{ };
            m_depth_attachment.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            m_depth_attachment.imageView   = depth.view;
            m_depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            m_depth_attachment.loadOp      = (targets.depth_load == LoadOp::Clear)
                                                 ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                 : VK_ATTACHMENT_LOAD_OP_LOAD;
            m_depth_attachment.storeOp     = (targets.depth_store == StoreOp::DontCare)
                                                 ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                                 : VK_ATTACHMENT_STORE_OP_STORE;
            m_depth_attachment.clearValue.depthStencil.depth   = targets.depth_clear_value;
            m_depth_attachment.clearValue.depthStencil.stencil = targets.stencil_clear_value;

            render_info.pDepthAttachment = &m_depth_attachment;
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] SetRenderTargets: has_depth is set but the depth handle "
                         "does not resolve to an image; the pass will run WITHOUT depth testing.\n");
        }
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
// 【与 D3D12 侧完全相同的约束，理由也相同】
// 在 pass 内调用它会被拒绝，因为 Vulkan 表达不了
// （pass 内图像布局是附着点布局，而 vkCmdClearColorImage
//   要求 GENERAL 或 TRANSFER_DST）。
//
// 【但这个实现本身也报未实现，原因不同】
// 它需要把图像转到 TRANSFER_DST、调用 vkCmdClearColorImage、
// 再转回调用者想要的状态 —— 而"调用者想要的状态"它不知道。
// D3D12 那边没有这个问题（清屏不改变状态）。
//
// 这是抽象层的一处**尚未解决的裂缝**：ClearRenderTarget 的
// 语义在两个后端上并不完全等价。记在这里，不假装它不存在。
// ─────────────────────────────────────────────────────────────────────
void VulkanCommandList::ClearRenderTarget(TextureHandle color, const float rgba[4])
{
    (void)color;
    (void)rgba;
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearRenderTarget is not allowed inside a render pass "
                     "(same constraint as D3D12, and here it is a hard Vulkan limitation). "
                     "Use RenderTargets::SetColorClear().\n");
        return;
    }
    NotImplemented("ClearRenderTarget");
}

void VulkanCommandList::ClearDepth(TextureHandle depth, float value, uint8_t stencil)
{
    (void)depth;
    (void)value;
    (void)stencil;
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] ClearDepth is not allowed inside a render pass. "
                     "Use RenderTargets::SetDepthClear().\n");
        return;
    }
    NotImplemented("ClearDepth");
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
    VkViewport viewport{ };
    viewport.x        = 0.0f;
    // y 从 height 开始、高度为负 —— 见上面那段说明
    viewport.y        = static_cast<float>(height);
    viewport.width    = static_cast<float>(width);
    viewport.height   = -static_cast<float>(height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    vkCmdSetViewport(m_buffer, 0, 1, &viewport);

    VkRect2D scissor{ };
    scissor.offset = { 0, 0 };
    scissor.extent = { width, height };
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetPipelineLayout outside Begin/End\n");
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetPipeline outside Begin/End\n");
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] Draw outside Begin/End\n");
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] DrawIndexed outside Begin/End\n");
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CopyTextureToBuffer outside Begin/End\n");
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
        std::fprintf(stderr,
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
    const uint32_t bytes_per_pixel = [&] {
        switch (resolved.is_back_buffer ? TextureFormat::B8G8R8A8_UNORM : TextureFormat::Unknown)
        {
            default: return 4u;
        }
    }();

    const uint32_t tight_pitch = region.width * bytes_per_pixel;
    const uint32_t row_pitch_bytes = (region.desired_row_pitch != 0) ? region.desired_row_pitch
                                                                    : tight_pitch;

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

        VkImageMemoryBarrier barrier{ };
        barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout           = original_layout;
        barrier.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = resolved.image;
        barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel   = region.mip_level;
        barrier.subresourceRange.levelCount     = 1;
        barrier.subresourceRange.baseArrayLayer = region.array_slice;
        barrier.subresourceRange.layerCount     = 1;
        // 【UNDEFINED 时 srcAccessMask 必须为 0】规范要求 ——
        // "之前的访问"在逻辑上不存在。校验层会直接报错。
        barrier.srcAccessMask = (original_layout == VK_IMAGE_LAYOUT_UNDEFINED)
                              ? 0
                              : static_cast<VkAccessFlags>(VK_ACCESS_MEMORY_WRITE_BIT);
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        vkCmdPipelineBarrier(m_buffer,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             src_map.dst_stage,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    // ── 拷贝 ─────────────────────────────────────────────────────
    VkBufferImageCopy copy{ };
    copy.bufferOffset      = region.dst_offset;
    copy.bufferRowLength   = row_length_texels;   // 纹素（0 = 紧凑）
    copy.bufferImageHeight = 0;                   // 0 = 紧凑
    copy.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel       = region.mip_level;
    copy.imageSubresource.baseArrayLayer = region.array_slice;
    copy.imageSubresource.layerCount     = 1;
    copy.imageOffset = { static_cast<int32_t>(region.x),
                         static_cast<int32_t>(region.y),
                         static_cast<int32_t>(region.z) };
    copy.imageExtent = { region.width, region.height, region.depth };

    vkCmdCopyImageToBuffer(m_buffer, resolved.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst->buffer, 1, &copy);

    // ── 转回原布局（状态保持）────────────────────────────────────
    if (need_transition)
    {
        VkImageMemoryBarrier barrier{ };
        barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout           = original_layout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = resolved.image;
        barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel   = region.mip_level;
        barrier.subresourceRange.levelCount     = 1;
        barrier.subresourceRange.baseArrayLayer = region.array_slice;
        barrier.subresourceRange.layerCount     = 1;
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
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetBindGroup outside Begin/End\n");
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
                     entry->name.c_str(), entry->set, set);
        return;
    }

    vkCmdBindDescriptorSets(m_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            layout->layout,
                            set, 1, &entry->set_handle,
                            0, nullptr);   // 无动态偏移
}
void VulkanCommandList::SetPushConstants(const void*, uint32_t) { NotImplemented("SetPushConstants"); }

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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetVertexBuffer outside Begin/End\n");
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
        std::fprintf(stderr,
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
    if (!m_recording)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetIndexBuffer outside Begin/End\n");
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

void VulkanCommandList::CopyBuffer(BufferHandle, BufferHandle, const BufferCopy&) { NotImplemented("CopyBuffer"); }

// 调试标记：VK_EXT_debug_utils 的 vkCmdBeginDebugUtilsLabelEXT。
// 它的收益与 D3D12 的 PIX marker 一样是"在 RenderDoc 里按名字看 pass"。
void VulkanCommandList::BeginEvent(const char* name) { (void)name; NotImplemented("BeginEvent"); }
void VulkanCommandList::EndEvent()                   { NotImplemented("EndEvent"); }

} // namespace Daedalus::RHI
