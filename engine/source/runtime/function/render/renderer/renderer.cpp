#include "runtime/function/render/renderer/renderer.hpp"

#include <cstdio>

namespace Daedalus::Renderer
{

// ─────────────────────────────────────────────────────────────────────
// 生命周期
// ─────────────────────────────────────────────────────────────────────

Renderer::~Renderer()
{
    if (m_initialized && !m_shutdown_done)
    {
        // 【为什么这里只警告，不假装收尾】
        //
        // `MeshPool::DestroyAll` 需要 `Device&`，而析构时那个设备**可能已经
        // 被销毁了**（调用方把 Renderer 留在了后面）。这时去调
        // `device->Destroy()` 是在解引用一个悬垂指针 —— 比泄漏更糟。
        //
        // 所以这里不做无法安全做到的事，只把"你忘了"说出来。
        // 一条能看见的警告，好过一次静默的泄漏或崩溃。
        std::fprintf(stderr,
                     "[renderer] Renderer('%s') destroyed without Shutdown(). Meshes were NOT "
                     "released. Call Renderer::Shutdown() before destroying the device.\n",
                     m_debug_name ? m_debug_name : "<unnamed>");
    }
}

bool Renderer::Initialize(const RendererDesc& desc)
{
    if (desc.device == nullptr)
    {
        std::fprintf(stderr, "[renderer] Initialize: desc.device is null\n");
        return false;
    }

    m_device = desc.device;
    m_debug_name = desc.debug_name;
    m_initialized = true;

    // 预留提交数组的容量。16 个物体是 --scene 的现状；给到 64 是为了让
    // 稳态下 EndPass 不再重新分配 —— 但那只是省一次 malloc，
    // 真正的意义是这个数字会随着场景变大而暴露"该考虑并行收集了"。
    m_pending.reserve(64);

    return true;
}

void Renderer::Shutdown()
{
    if (!m_initialized || m_shutdown_done)
    {
        return;
    }

    // 网格必须在设备销毁之前释放。这正是 MeshPool 不持有 Device 的代价，
    // 也是本函数存在的理由（见头文件里的说明）。
    //
    // 【只在没有未结束 pass 时收尾】
    // 如果此时还在 pass 里，说明调用方漏了 EndPass，而那意味着命令列表
    // 可能还引用着这些缓冲。这时释放在 D3D12 上会撞上"资源仍在使用"，
    // 在 Vulkan 上是未定义行为。先把它说出来。
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[renderer] Shutdown('%s'): a pass is still open (BeginPass without "
                     "EndPass). Meshes will still be released, but the frame was malformed.\n",
                     m_debug_name ? m_debug_name : "<unnamed>");
    }

    if (m_device != nullptr)
    {
        m_meshes.DestroyAll(*m_device);
    }

    m_pending.clear();
    m_pending.shrink_to_fit();
    m_command_list = nullptr;
    m_in_pass = false;
    m_shutdown_done = true;
    m_initialized = false;
}

// ─────────────────────────────────────────────────────────────────────
// 帧
// ─────────────────────────────────────────────────────────────────────

void Renderer::BeginFrame()
{
    if (!m_initialized)
    {
        std::fprintf(stderr, "[renderer] BeginFrame before Initialize\n");
        return;
    }

    m_device->BeginFrame();

    // 【命令列表在这里取，不在 Submit 里取】
    //
    // 取命令列表在 D3D12 后端上是**懒创建**（第一次调用时才
    // CreateCommandList），而那条路径会与 frame slot 的分配器绑定。
    // 在帧开始时就把它取到手，意味着 Submit 的任何时刻都只是往一个
    // 已经建立好的列表里记录 —— 这也是"Submit 不碰设备"的一部分。
    m_command_list = m_device->GetCommandList();
    m_stats = FrameStats{};
}

void Renderer::EndFrame()
{
    if (!m_initialized)
    {
        return;
    }

    // 【平衡检查，不是完整断言】
    //
    // 完整的"忘记 EndPass"检测是第 3 步的内容（它要求本层能在当帧
    // 立刻报错，而不是等到下一帧行为诡异）。这里先做一个便宜且
    // 一定正确的检查：帧结束时不该处在 pass 内。
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[renderer] EndFrame('%s'): a pass is still open. BeginPass was not matched "
                     "by EndPass, so the draws submitted to it were never issued.\n",
                     m_debug_name ? m_debug_name : "<unnamed>");
        // 不自动收尾：自动 EndPass 会让"忘记调用"变成无症状，
        // 而这正是本条检查要暴露的东西。
    }

    m_device->EndFrame();
}

uint32_t Renderer::GetFrameSlot() const
{
    if (!m_initialized)
    {
        return 0;
    }
    // 转发 device 的权威值，而不是在本层再存一份 ——
    // 两份状态就会有分叉的一天。
    return m_device->GetFrameIndex();
}

// ─────────────────────────────────────────────────────────────────────
// pass
// ─────────────────────────────────────────────────────────────────────

void Renderer::BeginPass(const PassDesc& pass)
{
    if (!m_initialized)
    {
        return;
    }
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[renderer] BeginPass('%s') while a pass is already open. The previous pass "
                     "was never ended, so its draws are dropped.\n",
                     pass.debug_name ? pass.debug_name : "<unnamed>");
        m_pending.clear();
    }

    m_pending.clear();
    m_in_pass = true;

    if (m_command_list == nullptr || !m_command_list->IsRecording())
    {
        // BeginFrame 是唯一应该开始录制的地方。走到这里说明调用方
        // 跳过了它，或者 pass 开在 Begin/End 之外。
        std::fprintf(stderr, "[renderer] BeginPass('%s'): no recording command list\n",
                     pass.debug_name ? pass.debug_name : "<unnamed>");
        return;
    }

    // ── ① 状态转换显式发出 ───────────────────────────────────────
    //
    // 【为什么本层必须自己发，而不是指望 SetRenderTargets】
    // 因为 RHI 不做隐式转换：`Transition` 要求调用方显式给出 before 状态，
    // 后端会据此断言校验（command_list.hpp 的第 31-33 行）。
    // 这正是"状态转换是 Renderer 的职责，不是每个物体的"那一条 ——
    // 把它收在这里，场景就不必再写一遍。
    //
    // Present -> RenderTarget：上一帧把它留在了 Present。
    for (uint32_t i = 0; i < pass.color_count && i < 8; ++i)
    {
        m_command_list->Transition(pass.color[i],
                                   RHI::ResourceState::Present,
                                   RHI::ResourceState::RenderTarget);
    }

    // ── ② 附着点描述 ─────────────────────────────────────────────
    RHI::CommandList::RenderTargets targets;
    targets.color_count = pass.color_count;
    for (uint32_t i = 0; i < pass.color_count && i < 8; ++i)
    {
        targets.color[i] = pass.color[i];
        targets.color_load[i] = pass.load_color[i];
        for (uint32_t c = 0; c < 4; ++c)
        {
            targets.color_clear[i][c] = pass.clear_color[i][c];
        }
    }
    targets.depth = pass.depth;
    targets.has_depth = pass.has_depth;
    targets.depth_load = pass.load_depth;
    targets.depth_clear_value = pass.clear_depth;

    m_command_list->SetRenderTargets(targets);
}

void Renderer::Submit(const RenderObject& object)
{
    if (!m_in_pass)
    {
        std::fprintf(stderr,
                     "[renderer] Submit('%s') outside BeginPass/EndPass. The object is dropped.\n",
                     object.debug_name ? object.debug_name : "<unnamed>");
        return;
    }

    // 只记录。发命令在 EndPass —— 理由见头文件（排序 + 并行化前提）。
    m_pending.push_back(object);
}

void Renderer::EmitDraw(const RenderObject& object)
{
    const Mesh* mesh = m_meshes.Get(object.mesh);
    if (mesh == nullptr)
    {
        std::fprintf(stderr,
                     "[renderer] draw '%s': stale mesh handle (the slot was recycled or the "
                     "handle was never valid). Draw skipped.\n",
                     object.debug_name ? object.debug_name : "<unnamed>");
        return;
    }

    // 每物体常量必须在这条绘制**之前**落到 GPU 能读到的地方。
    // 见 renderer.hpp 里 SetPreRecordCallback 的说明（它是 M6 的占位）。
    if (m_pre_record != nullptr)
    {
        m_pre_record(GetFrameSlot(), object, m_pre_record_user);
    }

    m_command_list->SetBindGroup(RHI::BindingSetSlot::kFrame, object.bind_group);

    // 顶点缓冲来自 mesh；索引缓冲可能被覆盖（--scene 是"一个 IB 配 N 个 VB"）。
    const RHI::BufferHandle ib =
        object.index_buffer_override.IsValid() ? object.index_buffer_override : mesh->index_buffer;

    m_command_list->SetVertexBuffer(0, mesh->vertex_buffer);
    m_command_list->SetIndexBuffer(ib, 0, mesh->index32);

    m_command_list->DrawIndexed(object.index_count, object.first_index, 0);
    ++m_stats.draw_calls;
}

void Renderer::EndPass()
{
    if (!m_in_pass)
    {
        return;
    }
    m_in_pass = false;

    if (m_command_list == nullptr || !m_command_list->IsRecording())
    {
        m_pending.clear();
        return;
    }

    // ── 管线状态：整个 pass 设一次 ────────────────────────────────
    //
    // 【第 1 步的形状，以及它为什么现在是对的】
    // 第 1 步不排序，而且 `--scene` 的 16 个物体共用 1 条管线 ——
    // 所以"用第一条提交的物体的管线"是**当前唯一正确的答案**。
    //
    // 第 2 步加排序时，这里会变成"每条绘制检查 pipeline 是否要切"，
    // 而那时 `RenderObject::pipeline` / `layout` 才真正被读取。
    // 现在读它们没有意义：批量提交里出现两条不同管线时，
    // 本层**无从知道该怎么分组** —— 那正是排序要解决的问题。
    if (!m_pending.empty())
    {
        const RenderObject& first = m_pending.front();
        m_command_list->SetPipelineLayout(first.layout);
        m_command_list->SetPipeline(first.pipeline);
        m_active_layout = first.layout;
        m_active_pipeline = first.pipeline;
    }

    for (const RenderObject& object : m_pending)
    {
        EmitDraw(object);
    }

    m_pending.clear();

    // 【这里没有 EndRenderPass】
    //
    // 因为 pass 的结束不属于"提交绘制"，而属于帧/回读的组织方式：
    // `--scene` 在 EndPass 之后还要发回读拷贝，而拷贝**不能出现在 pass 内**。
    // 让 Renderer 自动结束 pass 会把"什么时候可以拷贝"这个信息藏起来。
    //
    // 所以调用方在需要时显式调 `cmd->EndRenderPass()` —— 而那一步
    // 属于"帧的收尾"，是第 1 步刻意留在场景里的部分。
}

// ─────────────────────────────────────────────────────────────────────
// 资源
// ─────────────────────────────────────────────────────────────────────

MeshHandle Renderer::CreateMesh(RHI::Device& device, const MeshDesc& desc)
{
    return m_meshes.Create(device, desc);
}

const Mesh* Renderer::GetMesh(MeshHandle handle) const
{
    return m_meshes.Get(handle);
}

void Renderer::DestroyMesh(RHI::Device& device, MeshHandle handle)
{
    m_meshes.Destroy(device, handle);
}

void Renderer::SetPreRecordCallback(PreRecordCallback callback, void* user)
{
    m_pre_record = callback;
    m_pre_record_user = user;
}

const Renderer::FrameStats& Renderer::GetLastFrameStats() const
{
    return m_stats;
}

}  // namespace Daedalus::Renderer
