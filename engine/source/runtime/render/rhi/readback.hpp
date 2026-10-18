#pragma once
//
// 回读相关的纯数据结构
//
// 【为什么单独一个头文件】
// 这两个结构被 Device 与 CommandList **双方**使用：
//   Device::QueryTextureCopyRequirements(TextureCopy) -> TextureCopyRequirements
//   CommandList::CopyTextureToBuffer(TextureCopy)
//
// 如果把它们放在任一方，就会形成循环包含（device.hpp 需要 command_list.hpp，
// 而 command_list.hpp 需要 device.hpp）。
//
// 单独提出来也顺带说明了一件事：**这两个结构本身不属于任何一方** ——
// 它们是"读回一块图像"这件事的输入与输出描述。哪个类提供哪个操作，
// 是接口设计问题；数据结构是共享的。
//
#include "runtime/render/rhi/types.hpp"

#include <cstdint>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 一次纹理->缓冲拷贝的描述
//
// 【行距为什么由后端决定，而不是调用方规定】
//
// 这一条经历过一次修正，值得说清楚。原来的接口要求调用方给
// `dst_row_pitch`，而且注释写着"必须是 256 的倍数" —— 那是
// **D3D12 的要求**（D3D12_TEXTURE_DATA_PITCH_ALIGNMENT）。
//
// 问题在于 **Vulkan 没有这个约束**：vkCmdCopyImageToBuffer 的行距
// 只需满足格式的最小对齐（通常 4 字节）。于是那个字段让调用方
// 被迫计算一个 D3D12 专用的对齐值，而 Vulkan 后端会忽略它、
// 自己算一个更紧凑的 —— 两个后端上同一份代码分配的缓冲大小不同，
// 而调用方为"能在 D3D12 上跑"付出了 Vulkan 不需要的代价。
//
// 更本质的是：**"行距"是 ROW_MAJOR 布局的产物，不是"读回一张图"
// 这个意图的一部分。** 调用方想说的是"把这张图读回这块缓冲"，
// 它不该知道、也不该决定后端怎么排布那些字节。
//
// 所以现在的形态是：
//   - 调用方给出缓冲与区域，**不给行距**
//   - 先用 Device::QueryTextureCopyRequirements 问出需要多大
//   - 后端自己决定行距（D3D12 上会向上对齐到 256）
//   - 行距通过 MappedBuffer::row_pitch **回报**给调用方
// ─────────────────────────────────────────────────────────────────────
struct TextureCopy
{
    TextureHandle texture{};
    uint32_t mip_level{0};
    uint32_t array_slice{0};
    uint32_t x{0}, y{0}, z{0};
    uint32_t width{0}, height{1}, depth{1};

    BufferHandle dst_buffer{};
    uint64_t dst_offset{0};

    // 【可选】调用方**建议**的行距，0 表示"由后端决定"。
    //
    // 只有当调用方确实需要特定布局（例如把回读内容直接当成一张位图存盘）
    // 时才填它，并且必须自己保证它满足目标后端的要求。
    // 常规回读一律填 0 —— 填 0 才是可移植的写法。
    uint32_t desired_row_pitch{0};
};

// 后端对一次拷贝的需求
struct TextureCopyRequirements
{
    uint32_t row_pitch{0};  // 后端实际会用的行距
    uint64_t total_bytes{0};  // 从 dst_offset 起需要的字节数

    // dst_offset 必须满足的对齐（P1c-1 / R-06）。
    //
    // 【为什么这个字段必须进公共结构，而不能让两个后端各自报错】
    // 同一个 `dst_offset` 在两个 API 上的合法性不同：
    //     D3D12  512  （D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT）
    //     Vulkan   4  （VkBufferImageCopy::bufferOffset）
    // **差 128 倍**。在公共层没有这个数之前，上层只能靠"在某一个后端上
    // 被拒绝"来发现，而 D3D12 release 下那一刻可能只由调试层报（甚至没有）。
    //
    // `QueryTextureCopyRequirements` 必须填它；`CopyTextureToBuffer` 用
    // **这个字段**做校验（不再写死 512/4，单一真源）。默认 1 表示
    // "无额外要求"，主要用于默认构造与 contract 测试。
    uint32_t dst_offset_alignment{1};
};

}  // namespace Daedalus::RHI
