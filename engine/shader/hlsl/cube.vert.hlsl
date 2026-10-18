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

// set 0 / binding 1 —— 对应 RHI 侧的 BindingSetSlot::kFrame。
// 这个约定写死在 common.hlsli 的注释里，C++ 与 HLSL 两侧必须一致：
// 不一致的症状是"着色器能编译、PSO 能创建、但读到的矩阵全是 0"，
// 而调试层不会报错，因为从 API 角度看一切合法。
//
// 【为什么是 b1，不是 b0 —— 这是 D3D12 的一条硬约束】
// 因为 push constant（D3D12 的 root constants）**没有 register space**，
// 而本后端的根签名把它的 `ShaderRegister` 写死为 0（见
// d3d12_pipeline.cpp 里 `param.Constants.ShaderRegister = 0`）。
// 于是 root constants 占住了**扁平的 b0**，`cbuffer ... : register(b0, space0)`
// 会和它重叠 —— 症状不是画面不对，而是 `CreatePipelineLayout` 直接失败：
//
//     [RHI][D3D12] CreatePipelineLayout: serialize failed (hr=0x80070057)
//
// （E_INVALIDARG。2026-09 搬世界矩阵到 push constant 时实测撞到的。）
// 所以常量缓冲让到 b1：binding 号就是 shader 寄存器号，这是本设计的约定。
cbuffer FrameCB : register(b1, space0)
{
    FrameConstants g_frame;
};

// 世界矩阵：**每个物体不同，所以走 push constant**。
//
// 【为什么它在 2026-09 从 FrameCB 里搬了出来】
// 它原来占着 `g_frame.view` —— 那个名字是错的（它从来不是视图矩阵），
// 而更要紧的是它把"每物体"的数据塞进了"每帧"的 set 0。
// 材质系统需要 set 2，而每物体的数据必须有地方去；push constant 正是
// 设计里给它留的位置（common.hlsli 的约定表里写着"每 draw 变化的小数据"）。
//
// 【push constant 在两种 API 上的写法】
//   D3D12 ：root constants，声明在根签名的 b 寄存器上
//   Vulkan：push constant block
// `[[vk::push_constant]]` 是 vk 专有属性，编 DXIL 时被忽略（那边由根签名
// 决定）。这正是 triangle.vert.hlsl 已经在用的手法。
[[vk::push_constant]] ConstantBuffer<DrawConstants> g_push : register(b0);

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
    // 世界矩阵来自 push constant（每物体），视图投影来自 set 0（每帧）。
    //
    // 【两次 mul 的顺序与 2026-09 之前**完全一致】**：当时是
    //     world_pos = mul(float4(input.position,1), g_frame.view)
    //     output.position = mul(world_pos, g_frame.view_proj)
    // 现在只是把第一个 `g_frame.view` 换成了 `g_push.world` —— 表达式形式
    // 与乘法次序都没动。这是"搬走之后像素逐字节不变"唯一的依据。
    const float4 world_pos = mul(float4(input.position, 1.0f), g_push.world);
    output.position = mul(world_pos, g_frame.view_proj);
    output.color    = input.color;
    return output;
}
