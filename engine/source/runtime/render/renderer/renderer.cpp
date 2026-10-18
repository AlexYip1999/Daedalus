#include "runtime/render/renderer/renderer.hpp"

#include "runtime/render/renderer/render_graph.hpp"
#include "runtime/render/renderer/scene_frame.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace Daedalus::Renderer
{

namespace
{
// 排序用的"最后"下标。**不能用 0** —— 见 `EndPass` 里排序那段的说明：
// 取不到材质的绘制必须排到**最后**，否则一个失效句柄会插到有效绘制前面，
// 而它到 `EmitDraw` 时才被发现并跳过，排序就白做一次。
constexpr uint32_t kSortLastPipelineIndex = 0xFFFFFFFFu;
}  // namespace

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
    // 【可重入必须被拒绝，而不是被容忍】
    //
    // 原来这里没有守卫，于是 `Initialize → Shutdown → Initialize` 会得到：
    //   ① `m_shutdown_done` **仍然是 true**（本函数不清它），于是第二次
    //      `Shutdown()` 在第一行就返回 → `MeshPool::DestroyAll` 永不执行
    //      → 第二轮创建的网格只由设备析构兜底，而且 `~Renderer` 也不警告
    //      （`m_initialized` 已经是 true 了）。**完全无声。**
    //      （2026-10 架构审计 D12。）
    //   ② 即使清了 `m_shutdown_done`，第二次 `Initialize` 也会覆盖
    //      `m_device` / `m_debug_name`，而第一轮的网格还挂在池里 ——
    //      那些网格属于**上一个设备**。
    //
    // 所以正确的形状是**拒绝**第二次：一个 Renderer 实例对应一次
    // "拿到设备"的生命周期。要换设备就换一个实例，或者显式
    // `Shutdown()` 之后重建（那就需要一个 reset 语义，而它现在没有 ——
    // 与其猜一个，不如让调用方明确地失败）。
    if (m_initialized)
    {
        std::fprintf(
            stderr,
            "[renderer] Initialize REFUSED: '%s' is already initialized (shutdown_done=%d). "
            "One Renderer instance corresponds to one device lifetime -- use a new "
            "instance, or Shutdown() this one first.\n",
            m_debug_name ? m_debug_name : "<unnamed>",
            m_shutdown_done ? 1 : 0);
        return false;
    }

    if (desc.device == nullptr)
    {
        std::fprintf(stderr, "[renderer] Initialize: desc.device is null\n");
        return false;
    }

    m_device = desc.device;
    m_debug_name = desc.debug_name;
    m_initialized = true;

    // 【`m_shutdown_done` 与 `m_initialized` 必须一起复位】
    // 上面已经拒绝了"已初始化"的情况，所以这一行今天到不了 ——
    // 但它是**成对语义的一部分**：两个标志描述同一个生命周期，任何
    // 一方单独复位都会造出"已初始化但已收尾"这种矛盾的中间态。
    // 留着它，是为了让下一个改动这个函数的人不必重新推导一遍。
    m_shutdown_done = false;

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
    {
        const std::lock_guard<std::mutex> lock(m_stats_mutex);
        m_stats = FrameStats{};
        m_frame_pipelines.clear();
        // 【M6a-b：材质序列改为每帧清一次】（以前每个 EndPass 清）。
        // 多 pass 之后只有写颜色的 pass 往里追加，否则 depth prepass 的
        // 16 条会污染"发出顺序"的判据。清在帧开始，读在帧结束后。
        m_emitted_materials.clear();
        m_emitted_pipelines.clear();
        m_frame_materials.clear();
    }
}

void Renderer::CountDraw()
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    ++m_stats.draw_calls;
}

void Renderer::CountPipelineSwitch()
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    ++m_stats.pipeline_switches;
}

void Renderer::CountPass()
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    ++m_stats.passes;
}

void Renderer::CountPassPipelineTransition()
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    ++m_stats.pass_pipeline_transitions;
}

void Renderer::CountCulledPass()
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    ++m_stats.culled_passes;
}

void Renderer::CountDeadOutputCulled(uint32_t count)
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    m_stats.culled_dead_output_passes += count;
}

void Renderer::CountBarrier(uint32_t count)
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    m_stats.barrier_count += count;
}

void Renderer::CountDistinctPipeline(RHI::PipelineHandle pipeline)
{
    // 【P2c / M6b 的可证伪注入】只记录前两条不同 PSO，第三条被吞掉。
    // 画面不变（PSO 照常绑定/绘制），但 `distinct_pipelines` 变成 2 ——
    // 场景的 M6b KPI 断言必须失败。用来验证"实例数 ≠ 管线数"这条判据
    // 真的在数，而不只是看起来对。
    constexpr bool kInjectPsoDistinctUnderreport = false;

    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    for (const RHI::PipelineHandle seen : m_frame_pipelines)
    {
        if (seen == pipeline)
        {
            return;
        }
    }
    if constexpr (kInjectPsoDistinctUnderreport)
    {
        if (m_frame_pipelines.size() >= 2)
        {
            return;
        }
    }
    m_frame_pipelines.push_back(pipeline);
    m_stats.distinct_pipelines = static_cast<uint32_t>(m_frame_pipelines.size());
}

void Renderer::CountDistinctMaterial(MaterialHandle material)
{
    const std::lock_guard<std::mutex> lock(m_stats_mutex);
    for (const MaterialHandle seen : m_frame_materials)
    {
        if (seen == material)
        {
            return;
        }
    }
    m_frame_materials.push_back(material);
    m_stats.distinct_materials = static_cast<uint32_t>(m_frame_materials.size());
}

RHI::FrameResult Renderer::EndFrame()
{
    if (!m_initialized)
    {
        RHI::FrameResult not_initialized;
        not_initialized.status = RHI::DeviceStatus::Suspended;
        not_initialized.presented = false;
        return not_initialized;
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

    return m_device->EndFrame();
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
    // set 0 的绑定先记下来，**在 EndPass 里才发** —— 因为 SetBindGroup
    // 要求布局已绑，而布局来自第一个提交的物体。见 PassDesc 里的说明。
    m_pass_frame_bind_group = pass.frame_bind_group;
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
    m_pass_write_color = pass.color_count > 0;
    // 【M6a-b：depth-only pass 用场景注册的 prepass PSO】
    // 没有注册就走材质 PSO 并报出来 —— 静默回退会让"prepass 真的用了
    // 另一条 PSO"这件事消失，而那是本设计的全部收益。
    m_pipeline_override = {};
    if (pass.depth_only)
    {
        if (m_depth_prepass_pipeline.IsValid())
        {
            m_pipeline_override = m_depth_prepass_pipeline;
        }
        else
        {
            std::fprintf(stderr,
                         "[renderer] BeginPass('%s'): depth_only pass but no depth-prepass PSO was "
                         "registered (SetDepthPrepassPipeline). Falling back to the material "
                         "pipeline -- the prepass will NOT save color writes.\n",
                         pass.debug_name ? pass.debug_name : "<unnamed>");
        }
    }
    // 【M6a：pass 数是数据驱动的】每开一个 pass 就 +1；场景探针用它与
    // `FramePacket::pass_count` 对账 —— 两者不等说明消费侧漏掉/多开了 pass。
    // （P3 起移到"确认不被剔除之后"计数，见下面的 RDG 计划。）

    // 【为什么要清空"当前材质"】每个 pass 都是一段新的命令列表状态：
    // `RHI::CommandList` 在开始录制时会清掉自己缓存的布局与 PSO，
    // 所以本层的缓存也必须一起清 —— 否则第二个 pass 的第一条绘制
    // 会因为"与上一个 pass 的材质相同"而被跳过绑定，发出一批
    // **没有管线状态**的绘制命令。
    //
    // 【`m_last_bound_pipeline` 一起清，但 `pipeline_switches` 不清】
    // 前者是"命令列表上现在是什么"，随 pass 归零；后者是本帧的累计量，
    // 由 `BeginFrame` 归零（见那里的说明）。
    m_active_material = {};
    m_last_bound_pipeline = {};

    if (m_command_list == nullptr || !m_command_list->IsRecording())
    {
        // BeginFrame 是唯一应该开始录制的地方。走到这里说明调用方
        // 跳过了它，或者 pass 开在 Begin/End 之外。
        std::fprintf(stderr,
                     "[renderer] BeginPass('%s'): no recording command list\n",
                     pass.debug_name ? pass.debug_name : "<unnamed>");
        return;
    }

    // ── 【P3 / RDG-lite：计划由纯 CPU 的 RenderGraph 给出】──────────
    //
    // 执行侧（本函数）只做两件事：把声明的资源当前状态查出来交给
    // `RenderGraph::BuildPlan`，然后**照计划执行**（发屏障或剔除）。
    // 判定逻辑因此可以在没有 GPU 的地方被断言（`--contract` 的
    // headless 检查），而不是只能靠跑一次场景看画面。
    //
    // before 状态不能靠猜，必须来自 `GetTextureInfo`（后端权威记账）。
    // 旧的手写版本发的屏障数与之一致（Present→RT、深度 Write/Read），
    // 区别是"一个 pass 要什么"现在是一行数据。
    RenderGraph::Resource graph_resources[PassDesc::kMaxResourceDecls];
    RenderGraph::TextureState graph_states[PassDesc::kMaxResourceDecls];
    uint32_t graph_resource_count = 0;
    uint32_t graph_state_count = 0;
    for (uint32_t i = 0; i < pass.resource_count && i < PassDesc::kMaxResourceDecls; ++i)
    {
        const PassDesc::ResourceDecl& decl = pass.resources[i];
        if (!decl.texture.IsValid())
        {
            continue;
        }
        RenderGraph::Resource& resource = graph_resources[graph_resource_count++];
        resource.texture = decl.texture;
        resource.desired = decl.state;
        resource.write = decl.write;

        const RHI::Device::TextureInfo info = m_device->GetTextureInfo(decl.texture);
        RenderGraph::TextureState& state = graph_states[graph_state_count++];
        state.texture = decl.texture;
        state.state = info.is_valid ? info.current_state : RHI::ResourceState::Undefined;
    }
    const RenderGraph::Plan graph_plan =
        RenderGraph::BuildPlan(graph_resources, graph_resource_count, graph_states, graph_state_count);

    m_pass_culled = graph_plan.culled;
    if (m_pass_culled)
    {
        m_pending.clear();
        CountCulledPass();
        // 【只报一次】每帧都打印会让 600 帧的日志淹没真正的问题。
        static bool s_reported_cull = false;
        if (!s_reported_cull)
        {
            s_reported_cull = true;
            std::fprintf(stderr,
                         "[renderer] RDG-lite: pass '%s' has no write declarations -- culled "
                         "(this is expected only for injected read-only passes).\n",
                         pass.debug_name ? pass.debug_name : "<unnamed>");
        }
        // `BeginPass`/`EndPass` 仍成对：调用方在 BeginPass 之后照常
        // Submit，`Submit` 在剔除态下静默丢弃，`EndPass` 直接收尾。
        return;
    }

    // 【M6a：pass 数是数据驱动的】只有**真正执行**的 pass 才计数；
    // 被剔除的 pass 走 `culled_passes`，否则两个概念会混在一个数字里。
    CountPass();

    for (uint32_t i = 0; i < graph_plan.barrier_count; ++i)
    {
        const RenderGraph::Barrier& barrier = graph_plan.barriers[i];
        m_command_list->Transition(barrier.texture, barrier.before, barrier.after);
    }
    CountBarrier(graph_plan.barrier_count);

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
    // 【RDG-lite：被剔除的 pass 不记录绘制】调用方无需特判 ——
    // 剔除是"这个 pass 没有输出"的实现决定，不是调用方要处理的错误。
    if (m_pass_culled)
    {
        return;
    }

    // 只记录。发命令在 EndPass —— 理由见头文件（排序 + 并行化前提）。
    m_pending.push_back(object);
}

bool Renderer::EmitDraw(const RenderObject& object)
{
    const Mesh* mesh = m_meshes.Get(object.mesh);
    if (mesh == nullptr)
    {
        std::fprintf(stderr,
                     "[renderer] draw '%s': stale mesh handle (the slot was recycled or the "
                     "handle was never valid). Draw skipped.\n",
                     object.debug_name ? object.debug_name : "<unnamed>");
        return false;
    }

    // ── 材质（R4c：逐绘制，按需切换）─────────────────────────────
    //
    // 【顺序：材质必须在 push constant 与缓冲之前】
    // 因为 `BindMaterial` 会重新设管线布局，而布局决定 push constant
    // 的范围与描述符的槽位含义。先发 push constant 再换布局，
    // 那批数据就会被按**旧布局**解释。
    const Material* material = BindMaterial(object.material);
    if (material == nullptr)
    {
        std::fprintf(stderr,
                     "[renderer] draw '%s': stale material handle (the slot was recycled or the "
                     "handle was never valid). Draw skipped.\n",
                     object.debug_name ? object.debug_name : "<unnamed>");
        return false;
    }

    // 每 draw 的数据走 push constant。
    //
    // 【为什么世界矩阵走这里而不是每物体的常量缓冲】
    // 见 render_object.hpp 里 `world` 的说明：它每物体都不同，而 set 0
    // 是"每帧"。搬过来之后每物体每 slot 一份 CB 与它的 bind group 全部
    // 消失 —— 顺带把 FramePacket 从 344 KB 压到约 120 KB。
    //
    // 【为什么打包在这里，而不是让调用方填 `DrawConstants`】
    // `DrawConstants` 是**着色器侧的布局**（含 16 字节对齐的补齐）。
    // 让每个场景各自填一次，就是让每个场景各自有机会填错对齐 ——
    // 而那类错误的症状是"矩阵读到了错位的值"，不报错、只是画面不对。
    DrawConstants draw{};
    draw.world = object.world;
    draw.material_index = 0;  // bindless 数组的索引；见 scene_frame.hpp
    m_command_list->SetPushConstants(&draw, sizeof(draw));

    // 【索引缓冲不再有覆盖路径（R4b）】一个网格 = 一份完整几何。
    // 原来那个 `index_buffer_override` 口子避免的重复并不存在 ——
    // 每个 mesh 本来就自带 IB。见 render_object.hpp 里的说明。
    m_command_list->SetVertexBuffer(0, mesh->vertex_buffer);
    m_command_list->SetIndexBuffer(mesh->index_buffer, 0, mesh->index32);

    m_command_list->DrawIndexed(object.index_count, object.first_index, 0);
    CountDraw();
    return true;
}

const Material* Renderer::BindMaterial(MaterialHandle handle)
{
    const Material* material = m_materials.Get(handle);
    if (material == nullptr)
    {
        return nullptr;
    }

    // 【同材质不做任何事 —— 这是这个函数存在的全部意义】
    // 一批提交里连续多个物体用同一种材质时（正常情况就是绝大多数），
    // 这里一次设备调用都不发。所以 `pipeline_switches` 是"实际代价"，
    // 不是"材质引用次数"。
    //
    // 比较用的是句柄相等，而不是 `const Material*` —— 指针比的是**槽位地址**，
    // 而槽位会被回收复用：材质 A 销毁后新材质 B 极可能落在同一个地址上，
    // 于是"指针不同"漏报一次切换、"指针相同"误报成不用切。
    // `Handle` 的相等含 generation，正是为这种情况设计的。
    //
    // 【M6a-b：生效管线可能是 pass 覆盖】depth prepass 里所有物体都用
    // 同一条 depth-only PSO，即使材质交替也不需要 SetPipeline —— 但
    // set 2（材质参数）仍要按材质换。所以提前返回的条件是
    // "材质相同 **且** 生效管线相同"。
    const RHI::PipelineHandle effective_pipeline =
        m_pipeline_override.IsValid() ? m_pipeline_override : material->pipeline;
    if (handle == m_active_material && effective_pipeline == m_last_bound_pipeline)
    {
        return material;
    }

    // ── 三件事必须一起切 ─────────────────────────────────────────
    //
    // 它们的来源是**同一个材质句柄**，所以"layout 是 A 的、PSO 是 B 的"
    // 这种状态在这里无法被写出来。这正是 R4c 把 layout 与 PSO 留在
    // `Material` 里、而不是让 `RenderObject` 分别引用的理由 ——
    // 见 material.hpp 的文件头。
    m_command_list->SetPipelineLayout(material->layout);

    // 只有 PSO **真的换了**才计一次切换：两个材质可以共用同一条 PSO
    // （只有 set 2 的参数不同），那时没有 PSO 切换成本。
    //
    // M6a-b：每个 pass 的**第一次**绑定也算一次切换（命令列表的 PSO
    // 状态在 pass 开头被清空），但它不属于"pass 内部的转移" ——
    // 后者由 `pass_pipeline_transitions` 单独计数，判据关系式是
    // `switches == passes + pass_pipeline_transitions`。
    if (effective_pipeline != m_last_bound_pipeline)
    {
        CountPipelineSwitch();
        if (m_last_bound_pipeline.IsValid())
        {
            CountPassPipelineTransition();
        }
    }
    m_command_list->SetPipeline(effective_pipeline);
    // M6a：本帧去重后的 PSO 集合（第一次见到的才 +1）。它与
    // `pipeline_switches` 是两个不同的量：一个是"用了多少种"，一个是"换了几次"。
    CountDistinctPipeline(effective_pipeline);
    // M6b：材质实例去重计数。它与 distinct_pipelines 一起证明
    // "16 个实例共享 2 条管线"这个形状 —— 实例切换不产生管线切换。
    CountDistinctMaterial(handle);

    // ── set 2：每材质的参数 ──────────────────────────────────────
    //
    // **可以为空** —— 一个只靠 push constant 或顶点色着色的材质没有参数。
    //
    // 【为什么它也必须在这里重绑，而不是只在 pass 开头绑一次】
    // 因为它是**每材质**的。漏掉这一步的症状是"第二个材质拿着第一个
    // 材质的参数在绘制" —— 不报错、只是画面用了别人的数据。
    // R4c 的注入验证就是针对这一条（见提交说明）。
    if (material->material_bind_group.IsValid())
    {
        m_command_list->SetBindGroup(RHI::BindingSetSlot::kMaterial, material->material_bind_group);
    }

    // ── set 0：每帧的绑定 ────────────────────────────────────────
    //
    // 【为什么它在这里，而不是在 `EndPass` 里"绑一次"】
    // 因为它必须排在 `SetPipelineLayout` **之后**：
    //   * Vulkan：`vkCmdBindDescriptorSets` 会校验当前管线布局是否兼容，
    //     布局为空时报 VUID-vkCmdDrawIndexed-None-08600。
    //   * D3D12 ：**不报错**。描述符表落到哪个 root parameter 由布局的
    //     映射决定，没有布局时那次 `SetBindGroup` 被**静默吞掉** ——
    //     症状是 set 0 根本没绑上，`view_proj` 全是垃圾、几何被裁光。
    //
    // 放在这里，这个顺序是**结构上保证**的：布局是本函数第一句设的。
    // 曾经它放在 `EndPass` 的循环之前"绑一次"，而那个写法依赖
    // "循环前一定有人先设过布局"这条**靠调用顺序维持**的前提 ——
    // 一次搬迁就把那个前提弄丢了（见提交说明里那次排查）。
    //
    // 【为什么每切一次材质都重绑是安全的、而且不浪费】
    // 一是因为便宜的只有同材质时的提前返回 —— 本函数在材质未变时
    // 直接 return，根本走不到这里；二是两个材质共用同一条布局，
    // 所以这次重绑是幂等的。
    //
    // 【代价说清楚】布局不同的材质出现时，set 0 的内容本身也要跟着换
    // （不同的 BindGroup），那时这里要改成按布局选 set 0 的绑定。
    // 现在只有一个 `m_pass_frame_bind_group`，所以它只对共用布局成立。
    if (m_pass_frame_bind_group.IsValid())
    {
        m_command_list->SetBindGroup(RHI::BindingSetSlot::kFrame, m_pass_frame_bind_group);
    }

    m_active_material = handle;
    m_last_bound_pipeline = effective_pipeline;
    return material;
}

void Renderer::EndPass()
{
    if (!m_in_pass)
    {
        return;
    }
    m_in_pass = false;

    // 【RDG-lite：被剔除的 pass 连 EndRenderPass 都不发】它没有
    // BeginRenderPass 与之配对 —— 在这里统一早退，调用方的成对调用
    // 语义保持不变。
    if (m_pass_culled)
    {
        m_pass_culled = false;
        m_pending.clear();
        return;
    }

    if (m_command_list == nullptr || !m_command_list->IsRecording())
    {
        m_pending.clear();
        return;
    }

    // ── 排序（R2）：**发命令之前，只做一次** ─────────────────────
    //
    // 【为什么必须在这里，而不是在 `Submit` 时按序插入】
    // 因为排序要看到**全部**物体才知道怎么排。`Submit` 是一条一条来的，
    // 那时没有全局视野；而 `EndPass` 是"这一批已经齐了"的唯一时刻。
    // 这也是提案 §3 把排序放在 `EndPass` 的理由。
    //
    // 【为什么它不破坏渲染线程的设计】
    // 排序发生在 `EndPass`，而那已经是**消费侧**了（packet 已经发布到
    // 队列、生产方不再碰它）。生产侧的 `BuildPacket` 只负责填内容、
    // 不做任何重排 —— 所以"生产方需要看到排序结果"这件事不会发生。
    //
    // 【稳定排序，而且"稳定"是语义的一部分，不是实现细节】
    // 两个物体 `sort_key` 与管线都相同时**必须保持提交顺序**：
    // 半透明物体之间、以及同材质但故意分层绘制的物体之间，
    // 顺序就是语义。`std::stable_sort` 保证这一点，而 `std::sort` 不保证。
    //
    // 【但这一条目前没有判据，别以为它被验过了】
    // 实测：把 `stable_sort` 换成 `sort`，**像素签名与切换次数全都不变**，
    // 两后端照常 exit 0。原因是 `--scene` 里没有任何两个物体
    // `(sort_key, pipeline)` 同时相同 —— 于是"稳定"与"不稳定"的差别
    // 无从体现。这不是"验过了没问题"，而是**没有可证伪它的场景**。
    // 要让这条成立，需要一个"同键但顺序有语义"的用例（例如两条
    // sort_key 相同的半透明面）。在它出现之前，`stable_sort` 是
    // 一条**靠代码审查而不是靠断言**维持的不变量。
    //
    // 【为什么次键是管线而不是材质句柄】
    // 句柄的下标是**分配顺序**，与"切换的代价"无关：两个材质可能共用
    // 同一条 PSO（只有 set 2 不同），那时它们之间切换是**不要钱**的。
    // 按管线排，才能保证"同一条 PSO 的绘制一定相邻"——
    // 而 `pipeline_switches` 数的正是管线变化，于是这两件事在这里对齐了。
    //
    // 【代价说清楚】每次 `EndPass` 一次 `O(n log n)`，每个被比较的物体
    // 一次材质查表。`--scene` 是 16 个物体、每帧一次 —— 可忽略。
    // 真正需要"先按管线分桶、再避免重复查表"的规模是几万个绘制，
    // 而那时该换的是这套数据结构本身，不是在这里多加一层缓存。
    {
        const auto pipeline_index = [this](MaterialHandle h)
        {
            const Material* m = m_materials.Get(h);
            // 取不到（失效句柄）时给一个**最大的**下标，让它排到最后。
            // 不能给 0 —— 那会让一个失效材质插到所有有效绘制前面，
            // 而 `EmitDraw` 到那时才发现它无效并跳过，排序就白做一次。
            return (m != nullptr) ? m->pipeline.index : kSortLastPipelineIndex;
        };

        std::stable_sort(m_pending.begin(),
                         m_pending.end(),
                         [&pipeline_index](const RenderObject& a, const RenderObject& b)
                         {
                             if (a.sort_key != b.sort_key)
                             {
                                 return a.sort_key < b.sort_key;
                             }
                             return pipeline_index(a.material) < pipeline_index(b.material);
                         });
    }

    // ── 材质：**逐绘制**（R4c）────────────────────────────────────
    //
    // 【这里原来是什么，以及为什么变了】
    // R4b 的写法是"取 `m_pending.front()` 的材质，整个 pass 设一次" ——
    // 那在"只有一种材质"时是唯一正确的答案，所以看起来不需要改。
    // 但它把"管线状态"与"批次的第一个物体"绑在了一起：一个 pass 里
    // 只要出现第二种材质，后面的物体就会**穿着别人的管线**被画出来。
    //
    // 现在这件事整个搬进 `BindMaterial`，由每次 `EmitDraw` 按需触发。
    // 而上面那一步排序让 `BindMaterial` 的提前返回命中率变高 ——
    // **"切换次数下降"就是排序的全部收益，没有别的。**
    //
    // 【set 0 也一起搬走了】理由见 `BindMaterial` 里的说明：
    // 它必须排在 `SetPipelineLayout` 之后，而布局是那里设的。
    // 【为什么在这里收集"发出顺序"而不是让调用方自己推】
    // 排序之后提交顺序 != 发出顺序，而 `pipeline_switches` 由后者决定。
    // 见 `GetEmittedMaterialOrder` 的说明。
    // 【M6a-b：只有写颜色的 pass 才记录"发出顺序"】
    // depth prepass 也发绘制，但它与材质排序的收益无关（所有物体用同一条
    // depth-only PSO），把它记进来会让"emitted transitions < submitted"
    // 这条排序判据被 prepass 的 16 条污染。记录范围与判据关心的范围一致。
    for (const RenderObject& object : m_pending)
    {
        if (EmitDraw(object) && m_pass_write_color)
        {
            m_emitted_materials.push_back(object.material);
            // EmitDraw 之后命令列表上生效的就是刚绑的那条管线
            // （depth prepass 是 override，主通道是材质管线）。
            m_emitted_pipelines.push_back(m_last_bound_pipeline);
        }
    }

    m_pending.clear();

    // ── 【P2 / M6a：EndPass 拥有 EndRenderPass】────────────────────
    //
    // 【为什么这不再是调用方的事】M6a 之前一帧只有一个 pass，而回读
    // 拷贝必须发生在 pass 外 —— 于是"什么时候 EndRenderPass"被留给了
    // 场景代码（`RenderOnce`）。多 pass 之后这个组织方式不成立：
    // 每开一个 pass 就必须配一个 EndRenderPass，而 `BeginPass` 的
    // 对称点**只能是 `EndPass`**。让调用方记得调它，就是让"漏掉一次"
    // 变成静默错误（Vulkan 校验层会报，D3D12 可能不报）。
    //
    // 回读路径没有变：`RenderOnce` 在**所有** pass 结束之后才发拷贝，
    // 而那时最后一个 EndPass 已经关掉了 pass。
    m_command_list->EndRenderPass();
}

// ─────────────────────────────────────────────────────────────────────
// 资源
// ─────────────────────────────────────────────────────────────────────

MeshHandle Renderer::CreateMesh(RHI::Device& device, const MeshDesc& desc)
{
    return m_meshes.Create(device, desc);
}

bool Renderer::IsMeshValid(MeshHandle handle) const
{
    // 【为什么只回一个 bool，而不是 `const Mesh*`】
    // 见头文件里的说明：`Mesh` 里带着两个 `RHI::BufferHandle`，那是渲染器
    // 发绘制命令时读的东西，不该成为应用层可达的 API。
    //
    // 实现上仍然走池的 `Get`（它做 index + generation 两项校验，
    // 正是"悬垂句柄可检测"那条设计的落点），但**只把"在不在"带出去**。
    return m_meshes.Get(handle) != nullptr;
}

void Renderer::DestroyMesh(RHI::Device& device, MeshHandle handle)
{
    m_meshes.Destroy(device, handle);
}

MaterialHandle Renderer::CreateMaterial(const MaterialDesc& desc)
{
    return m_materials.Create(desc);
}

const Material* Renderer::GetMaterial(MaterialHandle handle) const
{
    return m_materials.Get(handle);
}

void Renderer::DestroyMaterial(MaterialHandle handle)
{
    m_materials.Destroy(handle);
}

}  // namespace Daedalus::Renderer
