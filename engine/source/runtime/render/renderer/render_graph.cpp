#include "runtime/render/renderer/render_graph.hpp"

#include <cstdio>

namespace Daedalus::Renderer
{
namespace
{
// 【P3 / M7a 的可证伪注入】把第一条屏障的 before 故意写错。
// 打开后，RHI 的 `TransitionStats::mismatched_before` 必须 +1，
// 场景的 RDG 断言（mismatched==0）必须失败。默认关闭。
constexpr bool kInjectWrongBarrierBefore = false;
}  // namespace

RenderGraph::Plan RenderGraph::BuildPlan(const Resource* resources,
                                         uint32_t resource_count,
                                         const TextureState* states,
                                         uint32_t state_count,
                                         bool inject_wrong_before)
{
    Plan plan;

    // ── ① 死 pass 剔除：没有任何写声明 ────────────────────────────
    //
    // resource_count == 0 时**不剔除**：那表示调用方没有用声明式接口
    // （旧路径），把它当成"没有信息"而不是"没有写"。
    if (resource_count > 0)
    {
        bool has_write = false;
        for (uint32_t i = 0; i < resource_count; ++i)
        {
            has_write = has_write || resources[i].write;
        }
        if (!has_write)
        {
            plan.culled = true;
            return plan;
        }
    }

    // ── ② 自动屏障：current -> desired，current 来自快照 ───────────
    for (uint32_t i = 0; i < resource_count && plan.barrier_count < kMaxBarriers; ++i)
    {
        const Resource& resource = resources[i];
        if (!resource.texture.IsValid())
        {
            continue;
        }

        RHI::ResourceState current = RHI::ResourceState::Undefined;
        for (uint32_t s = 0; s < state_count; ++s)
        {
            if (states[s].texture == resource.texture)
            {
                current = states[s].state;
                break;
            }
        }

        if (current == resource.desired)
        {
            continue;  // 已经在目标状态：不发屏障
        }

        Barrier& barrier = plan.barriers[plan.barrier_count++];
        barrier.texture = resource.texture;
        barrier.before = current;
        barrier.after = resource.desired;
    }

    if ((kInjectWrongBarrierBefore || inject_wrong_before) && plan.barrier_count > 0)
    {
        // 注入：before 写成"当前状态之外"的另一个合法状态。执行侧会
        // 用这个错误 before 调 Transition，后端的自检会记账。
        plan.barriers[0].before = (plan.barriers[0].before == RHI::ResourceState::Present)
                                      ? RHI::ResourceState::RenderTarget
                                      : RHI::ResourceState::Present;
        std::fprintf(stderr,
                     "[render-graph] INJECTED WRONG BEFORE (falsifiability hook, not a real "
                     "defect): first barrier claims before=%s\n",
                     RHI::ToString(plan.barriers[0].before));
    }

    return plan;
}

bool RenderGraph::ComputeLiveness(const FrameResourceUse* uses,
                                  uint32_t use_count,
                                  uint32_t pass_count,
                                  bool* live_out)
{
    if (live_out == nullptr || (use_count > 0 && uses == nullptr))
    {
        return false;
    }

    // ① 初始：外部输出的写者直接是活的。
    for (uint32_t p = 0; p < pass_count; ++p)
    {
        live_out[p] = false;
    }
    for (uint32_t u = 0; u < use_count; ++u)
    {
        const FrameResourceUse& use = uses[u];
        if (use.write && use.external_output)
        {
            if (use.pass_index >= pass_count)
            {
                return false;
            }
            live_out[use.pass_index] = true;
        }
    }

    // ② 倒序传播：一个写者的资源若被**后面**任何读操作读取，写者就是活的。
    //    线性执行、无别名 ⇒ 一遍扫描就够了（不需要图/不动点迭代）。
    for (uint32_t u = 0; u < use_count; ++u)
    {
        const FrameResourceUse& read_use = uses[u];
        if (read_use.write || read_use.pass_index >= pass_count)
        {
            continue;
        }
        for (uint32_t w = 0; w < use_count; ++w)
        {
            const FrameResourceUse& write_use = uses[w];
            if (!write_use.write || write_use.texture != read_use.texture)
            {
                continue;
            }
            if (write_use.pass_index < read_use.pass_index && write_use.pass_index < pass_count)
            {
                live_out[write_use.pass_index] = true;
            }
        }
    }

    return true;
}

}  // namespace Daedalus::Renderer
