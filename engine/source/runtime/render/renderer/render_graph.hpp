#pragma once
//
// renderer/render_graph.hpp —— 线性 RDG-lite 的**纯 CPU 计划器**（P3 / M7a）
//
// 【它是什么，不是什么】
// 蓝图 §4.5 把 `render_graph.*` 列为 M7a 的新文件，标注"纯 CPU，可 headless
// 测"。所以这个类**不知道设备、不知道帧包、不录制命令**：输入是
// "每个 pass 声明了哪些资源、期望什么状态"，加上"这些纹理当前是什么
// 状态"，输出是"这一帧要发哪些屏障、哪个 pass 是死的"。
//
// 明确不做（避免半套机制）：重排 pass、资源别名、瞬态资源、跨 pass
// 依赖图、并行录制。执行顺序**永远是声明的顺序**；拒绝的复杂度都有
// 明确理由 —— 见蓝图 §2.2 的范围围栏。
//
// 【为什么值得单独一个文件】
// 屏障与剔除的判定是纯函数，于是它能在**没有 GPU** 的地方被断言
// （`--contract` 里的 headless 检查），而不是只能靠跑一次场景看画面。
// 这正是"判据先行"在 P3 的落点：M7a 的核心逻辑不依赖驱动。
//
// 【与 UE RDG 的区别】UE 的 RDG 是完整图（重排、剔除、别名、异步）。
// 我们只做线性版：收益的大头（自动屏障 + 死 pass 剔除）不需要图。
// ─────────────────────────────────────────────────────────────────────

#include "runtime/render/rhi/types.hpp"

#include <cstdint>

namespace Daedalus::Renderer
{

class RenderGraph
{
public:
    // 一个 pass 对某个资源的声明。
    struct Resource
    {
        RHI::TextureHandle texture{};
        RHI::ResourceState desired{RHI::ResourceState::Undefined};
        // 写声明。**一个 pass 没有任何写声明 = 死 pass**（线性执行、
        // 无别名、无副作用；跳过它不改变最终图像）。
        bool write{false};
    };

    // "某个纹理当前处于什么状态"的快照。由执行侧从 `GetTextureInfo`
    // 读到 —— 计划器不查设备，只看这份快照。
    struct TextureState
    {
        RHI::TextureHandle texture{};
        RHI::ResourceState state{RHI::ResourceState::Undefined};
    };

    struct Barrier
    {
        RHI::TextureHandle texture{};
        RHI::ResourceState before{RHI::ResourceState::Undefined};
        RHI::ResourceState after{RHI::ResourceState::Undefined};
    };

    static constexpr uint32_t kMaxBarriers = 8;

    struct Plan
    {
        bool culled{false};
        uint32_t barrier_count{0};
        Barrier barriers[kMaxBarriers];
    };

    // ── 【P3 / M7b：链式死输出剔除】───────────────────────────────
    //
    // M7a 只剔除"一个 pass 完全没有写声明"的情况。M7b 处理更常见的一类：
    // **pass 写了东西，但没有任何后续 pass 读它，且它不是外部输出**。
    // 在线性、无别名、无副作用的前提下，这类 pass 的执行结果无人可见，
    // 可以整段跳过。
    //
    // "外部输出"必须显式声明（back buffer 会被 present/回读；交换链的
    // 内容在帧末离开引擎的视野）—— 一条 pass 的资源句柄相同并不自动
    // 意味着它是最终输出。把这一点写成数据，而不是靠"最后一个 pass
    // 就是输出"的约定。
    struct FrameResourceUse
    {
        RHI::TextureHandle texture{};
        uint32_t pass_index{0};
        bool write{false};
        // 仅对 write 有意义：该资源在帧末仍是外部可见输出。
        bool external_output{false};
    };

    // 计算每个 pass 是否是"活的"（其写入要么被后续 pass 读，要么是外部输出）。
    //
    // 纯函数：`pass_count` 与 `uses` 一致；`live_out` 由调用方提供
    // `pass_count` 个 bool。返回 false 表示参数非法（越界等）。
    static bool ComputeLiveness(const FrameResourceUse* uses,
                                uint32_t use_count,
                                uint32_t pass_count,
                                bool* live_out);

    // 纯函数：不做任何 I/O、不碰设备。
    //
    // 【inject_wrong_before】只用于可证伪注入：把第一条屏障的 before
    // 故意写成错误值，验证执行侧"声明错 before 会被后端发现"的链路
    // （`TransitionStats::mismatched_before` 必须 +1）。
    static Plan BuildPlan(const Resource* resources,
                          uint32_t resource_count,
                          const TextureState* states,
                          uint32_t state_count,
                          bool inject_wrong_before = false);
};

}  // namespace Daedalus::Renderer
