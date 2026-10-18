// ─────────────────────────────────────────────────────────────────────
// M3 三角形 —— 像素着色器
//
// 直接把插值后的顶点颜色输出。简单到没有可出错的地方 ——
// 这是刻意的：M3 要验证的是管线能不能通，不是着色逻辑。
// ─────────────────────────────────────────────────────────────────────

struct VSOutput
{
    float4 position : SV_Position;
    float3 color    : COLOR0;
};

float4 PSMain(VSOutput input) : SV_Target
{
    return float4(input.color, 1.0f);
}
