// ─────────────────────────────────────────────────────────────────────
// R4c 立方体 —— 用**材质常量**着色的像素着色器
//
// 【它为什么存在：两件事必须被证伪，而它们都验不出来】
//
// 1. **PSO 真的换了吗** —— 顶点色着色器没有输入参数，两个材质用同一条
//    着色器时，"切了 PSO"与"没切 PSO"画出的东西**完全一样**。
//    于是切换逻辑写错了也看不出来。
//
// 2. **set 2 真的重绑了吗** —— 这是 R4c 最可能的真实 bug。漏掉重绑时，
//    第二个材质会**拿着第一个材质的参数**绘制：不报错、不崩，
//    只是画面用了别人的数据。
//
// 所以这里从 set 2 读一个颜色乘上去。两个材质给不同的 tint，
// 那么"set 2 有没有重绑"就直接体现在像素上 —— 可以断言，也可以注入。
//
// 【与 cube.frag.hlsl 的关系】
// 顶点着色器**共用** cube.vert.hlsl（同一个 VSMain、同一个 VSOutput）。
// 换的只有像素着色器 —— 一个 PSO 由两者共同决定，
// 所以"同 layout、同 VS、不同 PS"就是一个真实的材质差异，
// 而它恰好只需要多一份 40 行的文件。
// ─────────────────────────────────────────────────────────────────────

#include "common.hlsli"

// 每材质参数（set 2 / space2）。**register 与 space 的约定见 common.hlsli。**
ConstantBuffer<MaterialConstants> g_material : register(b0, space2);

struct VSOutput
{
    float4 position : SV_Position;
    float3 color    : COLOR0;
};

float4 PSMain(VSOutput input) : SV_Target
{
    // 与 C++ 侧 `MaterialConstants::tint` 逐字节对应。
    // 恒等材质是 (1,1,1,1)，乘上去不改变画面 —— 所以下面那条
    // "接入 tint 材质前后，另一半物体的像素不变"的断言才有鉴别力。
    return float4(input.color * g_material.tint.rgb, 1.0f);
}
