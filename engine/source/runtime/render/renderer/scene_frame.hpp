#pragma once
//
// renderer/scene_frame.hpp —— C++ 与 HLSL 之间的**结构体契约**
//
// 【它现在只做一件事】定义 `FrameConstants`，并把它的大小钉死。
//
// 数学（`Mat4` 与那几个 Make*）已经搬去同目录的 `math.hpp` ——
// 那份是渲染层**唯一**的矩阵实现，相机、场景、cube 探针都从那里取。
// 本文件只 include 它，不再自己定义任何矩阵运算。
//
// 【为什么这个结构体值得单独一个文件】
// 因为它不是"渲染器的一部分"，而是**一份跨语言契约**：
// `engine/shader/hlsl/common.hlsli` 里有一份逐字段对应的定义，
// 两边的布局必须逐字节一致。把它和数学混在一起，会让人以为
// 改一下字段顺序只是"本地重构"—— 而它会让着色器读到垃圾。
//
// 它在 2026-09 之前**同时**装着数学与这个结构体：那时"场景帧"这个名字
// 还算贴切（只有场景在用）。相机出现之后不贴切了 —— 相机不属于"场景帧"，
// 却需要同一份数学。于是数学搬去 `math.hpp`，本文件只剩下契约。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/render/renderer/math.hpp"

#include <cstdint>

namespace Daedalus::Renderer
{

// ─────────────────────────────────────────────────────────────────────
// 每帧全局数据（set 0 / space0）—— 与 HLSL 的 `FrameConstants` 逐字段对应
//
// 【2026-09：`view` 与 `proj` 两个字段被删掉了，而 `view` 的名字是错的】
//
// 原来这里是 `{ view, proj, view_proj, camera_position, time_seconds }`
// （208 字节），而 `view` 装的**不是视图矩阵，是每个物体自己的世界矩阵**——
// 着色器侧是 `mul(float4(position,1), g_frame.view)`。
//
// 于是 set 0 里混着"每帧"和"每物体"两种数据。那在只有一个着色器、
// 一种物体的阶段看不出问题，而**它正好挡住了材质**：材质要占 set 2，
// 而每物体的数据没有地方去。
//
// 现在世界矩阵走 push constant（见下面的 `DrawConstants`），set 0 真的
// 只剩每帧的东西。**那个错名字是随这次搬迁自己消失的** —— 不需要改
// common.hlsli 里的一个字段名，只需要把那块数据挪走。
// ─────────────────────────────────────────────────────────────────────
struct FrameConstants
{
    Mat4 view_proj;
    float camera_position[3];
    float time_seconds;
};

// 一个 float4x4 + 一个 float4（camera_position 的 12 字节与 time_seconds
// 共用 16 字节槽位）= 80
static_assert(sizeof(FrameConstants) == 80, "FrameConstants 的布局必须与 HLSL 侧一致（64 + 16）");

// ─────────────────────────────────────────────────────────────────────
// 每 draw 数据（走 push constant / root constants）—— 与 HLSL 的
// `DrawConstants` 逐字段对应
//
// 【为什么世界矩阵在这里而不是在 FrameConstants 里】
// 因为它**每个物体都不同**。放"每帧"那一组会让那一组不再是每帧的，
// 于是材质没有地方放自己的数据。见上面那段。
//
// 【`material_index` 现在恒为 0】它是给 bindless 数组（set 3）留的索引 ——
// 到那时一个物体的材质参数从一个大数组里按索引取，而不是各自一个
// bind group。现在留字段不留机制：push constant 的大小是硬上限
// （Vulkan 至少 128 字节、D3D12 受 64 DWORD 限制），而 80 字节里
// 那 4 字节不占别的东西。
//
// `padding[3]` 是**显式补齐到 16 字节边界**：HLSL 侧 `uint3 _padding`
// 也是这么写的。跨语言结构体凡是需要补齐的地方都该两边写出来，
// 而不是指望两边各自的对齐规则碰巧一致。
// ─────────────────────────────────────────────────────────────────────
struct DrawConstants
{
    Mat4 world;
    uint32_t material_index;
    uint32_t padding[3];
};

static_assert(sizeof(DrawConstants) == 80, "DrawConstants 的布局必须与 HLSL 侧一致（64 + 16）");

// ─────────────────────────────────────────────────────────────────────
// 每材质数据（set 2 / space2）—— 与 HLSL 的 `MaterialConstants` 逐字段对应
//
// 【为什么是 32 字节而不是 16】HLSL 的常量缓冲按 float4 打包，
// 一个 `float3 tint` 后面跟标量时，标量会落到**下一个** 16 字节槽位。
// 所以要么显式补齐，要么让结构天然对齐 —— 这里用后者：
// 一个 `float4 tint` + 一个 `float4 _reserved`。
//
// 【`_reserved` 是有意留的】它是后面高光/粗糙度/自发光的落点。
// 留一个**没人读**的槽位在这里是安全的（不像留着没人读的**字段**
// 那样危险），因为它不改变任何已有字段的偏移。反过来说：
// 如果哪天真要用它，`sizeof` 不变，所以两边的布局**不会**因为这次
// 改动而失配 —— 这正是不做成 `float3 + padding` 的理由。
//
// 【恒等材质是 (1,1,1,1)】tint 是乘上去的，所以恒等材质在 `cube_tint`
// 着色器下的输出与 `cube.frag.hlsl` 逐位相同。这让"接入材质常量前后，
// 那一半物体的像素必须不变"成为一条有鉴别力的断言。
// ─────────────────────────────────────────────────────────────────────
struct MaterialConstants
{
    float tint[4];
    float reserved[4];
};

static_assert(sizeof(MaterialConstants) == 32,
              "MaterialConstants 的布局必须与 HLSL 侧一致（两个 float4）");

}  // namespace Daedalus::Renderer
