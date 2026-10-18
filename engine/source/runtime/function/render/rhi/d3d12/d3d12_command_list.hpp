#pragma once
//
// D3D12 命令列表 —— 私有头
//
#include "runtime/function/render/rhi/command_list.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <memory>

namespace Daedalus::RHI
{

class D3D12Device;
struct D3D12CommandListState;

class D3D12CommandList final : public CommandList
{
public:
    D3D12CommandList(D3D12Device* device,
                     ID3D12GraphicsCommandList* list,
                     std::shared_ptr<D3D12CommandListState> state);
    // 必须显式声明为 virtual：这个对象由 D3D12Device 持有，
    // 但 CommandList* 会被交到上层手里。声明了虚析构，
    // unique_ptr<D3D12CommandList> 的删除器才能在类型完整处正确实例化。
    virtual ~D3D12CommandList() override;

    void Begin() override;
    void End() override;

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

    // 后端内部：D3D12Device::EndFrame 用它判断这一帧有没有录过东西
    bool IsRecording() const override;

    // 本帧已录制的 draw call 数。用于"这一帧到底画了没有"的排查 ——
    // 黑屏时第一个该问的问题就是它，而它比看代码快得多。
    uint32_t GetDrawCallCount() const
    {
        return m_draw_call_count;
    }

private:
    // ── 录制状态守卫 ─────────────────────────────────────────────
    //
    // 【为什么需要它，而不是每个函数里自己写一遍】
    //
    // 这不是"少写几行"的问题，是一个已经存在的**跨后端分歧**：
    // 加上这个守卫之前，Vulkan 侧 16 个会产生命令的操作里有 14 个检查了
    // 录制状态，而 D3D12 侧只有 2 个。也就是说同一段上层代码漏了 Begin()，
    // 在 Vulkan 上会得到 14 条指名道姓的报错，在 D3D12 上最多得到
    // 一条调试层的泛泛提示 —— 而**关掉调试层之后一条都没有**。
    //
    // 两个后端对同一次误用反应不同，正是抽象层最该避免的事。
    // 方向也是确定的：Vulkan **不可能**在没开始录制的命令缓冲上发命令，
    // 所以抽象层只能取严的那一边（与 project 里其他几处
    // "抽象层比 D3D12 更严"的理由同源）。
    //
    // 【收进一个函数的价值在于"覆盖度可以被检查"】
    // 16 处各写一遍的写法下，第 17 个操作会不会被漏掉，只能靠人记住。
    // 收进一个函数之后，探针可以对着 16 个操作各调一次并数报错条数 ——
    // 漏掉任何一个，条数就对不上。
    //
    // 返回值是"可以继续"，所以调用点的形状统一是：
    //     if (!RequireRecording("SetVertexBuffer")) { return; }
    bool RequireRecording(const char* what);

    // pass 收尾：应用 store 语义并清掉 pass 内状态。
    // 【调用它的时机也是它存在的理由】
    // 每次调用都必须紧跟一次"状态转换"，因为 store 语义（StoreOp::DontCare）
    // 绑定在"pass 结束"这一刻上，而不是绑定在某个 RTV 上。
    // D3D12 目前对 DontCare 没有可观察行为，但转换时机必须在这里确定，
    // 否则 Vulkan 后端接进来时两边对"何时算 pass 结束"的理解会不一致。
    void EndPassInternal(const char* why);

    // SetRenderTargets 的附着点校验。
    // 这是缺陷 6（current_state）的直接用途：把"视图与资源状态不匹配"
    // 这一类 D3D12 调试层不会报、只在显卡上表现为花屏的错误，变成一行明确报错。
    bool ValidateAttachmentStates(const RenderTargets& targets) const;

    // 绑定附着点集合、设置 viewport / scissor。
    void BindAttachments(const RenderTargets& targets);

    D3D12Device* m_device{nullptr};  // 不持有所有权
    ID3D12GraphicsCommandList* m_list{nullptr};  // 不持有所有权，由 Device 持有
    std::shared_ptr<D3D12CommandListState> m_state;

    // 记账：当前绑定的 layout 与它的 push constant 槽位。
    // 为什么要记 push constant 下标：SetPushConstants 需要它，而它由
    // layout 决定 —— 不记的话就得在每次推送时常量时重新推导 root parameter
    // 下标，那等于把"set 展开成几个 root parameter"的逻辑散到两处。
    PipelineLayoutHandle m_current_layout{};
    uint32_t m_push_constant_index{0xFFFFFFFFu};

    // 每帧的 draw call 计数，供性能统计与"这一帧真的画了东西吗"的排查
    uint32_t m_draw_call_count{0};

    // ── 当前 pass 的记账 ─────────────────────────────────────────
    //
    // 【为什么后端也要记这个，而不是"转发给 D3D12 就行"】
    // D3D12 里没有 pass 这个对象：OMSetRenderTargets 设了就设了，
    // 没有"结束"的概念。但抽象层有（因为 Vulkan 有），所以后端必须
    // 自己维护这份状态，才能：
    //   1) 在 pass 内调用 Clear*/Copy* 时报错（这些操作 Vulkan 放不进 pass）
    //   2) 在切换目标或 End() 时知道要收尾哪个 pass
    // 这正是"抽象层比 D3D12 更严"的地方 —— 而它更严的原因不是洁癖，
    // 是另一个后端确实表达不了。
    bool m_in_pass{false};
    TextureHandle m_pass_color[8]{};
    uint32_t m_pass_color_count{0};
    TextureHandle m_pass_depth{};
    bool m_pass_has_depth{false};

    // ── 调试标记的嵌套深度 ───────────────────────────────────────
    //
    // 【D3D12 明明有 BeginEvent/EndEvent，为什么还要自己记一个数】
    //
    // 因为 D3D12 的调试层**不会**为"EndEvent 多于 BeginEvent"报错 ——
    // 它把这个错容忍掉了。容忍的后果是：调用方多写了一个 EndEvent，
    // 抓帧里从那一点开始的所有绘制都跑到上一层分组里去了，
    // 而**没有任何一处会告诉你**。
    //
    // 所以这个计数器在这里的作用与 Vulkan 侧不同：
    //   Vulkan：防止我们发出一个校验层会报的非法调用（正确性）
    //   D3D12 ：把调试层不报的误用变成一行我们自己的报错（可观测性）
    //
    // 【为什么两个后端都要有，而不是"谁需要谁有"】
    // 因为它是**同一条抽象纪律**：抽象层承诺 BeginEvent/EndEvent 成对，
    // 那么两个后端就该对"没成对"这件事给出同样的反应。
    // 一个后端报错、另一个静默，等于把纪律变成了后端特性。
    uint32_t m_debug_label_depth{0};
};

// 【ToD3D12ResourceState 已经移到 d3d12_translate.hpp】
//
// 它原来声明在这里，代价是每个用到它的 .cpp 都要包含整个命令列表定义
// （d3d12_buffer / d3d12_texture / d3d12_swapchain 全都是）。
// 翻译表是后端共用的，不属于命令列表 —— 给它自己的头文件之后，
// 依赖关系变成"谁需要翻译谁包含"。
//
// 同一个头里还声明过 ResolveD3D12Resource(BufferHandle)，那是死代码
// （零调用点），已一并删除。

}  // namespace Daedalus::RHI
