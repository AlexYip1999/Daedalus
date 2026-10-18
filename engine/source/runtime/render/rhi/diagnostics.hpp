#pragma once
//
// RHI 诊断 / 状态的结构体 —— 纯 POD，公共层与两个后端共用
//
// 【为什么单独一个头文件（P1c-1b）】
// `device.hpp` 已经是 300+ 行、40 多个纯虚的主接口。把"状态/结果"这类
// **只读数据**从控制面里分出来：
//   * 控制面：Create*/Destroy*/Set*/BeginFrame/EndFrame（会改变状态）
//   * 数据面：BufferInfo/TextureInfo/SwapChainInfo（纯查询）
//   * 诊断面：MemoryStats/PipelineStats/TransitionStats（统计）
// 分开之后"公共 API 预算"有清晰的单一文件可查，也避免每次加一个查询
// 就往 device.hpp 里塞结构体。
//
// 【P1c 的范围】本文件先只放已经**被真实使用**的结构（B4：禁止预留面）。
// 后续 `DeviceStatus` / `FrameResult` / `AdapterInfo` 在各自接口落地时
// 再加进来 —— 一条接口的"四件套"（契约/两后端实现/判据/注入）没有齐
// 之前，不把类型先摆进公共头。
//
#include "runtime/render/rhi/types.hpp"

#include <cstdint>

namespace Daedalus::RHI
{

// 交换链的**实际**状态（不是创建/Resize 时的请求值）。
//
// 【为什么需要它 —— 两个后端的"实际尺寸"规则不同】
//   D3D12：ResizeBuffers 听请求（800x450 就是 800x450）
//   Vulkan：交换链尺寸归 surface 所有（可能保持 640x360 而不接受请求）
// 见 `ue-and-modern-api-correspondence.md` §八 第 2 条。
//
// 在公共层没有这个查询之前，上层只能把"我请求的尺寸"当成"实际尺寸"：
//   * `FrameContext.width/height` 会是一个假事实（Vulkan 上尤其）；
//   * resize 的验收只能比较请求值 —— 而 Vulkan surface 拒绝时它必然失败。
//
// 【谁能读】任意线程（纯查询，不改变状态）。
// 【不变量】`is_valid == true` 时 width/height > 0 且 format != Unknown。
struct SwapChainInfo
{
    uint32_t width{0};
    uint32_t height{0};
    uint32_t buffer_count{0};
    TextureFormat format{TextureFormat::Unknown};
    bool is_valid{false};
};

// 设备与帧的**结果状态**（P1c / C1）。
//
// 【为什么必须进公共层】此前设备丢失/交换链失效只有两个后端内部知道，
// `EndFrame()` 返回 void —— D3D12 代码自己的注释写着"上层应该通过
// EndFrame 的返回值停下来"，而那个返回值不存在。后果是：设备死了，
// 渲染循环继续跑，画面卡住但进程看起来正常（或每帧刷同一条错误）。
//
// 【契约】
//   * `DeviceStatus` 是 **sticky** 的：一次 DeviceLost 之后不会再回到 Ok；
//     SwapChainOutOfDate 可以在 Resize 成功后回到 Ok。
//   * `FrameResult` 描述**刚刚结束的那一帧**：presented=false 表示这一帧
//     没有成功呈现（设备丢失/交换链失效/被归属守卫拒绝）；不得把它当成
//     "帧画坏了"—— 帧的数据可能完全正确，失败发生在提交/呈现阶段。
enum class DeviceStatus : uint8_t
{
    Ok = 0,
    SwapChainOutOfDate,  // 需要 Resize/重建交换链
    DeviceLost,          // GPU 设备已死（TDR / 驱动重置）
    Suspended,           // 宿主主动暂停了渲染（SetRenderStopped）
};

const char* ToString(DeviceStatus status);

struct FrameResult
{
    DeviceStatus status{DeviceStatus::Ok};
    bool presented{false};
    // 本帧的绝对帧号（设备提交计数，不是渲染器帧号）。
    // 用它验证"结果确实来自真实记账"，而不是一个恒定的结构体。
    uint64_t submitted_frame_count{0};
    // 本帧提交对应的 GPU fence 值（D3D12 有真值；Vulkan 当前留 0，
    // 它的帧完成由 per-slot VkFence 表达，见蓝图 §6.2 D-F）。
    uint64_t gpu_fence_value{0};
};

// 一块可用适配器的只读描述（P1c / C3）。
//
// 【为什么需要它】`DeviceCaps` 只描述"最终选中的那块"，换一块卡就必须
// 创建设备才知道。多适配器机器（本机实测有虚拟适配器 + 集显 + 独显）
// 上，"选哪块/为什么选它"是不可验证的 —— 而这个查询让"枚举"与
// "创建时选中"可以互相对账。
//
// 【契约】`Device::EnumerateAdapters(api, out, capacity)` 返回**总数**
// （可能大于 capacity）；capacity=0 时只查询数量、不写 out；
// `out` 按后端枚举顺序排列；`is_valid == true` 时 `name` 非空。
struct AdapterInfo
{
    uint32_t index{0};
    char name[128]{};
    uint32_t vendor_id{0};
    uint32_t device_id{0};
    uint64_t dedicated_video_memory{0};
    bool is_software{false};
    bool is_valid{false};
};

}  // namespace Daedalus::RHI
