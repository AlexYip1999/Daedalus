#pragma once
//
// Vulkan 命令列表 —— 后端私有头
//
// 【这个类现在只实现"能跑通交换链探针"所需的那部分】
//
// 它不是"简化版"，而是**按可验证性排序**的结果：
//   Begin / End            真的调用 vkBeginCommandBuffer / vkEndCommandBuffer
//   Transition             真的记录 vkCmdPipelineBarrier
//   SetRenderTargets       真的 vkCmdBeginRendering（含 loadOp::Clear）
//   EndRenderPass          真的 vkCmdEndRendering
//   ClearRenderTarget 等   在 pass 外调用时会被拒绝（与 D3D12 侧同一套约束）
//
// 未实现的那部分（Draw / SetPipeline / SetBindGroup / Copy*）走
// NotImplemented —— 因为 Vulkan 侧的缓冲、纹理、管线都还没落地，
// 强行实现它们只会得到一段没有测试覆盖的代码。
//
// 【为什么现在就要有这个类，而不是等全部资源类型做完】
// 因为"交换链能不能显示"是一个**独立可验证的里程碑**，而它需要的
// 命令录制恰好是最小集。把它做完并验证，比把六种资源类型各做一半
// 然后发现呈现路径有结构性问题要好得多。
//
#include "runtime/function/render/rhi/command_list.hpp"

#include <vulkan/vulkan.h>

#include <memory>
#include <vector>

namespace Daedalus::RHI
{

class VulkanDevice;

class VulkanCommandList final : public CommandList
{
public:
    VulkanCommandList(VulkanDevice* device, VkCommandBuffer buffer);
    virtual ~VulkanCommandList() override;

    void Begin() override;
    void End() override;

    // 【Vulkan 的 Transition 与 D3D12 的语义差别值得说清】
    //   D3D12：state 是"资源在做什么"，转换由驱动解释
    //   Vulkan：**layout 是内存排布**，且必须显式给出 src/dst 的
    //           stage 与 access mask —— 缺一个就是数据竞争
    //
    // 抽象层只给 (before, after) 两个 ResourceState，所以后端要把
    // 每个状态展开成 (layout, src_stage, src_access, dst_stage, dst_access)。
    // 那个展开表在 vulkan_swapchain.cpp 里（ToVkState）。
    void Transition(TextureHandle texture, ResourceState before, ResourceState after) override;
    void Transition(BufferHandle buffer, ResourceState before, ResourceState after) override;

    void SetPipelineLayout(PipelineLayoutHandle layout) override;
    void SetPipeline(PipelineHandle pipeline) override;
    void SetBindGroup(uint32_t set, BindGroupHandle group) override;
    void SetPushConstants(const void* data, uint32_t size) override;

    void SetVertexBuffer(uint32_t slot, BufferHandle buffer, uint64_t offset) override;
    void SetIndexBuffer(BufferHandle buffer, uint64_t offset, bool index32) override;

    void Draw(uint32_t vertex_count, uint32_t first_vertex) override;
    void DrawIndexed(uint32_t index_count, uint32_t first_index, int32_t base_vertex) override;

    void SetRenderTargets(const RenderTargets& targets) override;
    void EndRenderPass() override;
    void ClearRenderTarget(TextureHandle color, const float rgba[4]) override;
    void ClearDepth(TextureHandle depth, float value = 1.0f, uint8_t stencil = 0) override;

    void CopyBuffer(BufferHandle dst, BufferHandle src, const BufferCopy& region) override;
    void CopyTextureToBuffer(const TextureCopy& region) override;

    void BeginEvent(const char* name) override;
    void EndEvent() override;

    bool IsRecording() const override
    {
        return m_recording;
    }

private:
    void NotImplemented(const char* what) const;

    // ── 录制状态守卫 ─────────────────────────────────────────────
    //
    // 【为什么把它从 14 处内联的检查收成一个函数】
    //
    // 它修的是一处真实存在过的跨后端分歧：收拢之前 Vulkan 有 14 个操作
    // 检查录制状态，而 D3D12 只有 2 个 —— 同一段漏了 Begin() 的上层代码
    // 在两个后端上得到的诊断信息完全不同。
    //
    // 收成一个函数之后，"覆盖度"变成一个可以被机器数出来的东西：
    // 探针对着 16 个操作各调一次，数报错条数，漏掉任何一个就对不上。
    // 14 处各写一遍的写法下，第 15 个操作会不会被漏掉只能靠人记住。
    //
    // 【措辞必须与 D3D12 侧逐字一致】
    // 共同的可匹配片段是 `<操作名> outside Begin/End`，
    // 验收脚本因此只写一条匹配就能同时覆盖两个后端。
    bool RequireRecording(const char* what) const;

    // 设 viewport —— 见 .cpp 里关于 NDC y 轴的那段说明。
    // 抽成独立函数是因为它同时被 SetRenderTargets 调用，
    // 而那段"为什么要翻转"的理由只该写一次。
    void SetViewportAndScissor(uint32_t width, uint32_t height);

    VulkanDevice* m_device{nullptr};  // 不持有所有权
    VkCommandBuffer m_buffer{VK_NULL_HANDLE};
    bool m_recording{false};

    // 当前绑定的管线布局。
    // 【为什么要记】因为 SetBindGroup 需要它来推算描述符集编号，
    // 而 Vulkan 的 vkCmdBindDescriptorSets 需要**显式的 layout 参数**
    // （不像 D3D12 那样由 root signature 隐含）。
    PipelineLayoutHandle m_current_layout{};

    // ── pass 记账 ────────────────────────────────────────────────
    //
    // 【与 D3D12 侧同构，理由也一样】
    // Vulkan 有真的 render pass 对象（dynamic rendering 下是一次
    // vkCmdBeginRendering 调用），但抽象层需要知道"现在在不在 pass 里"
    // 才能拒绝那些 Vulkan 不允许出现在 pass 内的操作（清屏、拷贝）。
    //
    // 这个记账不是"重复实现 Vulkan 已有的东西"——Vulkan 只知道
    // pass 开始了，不知道"调用方想干什么"。
    bool m_in_pass{false};

    // pass 用的附着点（vkCmdBeginRendering 需要它们，但我们只在这里
    // 记录，真正使用在 SetRenderTargets 里）
    std::vector<VkRenderingAttachmentInfo> m_color_attachments;

    // 【深度附着点为什么是独立成员而不是放进上面的 vector】
    // 因为 VkRenderingInfo 对两者的形状不同：颜色是
    // (count, pointer-to-array)，深度是**单个指针**。
    // 而那个指针必须在 vkCmdBeginRendering 期间保持有效 ——
    // 所以它不能是 SetRenderTargets 里的局部变量。
    // 这正是"颜色是数组、深度是单个"这个 API 形状带来的直接后果，
    // 与 D3D12 的 OMSetRenderTargets(RTV数组 + 单个DSV) 一致。
    VkRenderingAttachmentInfo m_depth_attachment{};

    // 【这两个字段的分工，值得说清楚，因为它们看起来重复】
    //   m_has_depth        —— 调用方**要求**了深度（targets.has_depth）
    //   m_depth_attachment —— 实际**接上**的深度附着点（view 解析成功才有）
    // 只留一个的话，"要求了但没接上"这种状态就表达不出来，
    // 而那正是本文件刚修掉的那个缺陷的形态：静默地少做一件事。
    bool m_has_depth{false};
    uint32_t m_pass_width{0};
    uint32_t m_pass_height{0};

    // ── 调试标记的嵌套深度 ───────────────────────────────────────
    //
    // 【为什么需要一个计数器，而不是直接把调用透传给 vkCmd*】
    //
    // 第一，**没装调试工具时标记根本不会被记录**（函数指针是 nullptr），
    // 而 Vulkan **不允许**只结束一个没有开始过的标记区
    // （VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01912）。
    // 于是"开始被跳过了、结束照发"就是一个校验层会报的错。
    // 计数器让"开始过几次"变成我们自己知道的事实，
    // 结束的那一侧就不会盲发。
    //
    // 第二，它让**我们自己**能报出"EndEvent 多于 BeginEvent" ——
    // 而不必等校验层。这与 m_in_pass 是同一个理由：
    // Vulkan 知道标记区开了，但不知道调用方想干什么。
    //
    // 【它与 m_in_pass 的一个区别】
    // 标记区是可以嵌套的（pass 里再标一段），所以是计数器不是布尔。
    // 而嵌套正是它的用处：抓帧里想看"第 3 个 pass 的后处理那一小段"。
    uint32_t m_debug_label_depth{0};
};

}  // namespace Daedalus::RHI
