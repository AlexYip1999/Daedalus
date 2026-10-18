#pragma once
//
// Vulkan 后端：抽象层枚举 -> Vulkan 常量的翻译
//
// 【为什么这个头文件必须存在 —— 与 D3D12 侧那次修正同一个理由】
//
// 第一版把 StateMapping 与 ToVkState 放在 vulkan_swapchain.cpp 的
// 匿名 namespace 里。于是 vulkan_command_list.cpp 也需要它时，
// 只能"再声明一次"—— 而那样两份声明会各自演化，
// 最后得到"交换链按一种方式转 layout、命令列表按另一种方式转"，
// 表现为随机的布局不匹配错误。
//
// 这与 d3d12_translate.hpp 的由来完全一样：
// **翻译表是后端共用的东西，不属于任何单个实现文件。**
// 给它一个自己的头，依赖关系就变成"谁需要翻译谁包含"。
//
#include "runtime/function/render/rhi/types.hpp"

#include <vulkan/vulkan.h>

namespace Daedalus::RHI
{

// 抽象层的一个 ResourceState 在 Vulkan 上展开成**五个**值。
//
// 【这个 1:5 的展开就是"抽象边界证伪点"的具体形态】
//
//   D3D12：ResourceState -> D3D12_RESOURCE_STATES          （1 个枚举值）
//   Vulkan：ResourceState -> layout + src(stage,access)
//                            + dst(stage,access)           （5 个字段）
//
// 一个值在两个 API 上的"体积"差 5 倍，而抽象层依然成立 ——
// 因为上层表达的意图（"接下来要做什么"）在两个 API 上都有确定答案。
//
// 【两个 mask 的含义，最容易写错的地方】
//   src_stage / src_access  描述"**之前**那些操作在哪个阶段、怎么访问"
//                           —— 屏障要求它们完成后才放行后续
//   dst_stage / dst_access  描述"**之后**的操作会怎么用它"
//                           —— 屏障为这些操作做可见性处理
// 写错的后果不是崩溃，而是**偶发的数据竞争**：多数帧正常，
// 压力大时花屏。所以这张表值得逐行核对，而不是抄一份。
struct StateMapping
{
    VkImageLayout         layout;
    VkPipelineStageFlags  src_stage;
    VkAccessFlags         src_access;
    VkPipelineStageFlags  dst_stage;
    VkAccessFlags         dst_access;
};

// 定义在 vulkan_swapchain.cpp（那里有完整的逐项说明）
StateMapping ToVkState(ResourceState state);

// 抽象层的 TextureFormat -> VkFormat。
// 【与 D3D12 那张表的差别】Vulkan 的命名更规整，
// 但**sRGB 与 UNORM 的取舍**同样需要想清楚 —— 那属于材质系统。
VkFormat ToVkFormat(TextureFormat format);

// VkImageLayout -> ResourceState（ToVkState 的**反向**映射）。
//
// 【为什么必须有这一个反向函数，而不是各处自己写 if-else】
//
// 这个映射原本存在**两份**，而且两份都是手写的：
//   1) VulkanCommandList::Transition 里一个六分支的 lambda，
//      用来判断"调用者声明的 before 与真实 layout 是否一致"
//   2) VulkanDevice::GetTextureInfo 里同一组分支，
//      用来把 layout 报成 current_state
//
// 两份手写映射会在**加入新状态时只改一份** —— 症状是
// "Transition 认为状态是 X，而 GetTextureInfo 说是 Y"，
// 于是调用者按查询结果写的 before 被 Transition 拒绝。
// 那是最难查的一类不一致：两个函数各自都"看起来对"。
//
// 【这个反向映射天生是有损的，值得明说】
// ToVkState 是多对一的：DepthWrite 与 DepthRead 对应**不同**的 layout
// （DEPTH_ATTACHMENT_OPTIMAL / DEPTH_READ_ONLY_OPTIMAL），所以能反推；
// 但 VertexBuffer / IndexBuffer / ConstantBuffer 三个都映射到
// VK_IMAGE_LAYOUT_GENERAL —— 反推时只能得到其中的一个。
// 对图像来说这不是问题（那三个状态本来就只用于缓冲），
// 而**有损这件事本身就是"抽象层的状态枚举比 VkImageLayout 表达力强"
// 的证据**：Vulkan 用一个 layout 描述"内存怎么排布"，
// 而抽象层用它描述"接下来要做什么"，后者信息更多。
ResourceState ToResourceState(VkImageLayout layout);

// 采样器状态的四张翻译表。
//
// 【为什么把四组映射拆成四个函数，而不是塞进一个 ToVkSamplerCreateInfo】
// 因为四组各自有各自容易写错的地方，混在一个 60 行的函数里会让它们
// 看起来是同一件事，而它们不是：
//
//   Filter      抽象层把它当**一个**枚举（min/mag/mip 三个字段各填一次），
//               而 Vulkan 拆成两个概念：VkFilter（min/mag 共用）
//               与 VkSamplerMipmapMode（NEAREST / LINEAR，**没有各向异性**）。
//               也就是说 Anisotropic 在 Vulkan 上是"两个字段都填 LINEAR
//               + 另外开 anisotropyEnable"，而不是一个枚举值。
//   AddressMode 三轴各一个，U/V/W 顺序写错的表现是"某个方向上的纹理
//               重复方式不对"—— 只在特定视角下看得出来。
//   CompareOp   非 None 时要开 compareEnable，**而它会改变采样返回的东西**
//               （返回比较结果而不是纹素值）。它不是"顺手打开的开关"，
//               是"这个采样器有另一种语义"。
//   LOD          max_lod 必须与 mipLevels 匹配，否则报
//               VUID-VkSamplerCreateInfo-maxLod-01973。
//
// 拆开之后每一张表都只有几行，可以逐张 review。
VkFilter             ToVkFilter(SamplerDesc::Filter filter);
VkSamplerMipmapMode  ToVkMipmapMode(SamplerDesc::Filter filter);
VkSamplerAddressMode ToVkAddressMode(SamplerDesc::AddressMode mode);
VkCompareOp          ToVkCompareOpForSampler(SamplerDesc::CompareOp op);

// 这个采样器是不是"阴影采样器"（要开 compareEnable）。
bool IsCompareSampler(SamplerDesc::CompareOp op);

} // namespace Daedalus::RHI
