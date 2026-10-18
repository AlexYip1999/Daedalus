#pragma once
//
// CommandList —— 命令录制接口
//
// 【本文件最重要的性质：它没有 Create* / Destroy*】
//
// 这不是省略，是刻意的类型系统约束。UE 里「资源只能在 RenderThread 创建」
// 不是洁癖，而是「先记录、后翻译」模型的直接后果：
// 凡是既有返回值、又直接触碰驱动对象表的操作，都无法被表达成一个命令结构体。
// UE 的解法是开一个 FRHICommandListImmediate 逃生舱，并在文档里警告它
// 会让 pass 无法并行执行。
//
// 我们换一条路：让这类操作在类型上就不可能出现在录制路径里。
// 创建只在 Device 上，销毁走 Device 的退役队列。
//
// 另外，这里只有一个 CommandList 类型，没有 immediate / deferred 二分 —— 见设计文档决策 3。
//
#include "runtime/function/render/rhi/types.hpp"
#include "runtime/function/render/rhi/descriptors.hpp"
#include "runtime/function/render/rhi/readback.hpp"

namespace Daedalus::RHI
{

class CommandList
{
public:
    virtual ~CommandList() = default;

    // ── 录制边界 ────────────────────────────────────────────────
    // 资源状态转换必须在 Begin 之后、End 之前，且必须显式给出 before 状态。
    // before 是「调用者认为自己上次把它留在什么状态」，后端会据此断言校验
    // （Debug 下建议开启状态跟踪，这是早期发现同步错误最有效的手段）。
    virtual void Begin() = 0;
    virtual void End() = 0;

    // ── 屏障（显式，粒度 = 整个资源）────────────────────────────
    virtual void Transition(TextureHandle texture, ResourceState before, ResourceState after) = 0;
    virtual void Transition(BufferHandle buffer, ResourceState before, ResourceState after) = 0;

    // ── 绑定 ────────────────────────────────────────────────────
    // 顺序无关：layout 与 pipeline 是独立对象。
    // 换 PSO 不需要重设 layout，已绑定的 set 0/1/2 也保持有效。
    virtual void SetPipelineLayout(PipelineLayoutHandle layout) = 0;
    virtual void SetPipeline(PipelineHandle pipeline) = 0;
    virtual void SetBindGroup(uint32_t set, BindGroupHandle group) = 0;

    // push constant / root constant：放每 draw 变化的小数据（世界矩阵、材质索引）
    virtual void SetPushConstants(const void* data, uint32_t size) = 0;

    // ── 输入装配 ────────────────────────────────────────────────
    virtual void SetVertexBuffer(uint32_t slot, BufferHandle buffer, uint64_t offset = 0) = 0;
    virtual void SetIndexBuffer(BufferHandle buffer, uint64_t offset = 0, bool index32 = true) = 0;

    // ── 绘制 ────────────────────────────────────────────────────
    virtual void Draw(uint32_t vertex_count, uint32_t first_vertex = 0) = 0;
    virtual void
    DrawIndexed(uint32_t index_count, uint32_t first_index = 0, int32_t base_vertex = 0) = 0;

    // ── 渲染目标 ────────────────────────────────────────────────
    // 不引入 Framebuffer 对象：直接描述目标集合。
    // 理由：D3D12 没有 framebuffer 概念（用 RTV/DSV 句柄直接设置），
    // Vulkan 有。让抽象层站在 D3D12 这一侧，Vulkan 后端内部自己做动态渲染
    // （VK_KHR_dynamic_rendering）就不需要 framebuffer 对象了。
    //
    // 【本结构同时承担 render pass 的语义 —— 这是刻意的】
    //
    // 调用 SetRenderTargets 等价于"开始一个 pass"：附着点集合与它们的
    // load/store 语义在这里一次性确定。这不是把 D3D12 的写法硬套过来，
    // 而是因为 **Vulkan 只能在 pass 开始时决定 loadOp**，所以"设置目标"
    // 与"开始 pass"必须是同一个时刻。
    //
    // 这个结构曾经只有 color/depth 两个字段，于是"清屏"只能靠另外的
    // ClearRenderTarget 调用。那种形状在 D3D12 上没问题，在 Vulkan 上
    // 无法表达 —— 见 types.hpp 里 LoadOp 的说明。
    struct RenderTargets
    {
        TextureHandle color[8]{};
        uint32_t color_count{0};
        TextureHandle depth{};
        bool has_depth{false};

        // 每个附着点自己的加载语义与清屏值。
        // 只在下标 < color_count（或 depth 附着点）时有意义。
        LoadOp color_load[8]{LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load,
                             LoadOp::Load};
        float color_clear[8][4]{};
        StoreOp color_store[8]{StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store,
                               StoreOp::Store};

        LoadOp depth_load{LoadOp::Load};
        StoreOp depth_store{StoreOp::Store};
        // 深度值 + 模板值。D32_FLOAT 只有深度分量，stencil 被忽略。
        float depth_clear_value{1.0f};
        uint8_t stencil_clear_value{0};

        // 便捷设置：把第 i 个颜色目标设为"开始时清成 rgba"。
        // 写起来比逐个填三个数组清楚得多，也避免了"改了 load 忘了 clear 值"
        // 这类半成品状态（那会产生一个清成黑色的 pass，且不报错）。
        void SetColorClear(uint32_t i, float r, float g, float b, float a)
        {
            if (i >= 8)
            {
                return;
            }
            color_load[i] = LoadOp::Clear;
            color_clear[i][0] = r;
            color_clear[i][1] = g;
            color_clear[i][2] = b;
            color_clear[i][3] = a;
        }
        void SetDepthClear(float value = 1.0f, uint8_t stencil = 0)
        {
            depth_load = LoadOp::Clear;
            depth_clear_value = value;
            stencil_clear_value = stencil;
        }
    };

    virtual void SetRenderTargets(const RenderTargets& targets) = 0;

    // 显式结束当前 pass。
    //
    // 【为什么需要它，而不是自动隐式结束】
    // 隐式结束的时机只能是"下一次 SetRenderTargets"或"End()" —— 那意味着
    // 拷贝、清屏这类**不能出现在 pass 里**的操作会在错误的时刻插进来，
    // 或者更糟：它们被允许插进来，于是 Vulkan 后端做不到。
    // 让调用者显式写出边界，是把 Vulkan 的约束提前到接口层，而不是
    // 等到写后端时才发现。
    //
    // 重复调用是安全的（幂等）；没开始 pass 就调用不报错。
    virtual void EndRenderPass() = 0;

    // 整资源清屏：**只能在 pass 之外调用**。
    //
    // 与 RenderTargets::color_load = LoadOp::Clear 的区别（这个区别很重要）：
    //   * LoadOp::Clear 是"pass 开始时把这个附着点清掉"，值固定在描述里，
    //     两个后端都用它自己的快速路径，是最常见的做法。
    //   * ClearRenderTarget 是"独立的一条清屏命令"，作用于整张纹理，
    //     与 pass 无关。Vulkan 上它只能作为 pass **之前**的一个独立动作
    //     （vkCmdClearColorImage 需要 GENERAL/TRANSFER_DST 布局），
    //     所以它绝不可能出现在 pass 内部。
    //
    // 在 pass 内部调用它会被明确报错 —— 不是我们不肯实现，而是
    // Vulkan 表达不了，与其将来炸在别处，不如现在就说清楚。
    virtual void ClearRenderTarget(TextureHandle color, const float rgba[4]) = 0;
    virtual void ClearDepth(TextureHandle depth, float value = 1.0f, uint8_t stencil = 0) = 0;

    // ── 拷贝 ────────────────────────────────────────────────────
    struct BufferCopy
    {
        uint64_t src_offset;
        uint64_t dst_offset;
        uint64_t size;
    };
    virtual void CopyBuffer(BufferHandle dst, BufferHandle src, const BufferCopy& region) = 0;

    virtual void CopyTextureToBuffer(const TextureCopy& region) = 0;

    // 【注意：查询所需大小的方法**不在这里**】
    //
    // 它曾经被声明在 CommandList 上，那是错的 —— 它是一次纯查询：
    // 不录制任何东西、不依赖命令列表状态。放在这里会迫使调用方
    // 在 `BeginFrame` 之前就调 `GetCommandList()` 来问尺寸，而那个调用
    // 会创建命令列表并把它关联到分配器，随后 `BeginFrame` 重置分配器
    // 就失败了（症状是 `CommandAllocator::Reset failed`，
    // 而且看起来和"查询尺寸"毫无关系）。
    //
    // 现在它在 Device 上：见 device.hpp 的 QueryTextureCopyRequirements。
    // 这是一条通用规则：**属于帧生命周期的东西才放在 CommandList 上。**

    // ── 禁止出现在这里的东西（写下来当作检查清单）────────────────
    //   CreateBuffer / CreateTexture / CreatePipeline / CreateBindGroup ...
    //   Destroy* / Map / Unmap / Present / WaitForFence
    // 前两类属于 Device；Present 与 fence 等待属于 Device::EndFrame 的内部实现。
    //
    // 【Map/Unmap 为什么不在 CommandList 上 —— 这是一次修正】
    // 它们曾经被我声明在这里，理由是"回读需要一个入口"。
    // 编译期就发现那是错的：映射是 **Device 层面**的事，与命令录制无关
    // （录制期不能映射 GPU 还在写的资源）。现在放在 device.hpp 里。
    // 那次修正还顺带发现：放在这里会让 Device 必须包含 CommandList 的头文件，
    // 而依赖方向本来应该是反过来的。

    // ── 调试 ────────────────────────────────────────────────────
    // 对应 D3D12 的 BeginEvent / 调试层的 PIX marker
    virtual void BeginEvent(const char* name) = 0;
    virtual void EndEvent() = 0;

    // 当前是否处于录制中。默认返回 false，后端可以在有状态可查时覆盖它。
    // 这不是「抽象泄漏」：它对所有后端都有意义，且用于 Device::EndFrame
    // 检测「上层忘记调用 End()」这类错误。
    virtual bool IsRecording() const
    {
        return false;
    }
};

}  // namespace Daedalus::RHI
