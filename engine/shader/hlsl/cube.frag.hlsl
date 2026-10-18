// ─────────────────────────────────────────────────────────────────────
// M4 立方体 —— 像素着色器
//
// 顶点色直接输出。M4 的验证点是"顶点与常量缓冲读对了没有"，
// 所以着色逻辑保持最简 —— 光照、纹理都留到 M6。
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
