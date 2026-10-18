// ─────────────────────────────────────────────────────────────────────
// Daedalus 着色器公共约定
//
// 【寄存器空间（register space）约定 —— 这是 C++ 与 HLSL 之间唯一的契约】
//
// 它必须与 RHI 侧的 set 分区表严格一致（见 docs/rendering-pipeline-design.md 决策 4
// 与 rhi/descriptors.hpp 的 BindingSetSlot）：
//
//   space0  <-  set 0  每帧全局  相机矩阵、时间、光照
//   space1  <-  set 1  每 pass    pass 专属常量
//   space2  <-  set 2  每材质    材质常量、纹理、采样器
//   space3  <-  set 3  bindless  无界描述符数组（caps.bindless 为真时启用）
//
// 【为什么这个约定要写在这里而不是靠记忆】
// D3D12 的 root signature 是扁平的：它只有 register + register space，
// 没有"set"这个概念。抽象层的 set 是被我们映射到 space 上的。
// 一旦 C++ 侧改了分区而 HLSL 没跟着改，症状是"着色器能编译、PSO 能创建、
// 但运行时读到的常量全是垃圾"——调试层不会报错，因为从 API 角度看一切合法。
// 所以：**改分区必须同时改这里和 BindingSetSlot**。
//
// 【另一种契约形式：push constant / root constant】
// 每 draw 变化的小数据（世界矩阵、材质索引）走 root constants，
// 对应 HLSL 里的 register(bN) —— 注意是 b 而不是 space，root constants
// 不占 space 槽位。见 PushConstantRange。
// ─────────────────────────────────────────────────────────────────────

#ifndef Daedalus_SHADER_COMMON_HLSLI
#define Daedalus_SHADER_COMMON_HLSLI

// 每帧全局数据（set 0 / space0）
//
// 【布局必须与 C++ 侧逐字节一致】
// 对应的 C++ 结构在 probe_common.hpp 里，并且有一句 static_assert
// 钉住大小（208 = 3 个 float4x4 + 一个 float4）。
//
// 【为什么没有补充 padding】
// `float3 camera_position; float time_seconds;` 恰好占满 16 字节
// （float3 按 16 对齐，后 4 字节正好放 float）。曾经在 C++ 侧多加过
// 12 字节 padding，结果 time_seconds 的偏移错位，而它**之前**的矩阵
// 仍然正确 —— 症状是"大部分正常、时间不对"，属于最难查的一类。
struct FrameConstants
{
    float4x4 view;
    float4x4 proj;
    float4x4 view_proj;
    float3   camera_position;
    float    time_seconds;
};

// 每 pass 数据（set 1 / space1）
struct PassConstants
{
    float4x4 view_proj;
    float4   viewport_size;
};

// 每 draw 数据（走 root constants / push constants，每 draw 变化）
struct DrawConstants
{
    float4x4 world;
    uint     material_index;
    uint3    _padding;   // 显式补齐到 16 字节边界，避免 C++/HLSL 布局不一致
};

// 顶点输入约定：与 C++ 侧 VertexLayout 的 location 一一对应
struct VertexPositionColor
{
    float3 position : POSITION;   // location 0
    float3 color    : COLOR0;     // location 1
};

// 从世界矩阵提取法线的辅助（后续章节用）
float3x3 ToNormalMatrix(float4x4 world)
{
    return (float3x3)world;
}

#endif // Daedalus_SHADER_COMMON_HLSLI
