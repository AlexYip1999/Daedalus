//
// renderer/mesh.cpp —— 网格池的实现
//
// 【这个文件里唯一"有逻辑"的地方是 Create 的校验顺序，值得说明】
//
// 建一个网格要动两样东西：两个 RHI 缓冲、一条布局。三处都可能失败，
// 而**失败之后必须把已经建好的那些收回**，否则池里留下一个
// "缓冲建了一半"的网格 —— 那种泄漏在退出时才会被校验层报出来，
// 而那时已经看不出是谁漏的。
//
// 所以这里用一个单一出口：`fail()` 负责把 m_meshes 里的槽位释放，
// 缓冲的释放交给 RHI 的 Destroy（它自己处理重复销毁）。
// 每个失败点只负责说清原因，不负责清理 —— 清理只有一处。
//
#include "runtime/function/render/renderer/mesh.hpp"

#include <cstdio>

namespace Daedalus::Renderer
{

RHI::VertexLayout MakeStandardVertexLayout()
{
    // 【location 与 offset 在这里定死，两个值都不能顺手改】
    //
    //   location 0 = POSITION，对应 HLSL 里第一个输入
    //   location 1 = COLOR0，对应第二个
    //
    // 【location 曾经在两个探针里都被写成 0】那是缺陷 15。
    // 它在这里只出现一次，所以那种写错**在结构上不可能再发生**。
    //
    // 【semantic / semantic_index 是给 D3D12 用的】
    // D3D12 不看 location，它用 SemanticName + SemanticIndex。
    // 两边都要填，因为抽象层取的是**两个 API 的并集** ——
    // 少填一边就会在其中一个后端上失败（而那正是缺陷 15）。
    RHI::VertexLayout layout;
    layout.stride = kStandardVertexStride;

    RHI::VertexAttribute pos;
    pos.location = 0;
    pos.offset = static_cast<uint32_t>(offsetof(StandardVertex, position));
    pos.format = RHI::TextureFormat::R32G32B32_FLOAT;
    pos.semantic = "POSITION";
    pos.semantic_index = 0;

    RHI::VertexAttribute col;
    col.location = 1;
    col.offset = static_cast<uint32_t>(offsetof(StandardVertex, color));
    col.format = RHI::TextureFormat::R32G32B32_FLOAT;
    col.semantic = "COLOR";
    col.semantic_index = 0;

    layout.attributes.push_back(pos);
    layout.attributes.push_back(col);
    return layout;
}

MeshHandle MeshPool::Create(RHI::Device& device, const MeshDesc& desc)
{
    const char* name = desc.debug_name ? desc.debug_name : "<unnamed mesh>";

    // ── ① 描述本身要成立 ─────────────────────────────────────────
    if (desc.vertices == nullptr || desc.vertex_bytes == 0)
    {
        std::fprintf(stderr, "[renderer] CreateMesh('%s'): no vertex data\n", name);
        return {};
    }
    if (desc.layout.stride == 0)
    {
        // stride 为 0 在 RHI 侧被解释成"没有顶点缓冲"（三角形探针就是那样），
        // 而这里前提是"有顶点数据" —— 两者矛盾，必须拦。
        std::fprintf(stderr,
                     "[renderer] CreateMesh('%s'): layout.stride is 0 but vertex data was "
                     "given. A stride of 0 means \"no vertex buffer\" in the RHI.\n",
                     name);
        return {};
    }
    if (desc.indices == nullptr || desc.index_count == 0)
    {
        std::fprintf(stderr, "[renderer] CreateMesh('%s'): no index data\n", name);
        return {};
    }
    if (desc.layout.attributes.empty())
    {
        std::fprintf(stderr,
                     "[renderer] CreateMesh('%s'): the vertex layout has no attributes. The layout "
                     "is what the GPU uses to interpret the bytes; without it the mesh is "
                     "unusable. Use MakeStandardVertexLayout() unless you need something else.\n",
                     name);
        return {};
    }

    const RHI::VertexLayout& layout = desc.layout;

    // ── ② 布局必须两边后端都能用 ─────────────────────────────────
    //
    // 【为什么这个检查在这里，而不只在 CreateRenderPipeline 里】
    // 因为它能在**更早**、也更接近错误来源的地方报出来。
    // 建网格时就知道布局是错的，比等到建 PSO 时才发现要直接得多 ——
    // 而那时调用方已经在处理另一件事（管线）。
    //
    // 这只让检查提前，**不替代**管线侧的检查：管线可以被一条
    // 与 mesh 无关的布局创建（探针就直接那样做），那条路径也必须拦。
    if (const char* why = layout.ValidateLocationUniqueness())
    {
        std::fprintf(stderr, "[renderer] CreateMesh('%s'): %s\n", name, why);
        return {};
    }

    // 顶点数据至少要放得下声明的属性。这条挡的是"stride 写小了"
    // 那类错误 —— 它的症状是顶点错位，而不是报错。
    for (const RHI::VertexAttribute& a : layout.attributes)
    {
        if (a.offset + 1 > layout.stride)
        {
            std::fprintf(stderr,
                         "[renderer] CreateMesh('%s'): attribute at location %u starts at "
                         "offset %u which is outside the %u-byte stride\n",
                         name,
                         a.location,
                         a.offset,
                         layout.stride);
            return {};
        }
    }

    Mesh mesh;
    mesh.layout = layout;
    mesh.index_count = desc.index_count;
    mesh.index32 = desc.index32;
    mesh.name = name;

    // ── ③ 两个缓冲 ───────────────────────────────────────────────
    //
    // 【上传路径由 RHI 负责，这里不做 staging】
    // `initial_data` 一填，两个后端各自选自己的上传方式：
    // D3D12 建 staging 再拷、Vulkan 上传后补一条可见性屏障。
    // 那件事**只该在后端里做一次** —— 在这里再做一遍就是两份实现。
    RHI::BufferDesc vb;
    vb.size = desc.vertex_bytes;
    vb.stride = layout.stride;
    vb.usage = RHI::BufferUsage::Vertex;
    vb.initial_data = desc.vertices;
    vb.debug_name = name;
    mesh.vertex_buffer = device.CreateBuffer(vb);

    RHI::BufferDesc ib;
    ib.size = static_cast<uint64_t>(desc.index_count) * (desc.index32 ? 4u : 2u);
    ib.stride = desc.index32 ? 4u : 2u;
    ib.usage = RHI::BufferUsage::Index;
    ib.initial_data = desc.indices;
    ib.debug_name = name;
    mesh.index_buffer = device.CreateBuffer(ib);

    // ── ④ 失败时的清理 —— 只有这一处 ────────────────────────────
    if (!mesh.vertex_buffer.IsValid() || !mesh.index_buffer.IsValid())
    {
        std::fprintf(stderr,
                     "[renderer] CreateMesh('%s'): a buffer could not be created; releasing "
                     "whatever was (the RHI Destroy tolerates invalid handles)\n",
                     name);
        device.Destroy(mesh.vertex_buffer);
        device.Destroy(mesh.index_buffer);
        return {};
    }

    std::fprintf(stderr,
                 "[renderer] mesh created: '%s' %llu vertices (%u B each), %u indices (%s), "
                 "%zu attribute(s)\n",
                 name,
                 static_cast<unsigned long long>(desc.vertex_bytes / layout.stride),
                 layout.stride,
                 desc.index_count,
                 desc.index32 ? "u32" : "u16",
                 layout.attributes.size());

    // 【与 RHI 侧同一行代码】句柄的世代由池分配。
    return m_meshes.Allocate(std::move(mesh));
}

const Mesh* MeshPool::Get(MeshHandle handle) const
{
    return m_meshes.Get(handle);
}

void MeshPool::Destroy(RHI::Device& device, MeshHandle handle)
{
    Mesh released;
    if (!m_meshes.Release(handle, released))
    {
        // 与 RHI 侧同一判断：重复销毁不报错（上层常见写法），
        // 但**悬垂句柄**值得报 —— 区分方式是"槽位存在但世代不匹配"。
        if (handle.IsValid() && handle.index < m_meshes.slot_count())
        {
            std::fprintf(stderr,
                         "[renderer] DestroyMesh: stale handle (idx=%u gen=%u) -- the slot was "
                         "already released and possibly reused.\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    // 【顺序：先索引后顶点 —— 其实无所谓，但要一致】
    // 两个缓冲之间没有依赖，所以顺序不构成正确性问题。
    // 之所以还是写死一个顺序：不一致的顺序会让 diff 里出现
    // 无意义的行对调，而 review 时那些对调需要被逐一看过才能排除。
    device.Destroy(released.index_buffer);
    device.Destroy(released.vertex_buffer);
}

void MeshPool::DestroyAll(RHI::Device& device)
{
    // 【为什么要显式提供，而不是靠析构函数】
    // 池不持有 Device（引用成员会让池不能被移动，而"池"这个东西
    // 通常在渲染器里是值成员 —— 那时它需要在设备之后构造、
    // 在设备之前析构，顺序很容易搞反）。
    //
    // 所以把"用哪个设备来释放"做成参数：调用点在设备还活着的时候
    // 显式调它。代价是调用方可能忘 —— 而症状是退出时校验层报一堆
    // 对象泄漏，那是一个**能看见**的失败，不是静默的。
    m_meshes.ForEachAlive(
        [&device, this](MeshHandle h, const Mesh&)
        {
            Destroy(device, h);
        });
    m_meshes.Clear();
}

uint64_t MeshPool::live_count() const
{
    return m_meshes.live_count();
}

}  // namespace Daedalus::Renderer
