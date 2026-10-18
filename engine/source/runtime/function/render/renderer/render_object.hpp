#pragma once
//
// renderer/render_object.hpp —— 一次绘制的完整描述
//
// 【这一层为什么需要它】
// 现在 `--scene` 的主循环里，与"这个场景是什么"有关的只有 6 行，
// 其余 34 行是帧边界、状态转换、附着点描述、pass 边界、回读 ——
// 而那 34 行会在**每个新场景里被重写一遍**。
//
// `Renderer` 要收掉的是那 34 行，而收掉它的方式就是把"画什么"
// 变成一个**数据结构**：调用方只填这个结构体，不再直接碰命令列表。
//
// 【它是纯数据，没有方法，也没有回调】
// 判据来自提案第 1 节：问"两个不同的场景会不会给它不同的值"。
// 会 → 它是 RenderObject 的字段；不会 → 它是 Renderer 的配置。
//
// 每物体常量缓冲的更新**不在这个结构体里**（它是 M6 材质系统的事，
// 现在写进来会把接口钉死在一个还没设计的模型上）。它的过渡方案是
// `Renderer::SetPreRecordCallback()`，见 renderer.hpp 里的说明。
//
// 【这里不许出现后端类型】
// 由 check_rhi_boundary.ps1 的公共层规则机械保证：
// renderer/** 与 rhi/*.hpp 都不得出现 ID3D12* / Vk* 等后端符号。
//
#include "runtime/function/render/rhi/types.hpp"
#include "runtime/function/render/renderer/mesh.hpp"

#include <cstdint>

namespace Daedalus::Renderer
{

struct RenderObject
{
    // ── 几何 ─────────────────────────────────────────────────────
    //
    // 【为什么必须有 mesh，而不是只要两个缓冲句柄】
    // 因为顶点缓冲与索引缓冲必须**一起变**：换一份顶点数据通常意味着
    // stride 或属性变了（见 mesh.hpp 里 Mesh 的说明）。让调用方分别填
    // 两个句柄，就会出现"几何是 A、布局是 B"的组合 —— 而那份说明写的
    // 正是"那正是缺陷 15 的形态"。
    MeshHandle mesh{};

    // 【覆盖索引缓冲：为什么必须有这个口子】
    //
    // `Mesh` 假设 VB 与 IB 成对（一个网格一份几何）。而 `--scene` 的形状
    // 是**一个索引缓冲配 16 个顶点缓冲** —— 16 个物体是同一个立方体，
    // 只是颜色烘进了顶点里，所以索引完全共享。
    //
    // 没有这个口子，scene 要么被迫建 16 份重复的索引数据，
    // 要么就不能用 Renderer —— 两条都不可接受。
    //
    // 填了它就**覆盖** mesh 自己的索引缓冲（mesh 的索引缓冲仍然被合法
    // 创建与销毁，只是本次绘制不用它）。
    //
    // 【它是不是一个应该消失的口子】
    // 有可能。等 `Mesh` 的职责被重新想过之后（"一个网格"到底该不该
    // 同时拥有 VB 与 IB），这个字段可能就多余了。现在留着它，是因为
    // 它是**已有形状的诚实描述**，而不是为了将来预留的钩子。
    RHI::BufferHandle index_buffer_override{};

    // ── 管线 ─────────────────────────────────────────────────────
    RHI::PipelineHandle pipeline{};
    // 与 pipeline 配套的布局。两者都填，因为它们由调用方创建、
    // Renderer 无从推导（PSO 与 PipelineLayout 在本引擎里是两个独立对象）。
    RHI::PipelineLayoutHandle layout{};

    // ── 绑定 ─────────────────────────────────────────────────────
    // set 0：每物体常量。与 rhi/descriptors.hpp 的 BindingSetSlot::kFrame 对应。
    RHI::BindGroupHandle bind_group{};

    // ── 绘制范围 ─────────────────────────────────────────────────
    //
    // 【为什么必填，而不是"0 表示用 mesh 的"】
    // 两个原因：
    //   1. 与 `Mesh` 一致。`MeshDesc::index_count` 就是必填的
    //      （mesh.cpp 会因为 0 直接拒绝创建），所以 mesh 这边永远有真值,
    //      "用 mesh 的"这个默认值永远会生效 —— 也就是永远没人注意到自己忘了填。
    //   2. 默认值是本项目反复踩到的一个形态：**让"忘记填"零症状**。
    //      漏填的代码照常编译、照常运行、画得也对，直到某天要用它画
    //      mesh 的一部分，才画多了。
    //
    // 显式填 `GetMesh(handle)->index_count` 只是一个字段读取，
    // 换来的是"这个值是谁定的"在代码里看得见。
    uint32_t index_count{0};
    uint32_t first_index{0};

    // ── 排序 ─────────────────────────────────────────────────────
    //
    // 【第 1 步不读这个字段】
    // 排序是第 2 步的内容，而且它的验证依赖第 4 步（材质）——
    // 现在 `--scene` 的 16 个物体共用 1 个 PSO，切 0 次，
    // `pipeline_switches` 恒为 0，任何排序断言都恒真。
    //
    // 字段先放在这里，是为了让第 2 步加排序时**不改调用方**。
    uint32_t sort_key{0};

    // 只用于诊断输出。不参与任何逻辑判断。
    const char* debug_name{nullptr};
};

}  // namespace Daedalus::Renderer
