// 纹理采样探针的像素着色器
//
// 【为什么用 Sample 而不是 SampleLevel】
// Sample 会走 mip 选择逻辑（按屏幕导数算 LOD）。我们的纹理只有 1 级 mip，
// 所以无论选到哪一级都是第 0 级 —— 这恰好也顺带验证了
// "mip_levels=1 的纹理不会因为 LOD 计算而采到不存在的数据"。
//
// 【为什么用最近邻采样器（在 C++ 侧设置）】
// 线性过滤会在纹素之间插值，于是"中心像素是什么颜色"取决于
// 采样点落在纹素的哪一侧（±0.5 纹素的偏移），期望值变得不确定。
// 最近邻让采样结果就是某一个纹素的原始值 —— 可以精确断言。
//
// 这不是"为了测试而简化"：采样器过滤模式本来就应该由
// 材质按需要选择，而探针要检验的是"纹理数据与绑定是否正确"，
// 过滤是无关变量，必须控制住。

// 【register 的 space 与编号必须与 C++ 侧完全一致 —— 这是唯一的契约】
//
// 本设计的约定是：**binding 号就是 shader 寄存器号**（在 space N 里）。
//   BindingSetDesc.set = N        ->  register(..., spaceN)
//   BindingDesc.binding = M       ->  register(tM / sM / bM / uM)
//   BindingType                   ->  用哪一类寄存器
//
// 采样器是**独立的寄存器类**（s 寄存器），从 s0 起自己编号。
// 所以 C++ 里 binding = 1 的采样器，在 HLSL 里必须写成 register(s1, space2) ——
// 不能因为"它是这个 set 里唯一的采样器"就写 s0。
//
// 【这个坑报错指向的方向是反的】
// 写成 register(s0, space2) 而 C++ 侧 binding=1 时，驱动报：
//     "Shader sampler descriptor range (BaseShaderRegister=0, ...) is not
//      fully bound in root signature"
// 它说的是"root signature 里没有 s0"——听起来像 root signature 建错了，
// 而实际是**着色器要错了寄存器号**。
//
// 【为什么这个约定值得保留，而不是改成"采样器也从 t 的编号体系里取"】
// 那会让"binding 1 是纹理、binding 2 是采样器"这种写法里，采样器的
// 寄存器号取决于同一 set 里有几个非采样器绑定 —— 于是增删一个纹理
// 就会悄悄改变采样器的寄存器号，而着色器不改就失效。
// **让编号直接对应寄存器，增删绑定互不影响。** 代价是采样器自己一套编号，
// 而那正是 D3D12 与 Vulkan 都采用的形状（VkDescriptorSetLayoutBinding
// 的 binding 号同样是全局编号，不分寄存器类）。
Texture2D    g_texture : register(t0, space2);
SamplerState g_sampler : register(s1, space2);

float4 PSMain(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
    return g_texture.Sample(g_sampler, uv);
}
