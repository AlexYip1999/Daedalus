// ─────────────────────────────────────────────────────────────────────
// M4 立方体 —— 顶点着色器
//
// 【它和 M3 的 triangle.vert.hlsl 的关键差别】
//   M3：顶点位置从 SV_VertexID 算出来，不读任何资源       -> 管线验证
//   M4：读**顶点缓冲**（输入布局 location 0/1）+ 读**常量缓冲**（set 0）
//
// 这一次才真正行使了"绑定模型"：set 0 那套
// （BindingSetDesc -> register space -> descriptor table）从写了代码
// 变成跑过一遍。
//
// 【M4 刻意不用 push constant（root constants）】
// 试过用 `cbuffer DrawCB : register(b0) { float4x4 g_world; }` 表达
// push constant，dxc 直接报错：
//     error : resource DrawCB at register 0 overlaps with resource FrameCB
//             at register 0, space 0
//
// 原因很有教学价值：D3D12 的 root constants 走的是 **32 位常量**
// （用 SetGraphicsRoot32BitConstants 写，寄存器类型是 b 中的 32 位槽位），
// 而 `cbuffer` 声明的是**常量缓冲视图**。两者都占 b 寄存器编号，
// 所以会重叠。
//
// 也就是说：抽象层里 PushConstantRange 与 BindingSetDesc 看起来都是
// "传常量"，到了 D3D12 上是两套完全不同的机制。**这个不对称必须知道**，
// 否则接口设计会想当然。
//
// M4 的验证点是"顶点缓冲 + set 0 描述符表"，把 push constant 混进来
// 会让"错在哪"变得不明确。所以世界矩阵也放进常量缓冲 ——
// 一次只引入一个变量。
// ─────────────────────────────────────────────────────────────────────

#include "common.hlsli"

// set 0 / binding 0 —— 对应 RHI 侧的 BindingSetSlot::kFrame。
// 这个约定写死在 common.hlsli 的注释里，C++ 与 HLSL 两侧必须一致：
// 不一致的症状是"着色器能编译、PSO 能创建、但读到的矩阵全是 0"，
// 而调试层不会报错，因为从 API 角度看一切合法。
cbuffer FrameCB : register(b0, space0)
{
    FrameConstants g_frame;
};

struct VSInput
{
    float3 position : POSITION;    // location 0, R32G32B32_FLOAT
    float3 color    : COLOR0;      // location 1, R32G32B32_FLOAT
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 color    : COLOR0;
};

VSOutput VSMain(VSInput input)
{
    VSOutput output;
    // 世界矩阵与视图投影都来自 set 0 的常量缓冲。
    // 立方体本身顶点是单位立方体，所以世界矩阵只做缩放。
    const float4 world_pos = mul(float4(input.position, 1.0f), g_frame.view);
    output.position = mul(world_pos, g_frame.view_proj);
    output.color    = input.color;
    return output;
}
