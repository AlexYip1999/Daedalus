#pragma once
//
// renderer/material.hpp —— 材质
//
// 【它把什么绑成一个身份】
//
// 一次绘制需要三样东西一起变：
//
//   pipeline   用哪条 PSO（着色器 + 固定功能状态）
//   layout     与它配套的绑定布局（set 0/1/2/3 的声明）
//   set 2 的 BindGroup   这个材质自己的参数（常量、纹理、采样器）
//
// 分开持有就会出现"PSO 是 A、布局是 B、参数是 C"的组合 ——
// 与 `Mesh` 把 VB/IB/布局绑在一起是同一个理由（见 mesh.hpp）。
//
// 【它为什么在 R4 出现，而不是更早】
// 在那之前 `--scene` 只有一种物体、一条 PSO、一组参数。**没有第二个
// 同类**的时候，"材质"这个概念无法被证伪 —— 任何形状看起来都对。
// 现在 set 0/1/2/3 的分区已经归位（R4a），材质才有了地方放自己的数据。
//
// ─────────────────────────────────────────────────────────────────────
// 【这个池**不创建、也不销毁**任何 GPU 对象 —— 这是有意的】
//
// `MeshPool` 会 `device.Destroy()` 它创建的那两个缓冲，因为**是它建的**。
// 材质池不一样：PSO、布局、BindGroup 全部由调用方创建（`MaterialDesc`
// 里拿到的就是已经建好的句柄），所以它也不该销毁它们。
//
// 规则是同一句：**只收自己开的。**
// （那条规则在 renderer-layer-proposal.md §9.1 第 2 问里定过，这里是它的
// 第二个适用场景 —— 而两个场景给出的答案相反，正说明规则抓的是所有权
// 而不是"池"这个形式。）
//
// 【因此 Destroy 只摘掉登记项】句柄释放仍归创建者。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/render/rhi/resource_pool.hpp"
#include "runtime/render/rhi/types.hpp"

#include <cstdint>
#include <string>

namespace Daedalus::Renderer
{

struct MaterialTag
{};
using MaterialHandle = RHI::Handle<MaterialTag>;

// 创建一个材质需要的东西。**全是已经建好的句柄** —— 见文件头那条所有权规则。
struct MaterialDesc
{
    RHI::PipelineHandle pipeline{};
    RHI::PipelineLayoutHandle layout{};

    // set 2：这个材质自己的参数（材质常量、纹理、采样器）。
    //
    // 【可以为空】那时的材质只有"管线 + 布局"，没有参数 —— 例如一个
    // 纯靠 push constant 或顶点色着色的材质。R4b 的 `--scene` 就是这种。
    RHI::BindGroupHandle material_bind_group{};

    const char* debug_name{nullptr};
};

// 一个已登记的材质。**纯数据**，没有方法 —— 与 `RenderObject` 同一个判据。
struct Material
{
    RHI::PipelineHandle pipeline{};
    RHI::PipelineLayoutHandle layout{};
    RHI::BindGroupHandle material_bind_group{};
    std::string name;
};

// 材质登记表。
//
// 【为什么复用 RHI 公共层的 ResourcePool】与 `MeshPool` 逐字相同的理由：
// 句柄失效检测、槽位回收、世代计数在池里已经写好，而且**两个后端共用
// 同一份**。这里再写一份只会多出一处会分叉的实现。
//
// 【它不持有 Device&】因为 `Create` 不碰设备（它只登记句柄）——
// 与 `MeshPool` 相反，而那个差别正好是所有权差别的直接体现。
class MaterialPool
{
public:
    // 失败时返回空句柄，并已经把原因写到 stderr。
    MaterialHandle Create(const MaterialDesc& desc);

    // 无效句柄返回 nullptr（与 RHI 侧的 Get* 同一约定）。
    const Material* Get(MaterialHandle handle) const;

    // 摘掉登记项。**不销毁** pipeline / layout / bind group —— 见文件头。
    // 重复销毁是安全的（不报错）。
    void Destroy(MaterialHandle handle);

    uint64_t live_count() const;

private:
    RHI::ResourcePool<Material, MaterialTag> m_materials;
};

}  // namespace Daedalus::Renderer
