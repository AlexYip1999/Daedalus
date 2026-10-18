#include "runtime/render/renderer/material.hpp"

#include <cstdio>
#include <utility>

namespace Daedalus::Renderer
{

MaterialHandle MaterialPool::Create(const MaterialDesc& desc)
{
    // 【校验放在登记之前】一个没有管线的材质会在绘制时才炸，而那时
    // 报错指向的是 `EndPass`，不是创建处。在这里挡住，报错就落在
    // 真正的原因上 —— 与 `MeshPool::Create` 把布局校验提前是同一个手法。
    //
    // `material_bind_group` **不校验** —— 它可以是空的，见头文件的说明。
    if (!desc.pipeline.IsValid() || !desc.layout.IsValid())
    {
        std::fprintf(stderr,
                     "[material] Create('%s'): pipeline or layout is invalid. A material without "
                     "both would fail at draw time instead, where the report would point at "
                     "EndPass rather than here.\n",
                     desc.debug_name ? desc.debug_name : "<unnamed>");
        return {};
    }

    Material material;
    material.pipeline = desc.pipeline;
    material.layout = desc.layout;
    material.material_bind_group = desc.material_bind_group;
    material.name = desc.debug_name ? desc.debug_name : "<unnamed>";

    return m_materials.Allocate(std::move(material));
}

const Material* MaterialPool::Get(MaterialHandle handle) const
{
    return m_materials.Get(handle);
}

void MaterialPool::Destroy(MaterialHandle handle)
{
    // 【这里没有 device.Destroy()，而 MeshPool::Destroy 有】
    // 因为本池不创建任何 GPU 对象。规则是同一句"只收自己开的"，
    // 两个池给出的答案相反 —— 正说明规则抓的是所有权，不是形式。
    Material released;
    m_materials.Release(handle, released);
}

uint64_t MaterialPool::live_count() const
{
    return m_materials.live_count();
}

}  // namespace Daedalus::Renderer
