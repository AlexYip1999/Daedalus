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

#include <string>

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

// ─────────────────────────────────────────────────────────────────────
// 调试名字的翻译
// ─────────────────────────────────────────────────────────────────────
//
// 【为什么这两个函数放在"翻译"头里】
// 因为它们做的确实是翻译：我们内部到处用的 `const char*` 名字是 **UTF-8**，
// 而 `ID3D12Object::SetName` 要的是 **UTF-16**（LPCWSTR）。
// 这不是"字符串工具"，是一次真实的编码转换，
// 与 ResourceState -> D3D12_RESOURCE_STATES 是同一类事情。
//
// 【它替换掉的写法是有 bug 的，值得记下来】
// 原来的四处都是这么写的：
//     entry.resource->SetName(std::wstring(entry.name.begin(), entry.name.end()).c_str());
// `std::wstring(it, it)` 是**逐字节**把每个 char 提升成一个 wchar_t。
// 对纯 ASCII 名字它碰巧是对的 —— 所以它一直没被发现。
// 一旦对象名里有中文（而我们的注释、文档、报错信息全是中文，
// 调用方给中文名是很自然的事），名字在 PIX / RenderDoc 里就是乱码。
//
// 教训与项目里记过的其他几条同源：**一个只在非 ASCII 输入下才错的
// 转换，会在所有测试里通过**，因为测试的名字都是英文的。
std::wstring WidenDebugName(const char* utf8);

// 【宽字符转回 UTF-8 —— 它存在的唯一理由是让"转换对不对"可以被验证】
//
// 有了它，命名后的核对才能比较**两条独立的路径**：
//     utf8_name --WidenDebugName--> 宽字符 --SetName--> 对象
//       --GetPrivateData--> 读回的宽字符 --NarrowDebugName--> UTF-8
// 首尾两个 UTF-8 必须逐字节相等。
//
// 【为什么不能省掉这一趟，直接比较宽字符】
// 因为那样比较是**自洽的**，而且这正是本项目踩到的一个坑：
// 第一版写的是 `read_back != wide`，而 wide 由 WidenDebugName 算出。
// 如果 WidenDebugName 是错的（比如逐字节提升），SetName 存进去的就是
// 那个错的值，GetPrivateData 读回来的自然还是它 —— 两边相等，检查通过。
// **一个从不离开自己那条转换路径的往返，等于拿一个值和自己比。**
// 实测：把 WidenDebugName 换回逐字节提升，第一版检查的失败计数是 0。
//
// 加上这一趟之后，错的宽字符经系统转换器转回来会变成字节数不同的东西
// （U+00E5 -> 0xC3 0xA5），于是对不上。同一个注入实验的失败计数变成 2。
std::string NarrowDebugName(const std::wstring& wide);

// 【把名字读回来 —— D3D12 独有的能力】
//
// 这是两个后端之间**唯一**一处"命名可以被自动验证"的地方：
// SetName 实际写进的是一个 private data 槽位，而 GetPrivateData 能取出来。
// Vulkan 的 vkSetDebugUtilsObjectNameEXT 没有对应的读回路径，
// 那边只能靠"校验层不报错"来间接说明对象类型传对了。
//
// 所以这个函数的存在是有意的**不对称**：能验证的那一边就验证到底。
//
// 返回读到的名字；读不到（对象为 null、或没有任何名字）返回空串。
std::wstring ReadDebugName(ID3D12Object* object);

}  // namespace Daedalus::RHI
