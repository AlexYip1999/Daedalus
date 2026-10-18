// ─────────────────────────────────────────────────────────────────────
// M3 三角形 —— 顶点着色器
//
// 【M3 阶段刻意不用任何顶点缓冲、也不绑任何常量缓冲】
//
// 目的：把"能不能出三角形"与"资源/绑定模型对不对"分开验证。
// 如果这个着色器出的三角形是错的，那问题一定在 PSO / viewport /
// 光栅化状态，而不是顶点缓冲布局或描述符绑定。
//
// 这是排查渲染问题的通用策略：**一次只引入一个变量。**
// 顶点缓冲留到 M4，常量缓冲也在 M4（两者都要 Buffer 才能验证）。
//
// 【SV_VertexID 是这里的教学点】
// 它让"三角形的位置从哪来"这个问题消失：Draw(3) 会依次调用
// VS 三次，参数分别是 0 / 1 / 2，着色器据此算出三个角。
// 这也解释了为什么 D3D12 里 IA（输入装配）阶段在没有顶点缓冲时
// 仍然必须调用 IASetPrimitiveTopology —— 拓扑不是顶点缓冲的属性。
// ─────────────────────────────────────────────────────────────────────

struct VSOutput
{
    float4 position : SV_Position;
    float3 color    : COLOR0;
};

VSOutput VSMain(uint vertex_id : SV_VertexID)
{
    // 屏幕空间坐标直接给出，不做任何矩阵变换。
    // D3D 约定：NDC 的 y 轴向上为正，x 轴向右为正。
    const float2 kPositions[3] =
    {
        float2( 0.0f,  0.7f),   // 上中
        float2( 0.7f, -0.7f),   // 右下
        float2(-0.7f, -0.7f),   // 左下
    };

    // 顺时针还是逆时针？取决于 FrontFace 与 CullMode 的设置。
    // 这里的顺序（上 -> 右下 -> 左下）在 NDC 里是**顺时针**。
    // RasterState::front_face 默认 CounterClockwise + CullMode::Back，
    // 所以 M3 要么把 front_face 改成 Clockwise，要么用 CullMode::None。
    // 这是出三角形时最容易白屏的一个点，见 M2/M3 的调试决策树。

    const float3 kColors[3] =
    {
        float3(1.0f, 0.2f, 0.2f),   // 红
        float3(0.2f, 1.0f, 0.2f),   // 绿
        float3(0.2f, 0.2f, 1.0f),   // 蓝
    };

    VSOutput output;
    output.position = float4(kPositions[vertex_id], 0.0f, 1.0f);
    output.color    = kColors[vertex_id];
    return output;
}
