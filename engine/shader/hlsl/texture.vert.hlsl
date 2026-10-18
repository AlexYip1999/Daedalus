// 纹理采样探针的顶点着色器
//
// 【它的全部工作就是铺一张覆盖全屏的四边形，并把 UV 原样传给像素着色器】
//
// 为什么用全屏四边形而不是立方体：立方体有透视投影、面朝向、深度，
// 那些都会让"某个像素应该是什么颜色"变得难以精确断言。
// 全屏四边形让"屏幕坐标 -> UV"是一个恒等映射，于是
// "纹理中心是什么颜色"与"屏幕中心是什么颜色"可以直接对应 ——
// 这正是检验纹理上传与 SRV 绑定所需要的、最少干扰的场景。
//
// 【坐标系提醒】
// D3D12 的纹理坐标原点 (0,0) 在**左上角**，而 NDC 的 y 轴向上。
// 所以 position.y = +1（屏幕顶部）要配 uv.y = 0（纹理顶部）。
// 写反了的症状是"纹理上下颠倒"—— 那是一个很容易被当成
// "图片本身有问题"而忽略的错误，所以这里显式写出来。
//
// 【顶点数据在 C++ 侧生成，不在这里硬编码】
// 目的是让同一份 UV 也能被 C++ 用来计算期望值。

struct VSInput
{
    float3 position : POSITION;
    float2 uv       : TEXCOORD0;
};

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
};

VSOutput VSMain(VSInput input)
{
    VSOutput output;
    output.position = float4(input.position, 1.0f);
    output.uv       = input.uv;
    return output;
}
