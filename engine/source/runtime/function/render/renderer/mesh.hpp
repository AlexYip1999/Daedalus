#pragma once
//
// renderer/mesh.hpp —— 网格
//
// 【renderer 层的第一块，而选它开头有一个具体的理由】
//
// README 里这一层的职责写的是"帧结构、pass 组织、材质、相机"，
// 而**顶点布局**原本散在三处：cube_probe、scene、texture_probe
// 各自把"POSITION0 / COLOR0 各在哪、什么格式、偏移多少"重写一遍。
//
// 那是缺陷 15 的发生地：cube_probe 与 scene 都把两个属性的 location
// 写成 0，在 D3D12 上零症状（它不看 location），在 Vulkan 上 PSO
// 创建失败。修的时候要给**每一处**都补上校验，而当时只能靠人记得。
//
// 【布局描述的是"这些字节怎么解释"，所以它属于网格，不属于管线】
// PSO 需要布局，但它是**读**布局，不是**定义**布局。
// 把定义放在 Mesh 上之后：
//   * 一处定义，三处读 —— 同一份几何在所有探针里必然一致
//   * 新增探针时不需要重写布局，于是也没有机会写错
//   * `RenderPipelineDesc::vertex_layout` 由 `mesh.layout` 填，
//     而它已经过 `ValidateLocationUniqueness()`（见 RHI 侧的实现）
//
// 【这一层不许出现后端类型】
// 由 `check_rhi_boundary.ps1` 的 renderer 规则机械保证
// （它把 `function/render/renderer/**` 与 `rhi/*.hpp` 一起检查）。
// 也就是说这里只能用 Handle / Desc / enum / DeviceCaps。
//
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/resource_pool.hpp"
#include "runtime/function/render/rhi/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace Daedalus::Renderer
{

// 网格句柄的标签类型。`Handle<Tag>` 是 RHI 公共层的模板，
// 这里只提供一个**新的 Tag**，于是网格句柄与 RHI 的任何资源句柄
// 都是不同类型 —— 传错参数在编译期就被拦下。
struct MeshTag
{};
using MeshHandle = RHI::Handle<MeshTag>;

// ─────────────────────────────────────────────────────────────────────
// 标准顶点格式：位置 + 颜色
//
// 【为什么它是一个具名函数，而不是各调用方各写一遍】
//
// 因为缺陷 15 就是"同一个布局被描述了三遍，其中两遍写错"：
// cube_probe 与 scene 都把两个属性的 location 写成 0，
// 在 D3D12 上零症状、在 Vulkan 上 PSO 创建失败。
//
// 【它为什么不能只塞进 Mesh 里】
// 因为"字节怎么解释"（布局）与"哪块缓冲装着字节"（缓冲）
// 是两个正交的问题。scene 有 **16 块顶点缓冲、1 块索引缓冲，
// 却只有一种顶点格式** —— 布局是共享的，缓冲不是。
//
// 上一版把布局绑在 Mesh 上（Mesh = VB + IB + 布局），
// 结果**装不下 scene**：Mesh 假设 VB 与 IB 成对，
// 而 scene 是"一个 IB 配 N 个 VB"。把布局单独提出来之后，
// 两种形状都能用同一份定义。
//
// > **共享的应该是布局，不是缓冲。**
//
// 【判据】这个函数是"本引擎的标准顶点怎么排布"的唯一定义。
// 任何地方再手写一份 location/offset/format，都是这个缺陷的复发。
// ─────────────────────────────────────────────────────────────────────
struct StandardVertex
{
    float position[3];
    float color[3];
};
inline constexpr uint32_t kStandardVertexStride = sizeof(StandardVertex);

// **语义与 location 都在这里定，别处不许再写。**
RHI::VertexLayout MakeStandardVertexLayout();

// 创建网格所需的一切。**纯数据，没有方法。**
struct MeshDesc
{
    // ── 顶点 ─────────────────────────────────────────────────────
    const void* vertices{nullptr};
    uint64_t vertex_bytes{0};
    // 属性布局 + stride。**从 `MakeStandardVertexLayout()` 来**，
    // 除非确实需要另一种顶点格式。
    //
    // 【location 必须两两不同】那是 Vulkan 的要求，而 D3D12 不看它，
    // 所以写错了在 D3D12 上毫无症状。校验在 RHI 侧的
    // `VertexLayout::ValidateLocationUniqueness()`，由 CreateMesh 调用。
    RHI::VertexLayout layout;

    // ── 索引 ─────────────────────────────────────────────────────
    const void* indices{nullptr};
    uint32_t index_count{0};
    // 【为什么索引宽度要显式给，不从 index_count 推】
    // 因为"最多 65536 个顶点"这件事与"这次用了几个索引"无关：
    // 一个 3 个索引的网格既可以用 u16 也可以用 u32。
    // 推出来的默认值会在网格长大时**默默继续用 u16**，
    // 而后果是索引错位 —— 画出乱七八糟的三角形且不报错。
    bool index32{true};

    const char* debug_name{nullptr};
};

// 一个已创建的网格。
//
// 【为什么它同时持有缓冲句柄与布局】
// 因为两者必须一起变：换一份顶点数据通常意味着 stride 或属性变了。
// 分开持有（比如布局放管线里）就会出现"布局是 A、数据是 B"的组合，
// 而那正是缺陷 15 的形态。
struct Mesh
{
    RHI::BufferHandle vertex_buffer{};
    RHI::BufferHandle index_buffer{};
    RHI::VertexLayout layout{};  // stride + attributes，可直接填进 RenderPipelineDesc
    uint32_t index_count{0};
    bool index32{true};
    std::string name;
};

// 网格池。
//
// 【为什么复用 RHI 公共层的 ResourcePool，而不是自己写一份】
// 因为句柄失效检测、槽位回收、世代计数这三件事在池里已经写好了，
// 而且**两个后端共用同一份**。这里再写一份只会多出一处会分叉的实现 ——
// 而"同一概念两份实现"正是本项目反复踩到的那类缺陷。
//
// 【它持有 Device& 而不是 Device*】
// 因为网格没有"未初始化"状态：池必须先有设备才能建网格。
// 用引用把这个前提写进类型，比在每次调用里判空更早发现问题。
class MeshPool
{
public:
    // 失败时返回空句柄，并已经把原因写到 stderr。
    MeshHandle Create(RHI::Device& device, const MeshDesc& desc);

    // 无效句柄返回 nullptr（与 RHI 侧的 Get* 同一约定：失效句柄是
    // 上层 bug 的常见形态，返回可检查的结果比直接崩更容易定位）。
    const Mesh* Get(MeshHandle handle) const;

    // 销毁网格并释放它的两个缓冲。重复销毁是安全的（不报错）。
    void Destroy(RHI::Device& device, MeshHandle handle);

    // 全部销毁。用于池自己析构之前 —— 池不持有 Device 引用，
    // 所以设备销毁前必须由持有者显式调用（见 .cpp 的说明）。
    void DestroyAll(RHI::Device& device);

    uint64_t live_count() const;

private:
    RHI::ResourcePool<Mesh, MeshTag> m_meshes;
};

}  // namespace Daedalus::Renderer
