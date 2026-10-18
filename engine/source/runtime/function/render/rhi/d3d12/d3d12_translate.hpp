#pragma once
//
// D3D12 后端：抽象层枚举 -> D3D12 常量的翻译
//
// 【为什么这个头文件必须独立存在 —— 一次结构修正】
//
// `ToD3D12ResourceState` 原来声明在 `d3d12_command_list.hpp` 里。
// 于是**每一个用到它的 .cpp 都要包含整个命令列表的定义**：
//
//     d3d12_buffer.cpp   实际只需要一张状态翻译表，却拿到 D3D12CommandList
//     d3d12_texture.cpp  同上
//     d3d12_swapchain.cpp  **什么都不用**，纯粹白包含
//
// 而 `d3d12_buffer.cpp` 里还专门写了两行注释解释这个别扭：
//     "ToD3D12ResourceState 声明在命令列表的私有头里（它本是命令列表的
//      辅助函数，但资源状态转换的翻译表按用途分给了它）"
//
// **注释在为结构缺陷道歉，那就是该动结构的信号。**
//
// 翻译表是后端**共用**的东西，不属于任何单个实现文件。给它一个自己的头，
// 依赖关系就变成"谁需要翻译谁包含"，而不是"谁碰巧在同一个目录里"。
//
// 【顺带修掉一处死代码】
// 同一个头里还声明了 `ResolveD3D12Resource(BufferHandle)`，
// 而它从声明那天起就**没有任何调用点** —— 实现里也只是一句
// "M4 实现句柄池之后这里才有真实内容"。句柄池现在是 ResourcePool 了，
// 而解析走的是 `m_buffers.Get(handle)->resource.Get()`，这个自由函数
// 从头到尾都是多余的。已删除。
//
#include "runtime/function/render/rhi/types.hpp"

#include <d3d12.h>

namespace Daedalus::RHI
{

// 抽象层的 ResourceState -> D3D12_RESOURCE_STATES。
//
// 【这张表就是「显式同步」在 D3D12 上的全部落点】
// 在设计文档里它被称为"抽象边界证伪点"的具体形态：同一张表在 D3D12 上是
// 1:1 映射，而在 Vulkan 上要展开成 stage mask + access mask 两组
// （见 vulkan 后端对应的翻译）。**这个不对称是真实存在的**，
// 而它正是"抽象层是否有价值"的一次具体检验：
// 抽象层的 ResourceState 表达的是"这个资源接下来要做什么"，
// 两个后端各自翻译成自己的同步原语。
//
// 逐行读一遍这张表，比看任何同步文档都直观。
D3D12_RESOURCE_STATES ToD3D12ResourceState(ResourceState state);

}  // namespace Daedalus::RHI
