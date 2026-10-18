//
// D3D12 后端：枚举翻译表的实现
//
// 【为什么单独一个 .cpp】
// 见 d3d12_translate.hpp 的说明：翻译表是后端共用的，不属于任何单个
// 实现文件。原来它在 d3d12_command_list.cpp 里，代价是每个用到它的
// 文件都要包含命令列表的定义（连完全不用的 d3d12_swapchain.cpp 也包含）。
//
#include "runtime/function/render/rhi/d3d12/d3d12_translate.hpp"

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// ResourceState -> D3D12_RESOURCE_STATES
//
// 这是整个后端里最需要「想清楚」的一张表，而不是照抄。
// 它同时也是 Vulkan 后端要做同一件事的地方 —— 到那时你会看到
// 这张表在 D3D12 上是 1:1，在 Vulkan 上要展开成 stage + access mask 两组。
// 那个不对称就是设计文档决策 5 说的「抽象边界证伪点」的具体形态。
//
// 【两处值得留意的映射】
//
//   Undefined/Common -> COMMON
//     "未定义"与"通用"在 D3D12 上是同一个状态。抽象层把两者分开是为了
//     Vulkan（那边的 UNDEFINED 有特殊语义：内容丢弃）。这里合并是
//     正确的翻译，不是偷懒。
//
//   ShaderResource -> PIXEL | NON_PIXEL
//     抽象层只有一个"可被着色器读"的概念，而 D3D12 分像素/非像素两类。
//     必须**两个都写**：只写 PIXEL 的话，顶点着色器里采样会读到未定义内容，
//     而且不报错（调试层也只在特定条件下提示）。Vulkan 那边对应的是
//     VK_ACCESS_SHADER_READ_BIT，一个位就够 —— 不对称再次出现。
// ─────────────────────────────────────────────────────────────────────
D3D12_RESOURCE_STATES ToD3D12ResourceState(ResourceState state)
{
    switch (state)
    {
        case ResourceState::Undefined:      return D3D12_RESOURCE_STATE_COMMON;
        case ResourceState::Common:         return D3D12_RESOURCE_STATE_COMMON;
        case ResourceState::VertexBuffer:   return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        case ResourceState::IndexBuffer:    return D3D12_RESOURCE_STATE_INDEX_BUFFER;
        case ResourceState::ConstantBuffer: return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        case ResourceState::ShaderResource: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        case ResourceState::UnorderedAccess:return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case ResourceState::RenderTarget:   return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case ResourceState::DepthWrite:     return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case ResourceState::DepthRead:      return D3D12_RESOURCE_STATE_DEPTH_READ;
        case ResourceState::CopySrc:        return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case ResourceState::CopyDst:        return D3D12_RESOURCE_STATE_COPY_DEST;
        case ResourceState::Present:        return D3D12_RESOURCE_STATE_PRESENT;
    }
    // 【为什么留一个兜底而不是 default: 标签】
    // 不用 `default:` 是为了让"新增了 ResourceState 却没在这里映射"
    // 触发编译器警告（switch 未穷尽）。但函数必须有返回值，
    // 所以循环外这一句是语法必需 —— 它同时也是一个断言：
    // 走到这里就说明上表的 switch 没被穷尽。
    return D3D12_RESOURCE_STATE_COMMON;
}

} // namespace Daedalus::RHI
