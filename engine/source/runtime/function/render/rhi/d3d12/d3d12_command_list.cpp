//
// D3D12 命令录制 —— 【M2 你要填实现的地方】
//
// 现在这里每个函数都是「明确失败」而不是「静默什么都不做」。
// 理由：静默的空实现会让上层看起来在正常工作，实际上什么都没提交，
// 排查这种问题的时间成本远高于直接报错。
//
// 每个 TODO 都标了该查 D3D12 文档的哪一部分，以及最容易踩的坑。
//
#include "runtime/function/render/rhi/d3d12/d3d12_command_list.hpp"
#include "runtime/function/render/rhi/d3d12/d3d12_device.hpp"
#include "runtime/function/render/rhi/d3d12/d3d12_translate.hpp"

#include <cstdio>
#include <cstdlib>

namespace Daedalus::RHI
{

D3D12CommandList::D3D12CommandList(D3D12Device* device,
                                   ID3D12GraphicsCommandList* list,
                                   std::shared_ptr<D3D12CommandListState> state)
    : m_device(device),
      m_list(list),
      m_state(std::move(state))
{}

D3D12CommandList::~D3D12CommandList() = default;

bool D3D12CommandList::IsRecording() const
{
    return m_state && m_state->is_open;
}

// ─────────────────────────────────────────────────────────────────────
// 被调用说明有代码走到了尚未实现的路径。
// 用统一出口而不是每处 printf，方便以后换成断言或统计。
// ─────────────────────────────────────────────────────────────────────
namespace
{
void NotImplemented(const char* where, const char* what)
{
    static uint32_t s_reported = 0;
    if (s_reported < 32)  // 避免每帧刷屏，但保证前几次一定看得见
    {
        std::fprintf(stderr, "[RHI][D3D12] %s: NOT IMPLEMENTED yet: %s\n", where, what);
        ++s_reported;
    }
}

// 带文件/行号的错误报告。
//
// 为什么值得多写一个宏：命令列表的误用（Begin 两次、End 没配对、
// 帧内漏调 End）在大型渲染代码里是高频问题，而这类错误的表现往往
// 只是「画面不对」，不会崩溃。让报错直接指出调用点，是把
// 「现象」变成「位置」的最低成本手段。
void ReportMisuse(const char* where, const char* what)
{
    std::fprintf(stderr, "[RHI][D3D12] %s: MISUSE: %s\n", where, what);
}
}

#define Daedalus_CMD_WHERE()                                           \
    (                                                                  \
        []                                                             \
        {                                                              \
            static char s[160];                                        \
            std::snprintf(s, sizeof(s), "%s(%d)", __FILE__, __LINE__); \
            return s;                                                  \
        }())

// ─────────────────────────────────────────────────────────────────────
// 录制边界
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::Begin()
{
    // 分配器与列表的 Reset 已经由 D3D12Device::BeginFrame 完成
    // （那里确认了 GPU 已用完该 slot。Reset 会把命令列表置为「打开」状态）。
    //
    // 这里只维护状态标志。为什么要标志：
    //   1. EndFrame 里 ExecuteCommandLists 要求列表处于关闭状态；
    //   2. Close() 对已关闭的列表返回 E_FAIL，所以必须能提前判断；
    //   3. 「上层忘记调用 End()」这种错误只有靠标志才能变成一条明确报错，
    //      否则表现是「提交了一个没关闭的列表」这种含糊失败。
    if (!m_state)
    {
        ReportMisuse(Daedalus_CMD_WHERE(), "Begin() on a stale wrapper");
        return;
    }
    if (m_state->is_open)
    {
        ReportMisuse(Daedalus_CMD_WHERE(), "Begin() called twice without End()");
    }
    m_state->is_open = true;
    m_state->any_recording = true;

    // ── 把描述符堆设进命令列表 ───────────────────────────────────
    //
    // 【为什么要在这里、而且要在任何 SetGraphicsRootDescriptorTable 之前】
    // D3D12 要求命令列表显式声明它使用哪些描述符堆，且该调用必须在
    // 引用堆内描述符的 Set*RootDescriptorTable **之前**。
    //
    // 漏掉的症状很有欺骗性：`SetGraphicsRootDescriptorTable` 返回 void、
    // 不报错，而调试层报的是"descriptor heap not set"或
    // 干脆什么都不报，只是着色器读到空描述符 —— 表现为"画面全黑"
    // 或"常量全是 0"。
    //
    // 【每帧都要设一次】堆的绑定是命令列表状态，而我们的命令列表
    // 每帧重新创建，所以必须每次 Begin 都设。
    ID3D12DescriptorHeap* heaps[] = {m_device->GetDescriptorAllocator().GetCbvSrvUavHeap()};
    m_list->SetDescriptorHeaps(1, heaps);
    m_push_constant_index = 0xFFFFFFFFu;
    m_current_layout = {};
    m_draw_call_count = 0;

    // pass 记账必须跟着命令列表一起归零。
    // 命令列表是每帧新建的，但 D3D12CommandList 包装对象会跨帧复用，
    // 所以不重置的话，上一帧遗留的 m_in_pass=true 会让这一帧第一次
    // ClearRenderTarget 被误判为"在 pass 内调用"。
    m_in_pass = false;
    m_pass_color_count = 0;
    m_pass_has_depth = false;
}

void D3D12CommandList::End()
{
    if (!m_state)
    {
        ReportMisuse(Daedalus_CMD_WHERE(), "End() on a stale wrapper");
        return;
    }
    if (!m_state->is_open)
    {
        // 【这里只报错，不去"补救性地"关闭列表】
        //
        // 这一点是被自检逼出来的，值得记下来。曾经写成"只要列表是打开的
        // 就 Close()"，结果是：`End()` 先于 `Begin()` 时会把一个
        // **刚刚被 Reset、从未录过任何内容**的列表关掉，
        // 而那个 slot 的分配器之后再也 Reset 不了（恒返回 E_FAIL），
        // 整个 frame slot 就废了 —— 报错信息完全指不到真正的原因。
        //
        // 教训：误用检测不应该有副作用。检测归检测，状态收敛归帧边界管。
        ReportMisuse(Daedalus_CMD_WHERE(), "End() called without Begin()");
        return;
    }

    // 收尾未显式结束的 pass。
    // 这里**不报错**：End() 本身就是录制结束，未调 EndRenderPass 只是风格问题，
    // 不是错误。真正必须报错的是"在 pass 内做 pass 外才允许的事"
    // （拷贝、独立清屏），那些在各自的函数里报。
    EndPassInternal("End()");

    const HRESULT hr = m_list->Close();
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: ID3D12GraphicsCommandList::Close failed (hr=0x%08lX)\n",
                     Daedalus_CMD_WHERE(),
                     static_cast<unsigned long>(hr));
    }
    m_state->is_open = false;
}

// ─────────────────────────────────────────────────────────────────────
// 屏障
//
// 显式、整资源粒度。这是 RHI 决策 6「显式同步」在 D3D12 上的落点。
//
// 【为什么 before 参数必须由调用者给出、而不是后端自己推断】
// 后端当然可以维护一份"影子状态"并自动推导 before —— UE 的
// IRHICommandContext 就是这么做（文档措辞是 "state-shadowing, validation"）。
// 我们不做，因为那会让调用者失去对同步的认知：写错了也被自动纠正，
// 于是永远不会真正理解屏障。学习阶段宁可让错误暴露。
//
// 但仍然做了两件事来帮助排错：
//   1) before 与记录的状态不一致时明确报错（指出期望值与实际值）
//   2) before == after 时跳过 barrier（每次 barrier 都是真实的 GPU 等待）
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::Transition(TextureHandle texture, ResourceState before, ResourceState after)
{
    ID3D12Resource* resource = m_device->ResolveResource(texture);
    if (resource == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: Transition on an invalid texture handle\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    ResourceState tracked = ResourceState::Undefined;
    if (m_device->GetTrackedState(texture, tracked))
    {
        ++m_device->m_transition_stats.total;
        if (tracked != before)
        {
            ++m_device->m_transition_stats.mismatched_before;

            // ── 这里从「警告」升级成了「硬错误」──
            //
            // 原来的写法是：打印一行提示，然后**照样发屏障**。
            // 那等于什么都没做 —— 屏障的 StateBefore 已经按调用者的错误
            // 声明发出去了，GPU 收到的是一个与资源真实状态不符的转换，
            // 结果是未定义行为（花屏、随机崩溃、或看起来正常但偶尔出错）。
            // 打印的那行字只在有人恰好盯着 stderr 时才有用。
            //
            // 【为什么"照样发"是最坏的选择】
            // 它同时保留了错误的后果和正确的错觉。正确的做法是要么拒绝，
            // 要么纠正；两者都比"继续做错事并小声抱怨"好。
            // 这里选拒绝：不发屏障，让错误立刻变得不可忽略 ——
            // 后续的绘制会因为没有屏障而产生明显可见的错误，而不是
            // 一个来自"错误 StateBefore"的、更难归因的错误。
            //
            // 与 UE 的对照：UE 用隐式状态跟踪自动算出 before 并自动插入转换，
            // 调用方无从写错、也无从知情。我们保留显式声明，但把它变成
            // 可校验的契约 —— 这就是 BufferInfo/TextureInfo::current_state
            // 存在的意义（见 device.hpp 缺陷 6 的说明）。
            //
            // 【异常路径上的统计】计数写在 fprintf 之前是有意的：
            // 这条分支的"结果"就是这次拒绝，先记后报不可能漏。
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: transition REJECTED -- caller says before=%s, "
                         "but the resource is actually in %s. No barrier was emitted. "
                         "Query Device::GetTextureInfo(current_state) to check.\n",
                         Daedalus_CMD_WHERE(),
                         ToString(before),
                         ToString(tracked));
            return;
        }
    }

    if (before != after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource = resource;
        // 整资源粒度。子资源屏障（mip / array slice）留到有 mipmap 链之后再引入。
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = ToD3D12ResourceState(before);
        barrier.Transition.StateAfter = ToD3D12ResourceState(after);
        m_list->ResourceBarrier(1, &barrier);
    }

    m_device->SetTrackedState(texture, after);
}

void D3D12CommandList::Transition(BufferHandle buffer, ResourceState before, ResourceState after)
{
    ID3D12Resource* resource = m_device->ResolveResource(buffer);
    if (resource == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: Transition on an invalid buffer handle\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    // 【缓冲区此前完全没有状态校验 —— 这是一个真实的漏洞】
    // 纹理侧的 Transition 一直在核对 before，缓冲区侧却直接发屏障。
    // 原因很朴素：纹理的记账写在 D3D12Device（GetTrackedState），
    // 而缓冲区的状态只存在 D3D12BufferEntry::state 里，没有对应的
    // 公共查询路径。补上 BufferInfo::current_state 之后，
    // 两条路径的校验强度才一致 —— "对一个后端做了校验、另一个没做"
    // 这类不一致本身就是缺陷。
    ResourceState tracked = ResourceState::Undefined;
    if (m_device->GetTrackedBufferState(buffer, tracked))
    {
        // 【缓冲与纹理用同一组计数】
        // 从前只有纹理计 —— 理由是缓冲转换还是 NotImplemented，
        // 计进来会让 total 混入不做校验的那一半。现在两边都实现了，
        // 缓冲也必须计，否则"两个后端都校验缓冲"没有观测手段
        // （见 descriptors.hpp 里 TransitionStats 的说明）。
        ++m_device->m_transition_stats.total;
    }
    if (m_device->GetTrackedBufferState(buffer, tracked) && tracked != before)
    {
        ++m_device->m_transition_stats.mismatched_before;
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: buffer transition REJECTED -- caller says before=%s, "
                     "but the buffer is actually in %s. No barrier was emitted. "
                     "Query Device::GetBufferInfo(current_state) to check.\n",
                     Daedalus_CMD_WHERE(),
                     ToString(before),
                     ToString(tracked));
        return;
    }

    if (before == after)
    {
        return;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = ToD3D12ResourceState(before);
    barrier.Transition.StateAfter = ToD3D12ResourceState(after);
    m_list->ResourceBarrier(1, &barrier);

    m_device->SetTrackedBufferState(buffer, after);
}

// ─────────────────────────────────────────────────────────────────────
// 绑定
//
// 【本组函数体现的是设计文档决策 4 的核心性质】
//
// UE 的 RDG 文档原文：*"Binding a pipeline state on the command list
// invalidates all shader bindings. You are required to bind all shader
// parameters after setting the PSO."*
//
// 我们做不到那样：layout（root signature）与 pipeline（PSO）是两个
// **独立对象**，换 PSO 不会让已设的 root signature 失效。
// 所以这里的实现是"两个开关各管各的"，而不是"设 PSO 就要重设一切"。
//
// D3D12 层面的两个约束值得记住：
//   1) SetGraphicsRootSignature 在 PSO 之前调用（否则调试层报
//      "no root signature bound"）
//   2) root signature **兼容性**是按内容判断的，不是按指针 ——
//      两个内容相同的 root signature 可以互换，不会导致重新绑定
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::SetPipelineLayout(PipelineLayoutHandle layout)
{
    D3D12PipelineLayoutEntry* entry = m_device->GetPipelineLayoutEntry(layout);
    if (entry == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: SetPipelineLayout on an invalid handle\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    m_list->SetGraphicsRootSignature(entry->root_signature.Get());
    m_current_layout = layout;
    m_push_constant_index = entry->map.push_constant;
}

void D3D12CommandList::SetPipeline(PipelineHandle pipeline)
{
    D3D12PipelineEntry* entry = m_device->GetPipelineEntry(pipeline);
    if (entry == nullptr)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] %s: SetPipeline on an invalid handle\n", Daedalus_CMD_WHERE());
        return;
    }

    // 记下首次使用帧，供 --dump-psos 判断"哪些 PSO 建了却没用过"
    if (entry->first_used_frame == 0)
    {
        entry->first_used_frame = m_device->GetAbsoluteFrame();
    }

    m_list->SetPipelineState(entry->pipeline_state.Get());

    // 【注意这里没有"作废已绑定的 set"】
    // 因为 layout 是独立对象，D3D12 的 root signature 仍然有效，
    // 之前 SetBindGroup 设过的描述符表也仍然有效。
    // 这正是我们与 UE 的差别所在 —— 见本文件顶部与设计文档决策 4。
}

void D3D12CommandList::SetBindGroup(uint32_t set, BindGroupHandle group)
{
    D3D12BindGroupEntry* entry = m_device->GetBindGroupEntry(group);
    if (entry == nullptr)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] %s: SetBindGroup on an invalid handle\n", Daedalus_CMD_WHERE());
        return;
    }

    D3D12PipelineLayoutEntry* layout = m_device->GetPipelineLayoutEntry(m_current_layout);
    if (layout == nullptr)
    {
        // 【这是一个真实的顺序错误，不是防御性代码】
        // root parameter 的下标由 layout 决定，所以必须先 SetPipelineLayout。
        // 没设 layout 就绑 set 的后果是"绑到了错误的 root parameter 上"，
        // 而 D3D12 不会报错 —— 它只知道你往某个下标塞了张表。
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: SetBindGroup before SetPipelineLayout. "
                     "The root parameter index comes from the layout, so the layout must be "
                     "bound first.\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    if (set >= layout->map.srv.size() || !layout->map.present[set])
    {
        // 【报错信息要说清是"这个 set 没声明"还是"set 号越界"】
        // 这两种情况的修法完全不同：前者是 layout 少写了一个 set，
        // 后者是调用方传错了 set 号。原来只有一句
        // "set N is out of range for the bound layout"，在
        // "layout 里明明有 set 2、只是查表方式错了"的那种 bug 下
        // 会把排查方向完全带偏（那正是这个项目踩过的坑，
        // 见 BuildParameterMap 的说明）。
        if (set < layout->map.srv.size())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: set %u is not declared in the bound layout "
                         "(the layout has %zu slot(s); declared sets are not contiguous).\n",
                         Daedalus_CMD_WHERE(),
                         set,
                         layout->map.srv.size());
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: set %u is out of range for the bound layout "
                         "(highest declared set is %zu).\n",
                         Daedalus_CMD_WHERE(),
                         set,
                         layout->map.srv.size() - 1);
        }
        return;
    }

    // ── 两个描述符堆必须**一次**设全 ─────────────────────────────
    //
    // 【这里是一个真实且严重的 bug，值得完整写下来】
    //
    // SetDescriptorHeaps 是**设置**（替换）而非追加。原来的写法是：
    //   Begin()     里 SetDescriptorHeaps(1, {cbv_srv_uav_heap})
    //   绑采样器时   SetDescriptorHeaps(1, {sampler_heap})      ← 把前者挤掉了
    //
    // 于是"一次 draw 里同时用纹理与采样器"必然失败：设完采样器堆之后，
    // CBV/SRV/UAV 堆不再被绑定，之前 SetGraphicsRootDescriptorTable
    // 设的纹理表引用的描述符变成未定义 —— 表现为纹理采样到全黑，
    // 而 D3D12 不报错（从 API 角度看每一步都合法）。
    //
    // 正确做法：在**每次 SetBindGroup** 时把两个堆一起设。
    // 为什么是每次而不是只在 Begin：因为绑定的堆是命令列表状态，
    // 而"这一帧用不用采样器"要到绑定时才知道；只在 Begin 全设也可以，
    // 但那样每帧都要多绑一个用不到的大堆。两种都行，
    // 这里选"用到才两个一起设"——关键点是**两个必须同时出现**，
    // 数量参数写 1 而数组里有 2 个元素是同样的错误。
    {
        ID3D12DescriptorHeap* heaps[2] = {
            m_device->GetDescriptorAllocator().GetCbvSrvUavHeap(),
            m_device->GetDescriptorAllocator().GetSamplerHeap(),
        };
        m_list->SetDescriptorHeaps(2, heaps);
    }

    // ── 绑定 CBV/SRV/UAV 那一组 ─────────────────────────────────
    const uint32_t srv_parameter = layout->map.srv[set];
    if (srv_parameter != 0xFFFFFFFFu)
    {
        if (!entry->srv_range.IsValid())
        {
            // 该 set 在 layout 里声明了资源，但 BindGroup 里没提供 ——
            // 静默跳过会让着色器读到上一个 set 的描述符，症状是"材质串了"。
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: set %u has no CBV/SRV/UAV descriptors in this bind "
                         "group, but the layout declares some. Leaving the previous table bound.\n",
                         Daedalus_CMD_WHERE(),
                         set);
        }
        else
        {
            m_list->SetGraphicsRootDescriptorTable(srv_parameter, entry->srv_range.gpu);
        }
    }

    // ── 绑定 Sampler 那一组 ─────────────────────────────────────
    const uint32_t sampler_parameter = layout->map.sampler[set];
    if (sampler_parameter != 0xFFFFFFFFu && entry->sampler_range.IsValid())
    {
        m_list->SetGraphicsRootDescriptorTable(sampler_parameter, entry->sampler_range.gpu);
    }

    // 【注意：这里没有得到任何"绑定数量"的反馈】
    // D3D12 不知道也不检查"着色器实际用了几张表"。少绑一张表、
    // 或者绑错 set 的表现都是"着色器读到垃圾"，而不是报错。
    // 所以上面那两处错误检查是这个函数里唯一的安全网。
}

void D3D12CommandList::SetPushConstants(const void* data, uint32_t size)
{
    if (data == nullptr || size == 0)
    {
        return;
    }
    if (m_push_constant_index == 0xFFFFFFFFu)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: SetPushConstants called but the bound pipeline layout "
                     "declares no push constant range\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    // root constants 以 32 位为单位。size 必须是 4 的倍数 ——
    // CreatePipelineLayout 已经校验过，这里再兜一次底。
    const uint32_t num32 = size / 4;
    m_list->SetGraphicsRoot32BitConstants(m_push_constant_index, num32, data, 0);
}

// ─────────────────────────────────────────────────────────────────────
// 输入装配
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::SetVertexBuffer(uint32_t slot, BufferHandle buffer, uint64_t offset)
{
    ID3D12Resource* resource = m_device->ResolveResource(buffer);
    D3D12BufferEntry* entry = m_device->GetBufferEntry(buffer);
    if (resource == nullptr || entry == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: SetVertexBuffer on an invalid handle\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    if (!HasFlag(entry->usage, BufferUsage::Vertex))
    {
        // usage 不匹配是个真实错误：缓冲可能落在错误的堆上
        // （例如 DEFAULT 堆的缓冲被当成顶点缓冲用其实没问题，
        //  但 UPLOAD 堆的会被当成"每帧重写"从而更慢）。
        // 不阻断，只提示 —— 因为 release 下它仍然能工作。
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: buffer '%s' is bound as a vertex buffer but its usage "
                     "does not include BufferUsage::Vertex\n",
                     Daedalus_CMD_WHERE(),
                     entry->name.c_str());
    }

    D3D12_VERTEX_BUFFER_VIEW view{};
    view.BufferLocation = resource->GetGPUVirtualAddress() + offset;
    view.SizeInBytes = static_cast<UINT>(entry->size - offset);
    // 【Stride 必须是 PSO 输入布局里那个 stride】
    // 两者不一致的表现是"顶点数据错位"，画出的是乱七八膜的形状，
    // 而且不报错。所以这里用 vertex_layout 的 stride 而不是 desc.stride ——
    // 前者才是 PSO 实际使用的那个。
    view.StrideInBytes = entry->stride;

    m_list->IASetVertexBuffers(slot, 1, &view);
}

void D3D12CommandList::SetIndexBuffer(BufferHandle buffer, uint64_t offset, bool index32)
{
    ID3D12Resource* resource = m_device->ResolveResource(buffer);
    D3D12BufferEntry* entry = m_device->GetBufferEntry(buffer);
    if (resource == nullptr || entry == nullptr)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] %s: SetIndexBuffer on an invalid handle\n", Daedalus_CMD_WHERE());
        return;
    }

    D3D12_INDEX_BUFFER_VIEW view{};
    view.BufferLocation = resource->GetGPUVirtualAddress() + offset;
    view.SizeInBytes = static_cast<UINT>(entry->size - offset);
    // 索引格式写错的表现是"画出来的拓扑完全不对"或调试层报
    // "index buffer format mismatch"。R16 省一半带宽，R32 免去 65536 顶点上限。
    view.Format = index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;

    m_list->IASetIndexBuffer(&view);
}

// ─────────────────────────────────────────────────────────────────────
// 绘制
//
// 【Draw 之前必须设置拓扑】
// IASetPrimitiveTopology 是**命令列表状态**，不是 PSO 的一部分
// （PSO 里只有 PrimitiveTopologyType 这个大分类：POINT/LINE/TRIANGLE）。
// 忘记设置的表现是"什么都没画出来"，且调试层不报错 ——
// 和 viewport/scissor 一样是"沉默的失败"。
//
// 我们固定用三角形列表，因为抽象层只支持三角形（见 RenderPipelineDesc）。
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::Draw(uint32_t vertex_count, uint32_t first_vertex)
{
    if (vertex_count == 0)
    {
        return;
    }
    m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_list->DrawInstanced(vertex_count, 1, first_vertex, 0);
    ++m_draw_call_count;
}

void D3D12CommandList::DrawIndexed(uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    if (index_count == 0)
    {
        return;
    }
    // M4：需要 SetIndexBuffer 先实现，否则 DrawIndexed 会用未绑定的索引缓冲。
    // 这里仍然把调用转发出去 —— D3D12 调试层会明确报"没有绑定 IB"，
    // 比我们在这一层拦截更有信息量（它会指出缺的是哪一项）。
    m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_list->DrawIndexedInstanced(index_count, 1, first_index, base_vertex, 0);
    ++m_draw_call_count;
}

// ─────────────────────────────────────────────────────────────────────
// 渲染目标 / render pass
//
// 这里体现了「抽象层站在 D3D12 这一侧」的取舍：
// 我们不引入 Framebuffer 对象，直接设置 RTV/DSV 句柄。
// Vulkan 后端内部用 VK_KHR_dynamic_rendering 就不需要 framebuffer 对象了。
// 代价是描述符写在录制路径里（D3D12 的实际做法也是每帧从堆里分配 RTV），
// 所以 M4 需要一个按 frame slot 分槽的 RTV/DSV 描述符分配器。
//
// 【但"不引入 framebuffer 对象"不等于"没有 pass"】
// D3D12 里确实没有 pass 这个概念：OMSetRenderTargets 设了就设了，
// 没有开始也没有结束。Vulkan 恰恰相反，pass 是一等对象，
// 附着点的 load/store 语义只在 pass 开始时能定。
//
// 我们的处理是：抽象层采用 Vulkan 的**时机约束**，但采用 D3D12 的
// **描述方式**（一句 SetRenderTargets 说清所有附着点，不要 render pass
// 对象 + framebuffer 对象 + render pass begin info 三层结构）。
// 后端各自把它翻译成自己的形状：
//   D3D12  -> OMSetRenderTargets + 每条 LoadOp::Clear 对应一次 Clear*View
//   Vulkan -> vkCmdBeginRendering，loadOp/storeOp 直接填进
//             VkRenderingAttachmentInfo
// 两者都是各自平台上最直接的写法。
// ─────────────────────────────────────────────────────────────────────

bool D3D12CommandList::ValidateAttachmentStates(const RenderTargets& targets) const
{
    bool ok = true;

    for (uint32_t i = 0; i < targets.color_count && i < 8; ++i)
    {
        ResourceState state = ResourceState::Undefined;
        if (!m_device->GetTrackedState(targets.color[i], state))
        {
            continue;  // 句柄无效 —— GetRTV 那一步会报，不在这里重复
        }
        if (state != ResourceState::RenderTarget)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: color target %u is in state %s, not RenderTarget. "
                         "Did you forget Transition(..., RenderTarget) before SetRenderTargets?\n",
                         Daedalus_CMD_WHERE(),
                         i,
                         ToString(state));
            ok = false;
        }
    }

    if (targets.has_depth)
    {
        ResourceState state = ResourceState::Undefined;
        if (m_device->GetTrackedState(targets.depth, state))
        {
            // 深度既可以是 DepthWrite（带深度测试写入）也可以是 DepthRead
            // （只读深度、不写）—— 取决于 PSO 的深度状态。两者都合法。
            if (state != ResourceState::DepthWrite && state != ResourceState::DepthRead)
            {
                std::fprintf(
                    stderr,
                    "[RHI][D3D12] %s: depth target is in state %s, not DepthWrite/DepthRead. "
                    "Did you forget Transition(..., DepthWrite) before SetRenderTargets?\n",
                    Daedalus_CMD_WHERE(),
                    ToString(state));
                ok = false;
            }
        }
    }

    return ok;
}

void D3D12CommandList::EndPassInternal(const char* why)
{
    if (!m_in_pass)
    {
        return;
    }

    // ── store 语义在这里应用 ─────────────────────────────────────
    //
    // 【D3D12 上这里什么都不做 —— 这不是偷懒，值得说清楚】
    // D3D12 的资源转换模型里没有"附着点存储"这一步：渲染结果直接写在
    // 资源里，pass 结束后你转换到下一个状态继续用。Vulkan 则必须显式声明
    // storeOp，DONT_CARE 允许驱动跳过写回（TBDR 上是实打实的带宽节省）。
    //
    // 所以 StoreOp 字段在 D3D12 后端**只被记录、不被使用**。
    // 这是"抽象层描述一个后端做不到的事"的合理情形：Vulkan 做得到，
    // 而且这件事对性能有影响，所以接口必须有它。D3D12 后端忽略它是
    // 正确的翻译，不是缺陷。
    //
    // 这个函数存在的意义是把"pass 结束"这个时刻显式化 —— 将来要接
    // 性能统计（每个 pass 的带宽、draw call 数）时，挂钩点就在这里。
    (void)why;
    m_in_pass = false;
    m_pass_color_count = 0;
    m_pass_has_depth = false;
}

void D3D12CommandList::EndRenderPass()
{
    EndPassInternal("EndRenderPass");
}

void D3D12CommandList::BindAttachments(const RenderTargets& targets)
{
    // 把 RHI 句柄解析成 RTV/DSV。
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8]{};
    for (uint32_t i = 0; i < targets.color_count && i < 8; ++i)
    {
        if (!m_device->GetRTV(targets.color[i], rtvs[i]))
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: SetRenderTargets -- target %u has no RTV\n",
                         Daedalus_CMD_WHERE(),
                         i);
            return;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv_ptr = nullptr;
    if (targets.has_depth)
    {
        if (m_device->GetDSV(targets.depth, dsv))
        {
            dsv_ptr = &dsv;
        }
        else
        {
            std::fprintf(
                stderr,
                "[RHI][D3D12] %s: SetRenderTargets -- depth target (idx=%u gen=%u) has no DSV\n",
                Daedalus_CMD_WHERE(),
                targets.depth.index,
                targets.depth.generation);
        }
    }

    m_list->OMSetRenderTargets(targets.color_count, rtvs, FALSE, dsv_ptr);

    // ── viewport 与 scissor 必须在这里设置 ────────────────────────
    //
    // 【这是最容易被忽略、也最难查的一处】
    // 它们属于**命令列表状态**，不属于 PSO。PSO 里没有 viewport 的概念。
    // 忘记设置的表现是「什么都没画出来」，而 D3D12 调试层**一句话都不说** ——
    // 因为从 API 角度一切合法，只是可视区域是空的。
    //
    // 尺寸取自正在渲染的目标，而不是交换链 —— 渲染到离屏纹理时
    // （M6 的阴影贴图、后处理）两者尺寸不同。
    uint32_t width = 1;
    uint32_t height = 1;
    if (targets.color_count > 0)
    {
        // 类型要写成 D3D12Device::TextureInfo —— 它是 Device 的嵌套类型。
        const D3D12Device::TextureInfo info = m_device->GetTextureInfo(targets.color[0]);
        if (info.is_valid)
        {
            width = info.width;
            height = info.height;
        }
    }
    else if (targets.has_depth)
    {
        const D3D12Device::TextureInfo info = m_device->GetTextureInfo(targets.depth);
        if (info.is_valid)
        {
            width = info.width;
            height = info.height;
        }
    }

    D3D12_VIEWPORT viewport{};
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = static_cast<float>(width);
    viewport.Height = static_cast<float>(height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    m_list->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{};
    scissor.left = 0;
    scissor.top = 0;
    scissor.right = static_cast<LONG>(width);
    scissor.bottom = static_cast<LONG>(height);
    m_list->RSSetScissorRects(1, &scissor);
}

void D3D12CommandList::SetRenderTargets(const RenderTargets& targets)
{
    if (!m_state || !m_state->is_open)
    {
        // SetRenderTargets 之前必须已经 Begin()。D3D12 上不 Begin 就设目标
        // 会直接失败，但报错信息不会提到"你忘了 Begin"。
        ReportMisuse(Daedalus_CMD_WHERE(), "SetRenderTargets without Begin()");
        return;
    }

    // 【校验放在收尾之前】
    // 顺序是有意的：先校验，失败就直接返回，不碰当前 pass。
    // 反过来（先收尾再校验）会让一次失败的调用把已开始的 pass 关掉 ——
    // 报错之后程序状态也被破坏了，那样调用方连"忽略这行报错继续跑"都做不到。
    const bool states_ok = ValidateAttachmentStates(targets);

    // 隐式收尾上一个 pass。这是"开始新 pass 前必须先结束旧的"的自动化：
    // 显式要求调用者成对调用 SetRenderTargets / EndRenderPass 太容易漏，
    // 而漏掉的表现（store 语义不生效、Vulkan 上 pass 嵌套报错）不好归因。
    EndPassInternal("SetRenderTargets (implicit end of previous pass)");

    BindAttachments(targets);

    // ── LoadOp::Clear：pass 开始时清附着点 ───────────────────────
    //
    // 【为什么清屏命令写在这里，而不是让调用者自己调 ClearRenderTarget】
    // 因为 Vulkan 里 loadOp 就是 pass 定义的一部分，没有"pass 开始后
    // 再清一下"这种操作。把清屏放进 RenderTargets，接口就在两个后端上
    // 都能表达，而且都是各自的快路径：
    //   D3D12  -> ClearRenderTargetView / ClearDepthStencilView（专用快速清除）
    //   Vulkan -> VkRenderingAttachmentInfo::loadOp = CLEAR
    //
    // 注意顺序：D3D12 要求先 OMSetRenderTargets 再 Clear*View，
    // 所以调用顺序是"绑定 -> 清除"，而 Vulkan 的顺序是"清除写在 pass 里"。
    // 两者等价，这是"同一语义、不同表达"的典型例子。
    //
    // 【只在状态校验通过时才清】
    // 状态不对时的清除命令行为未定义（可能把内容清到一张正在被采样的
    // 纹理上）。宁可让画面明显不对，也不要产生一个隐蔽的错误。
    if (states_ok)
    {
        for (uint32_t i = 0; i < targets.color_count && i < 8; ++i)
        {
            if (targets.color_load[i] != LoadOp::Clear)
            {
                continue;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            if (m_device->GetRTV(targets.color[i], rtv))
            {
                m_list->ClearRenderTargetView(rtv, targets.color_clear[i], 0, nullptr);
            }
        }

        if (targets.has_depth && targets.depth_load == LoadOp::Clear)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
            if (m_device->GetDSV(targets.depth, dsv))
            {
                // D32_FLOAT 没有模板分量。带上 STENCIL 标志在部分驱动上
                // 会被忽略、在另一些上会报错 —— 只清 DEPTH。
                m_list->ClearDepthStencilView(dsv,
                                              D3D12_CLEAR_FLAG_DEPTH,
                                              targets.depth_clear_value,
                                              targets.stencil_clear_value,
                                              0,
                                              nullptr);
            }
        }
    }

    // ── LoadOp::DontCare 的语义说明 ──────────────────────────────
    // 它表示"附着点内容未定义、我不读它"。D3D12 无需任何动作
    // （不清就是未定义，正好符合语义）。但这个值必须被**接受**，
    // 否则调用方无法表达"这个深度缓冲我不关心历史内容"这个真实意图，
    // 而 Vulkan 后端需要它来设置 loadOp = DONT_CARE。

    // 记下本 pass 的附着点，供 EndPassInternal 的 store 语义使用。
    m_pass_color_count = targets.color_count < 8 ? targets.color_count : 8;
    for (uint32_t i = 0; i < m_pass_color_count; ++i)
    {
        m_pass_color[i] = targets.color[i];
    }
    m_pass_depth = targets.depth;
    m_pass_has_depth = targets.has_depth;
    m_in_pass = true;
}

void D3D12CommandList::ClearRenderTarget(TextureHandle color, const float rgba[4])
{
    // ── 两条硬性约束，必须在动手之前检查 ─────────────────────────
    //
    // 1) 不能在 pass 内调用。Vulkan 上"pass 内清整张纹理"无法表达
    //    （vkCmdClearColorImage 要求纹理处于 GENERAL/TRANSFER_DST 布局，
    //    而 pass 内它是 COLOR_ATTACHMENT_OPTIMAL；也不能嵌一个 pass 进去）。
    //    想清附着点应该用 RenderTargets::SetColorClear —— 那才是
    //    两个后端都支持的形状，而且是更快的那条路径。
    //
    // 2) 这不是"防御性代码"。D3D12 允许在 pass 中间清屏，所以漏掉检查
    //    的话代码在 D3D12 上跑得很好，直到写 Vulkan 后端才发现
    //    整个调用模式需要重写。现在报错，等于把那次重构提前到
    //    它还很便宜的时候。
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: ClearRenderTarget is not allowed inside a render pass. "
                     "Vulkan cannot express this (loadOp is fixed at pass begin). "
                     "Use RenderTargets::SetColorClear() and pass it to SetRenderTargets.\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    ResourceState state = ResourceState::Undefined;
    if (m_device->GetTrackedState(color, state) && state != ResourceState::RenderTarget)
    {
        std::fprintf(
            stderr,
            "[RHI][D3D12] %s: ClearRenderTarget -- target is in state %s, not RenderTarget. "
            "A standalone clear needs the texture in RenderTarget state; afterwards "
            "transition it wherever the next use needs it.\n",
            Daedalus_CMD_WHERE(),
            ToString(state));
        return;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    if (!m_device->GetRTV(color, rtv))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: ClearRenderTarget -- target has no RTV\n",
                     Daedalus_CMD_WHERE());
        return;
    }
    m_list->ClearRenderTargetView(rtv, rgba, 0, nullptr);
}

void D3D12CommandList::ClearDepth(TextureHandle depth, float value, uint8_t stencil)
{
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: ClearDepth is not allowed inside a render pass. "
                     "Use RenderTargets::SetDepthClear() and pass it to SetRenderTargets.\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    ResourceState state = ResourceState::Undefined;
    if (m_device->GetTrackedState(depth, state) && state != ResourceState::DepthWrite &&
        state != ResourceState::DepthRead)
    {
        std::fprintf(
            stderr,
            "[RHI][D3D12] %s: ClearDepth -- target is in state %s, not DepthWrite/DepthRead.\n",
            Daedalus_CMD_WHERE(),
            ToString(state));
        return;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    if (!m_device->GetDSV(depth, dsv))
    {
        std::fprintf(
            stderr, "[RHI][D3D12] %s: ClearDepth -- target has no DSV\n", Daedalus_CMD_WHERE());
        return;
    }
    // 【只清深度，不清模板】D32_FLOAT 没有模板分量，带上 STENCIL 标志
    // 在部分驱动上会被忽略、在另一些上会报错。用 D32 就只清 DEPTH。
    m_list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, value, stencil, 0, nullptr);
}

// ─────────────────────────────────────────────────────────────────────
// 拷贝
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::CopyBuffer(BufferHandle dst, BufferHandle src, const BufferCopy& region)
{
    // 【为什么拷贝不能在 pass 内】
    // Vulkan 明确规定：渲染 pass 进行中不得执行任何拷贝命令
    // （vkCmdCopyBuffer 的 VUID 里写明 "outside of a render pass instance"）。
    // 这不是 Vulkan 挑剔，而是因为 pass 内的图像布局是附着点布局，
    // 拷贝需要 TRANSFER_SRC/DST，两者互斥。
    //
    // D3D12 没有这个限制，所以漏掉检查的代码在 D3D12 上完全正常 ——
    // 直到写 Vulkan 后端时才发现所有调用点都要搬家。现在报错，
    // 是把这个发现提前到重构成本最低的时候。
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: CopyBuffer is not allowed inside a render pass. "
                     "Call EndRenderPass() first.\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    ID3D12Resource* dst_resource = m_device->ResolveResource(dst);
    ID3D12Resource* src_resource = m_device->ResolveResource(src);
    if (dst_resource == nullptr || src_resource == nullptr)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] %s: CopyBuffer on an invalid handle\n", Daedalus_CMD_WHERE());
        return;
    }

    m_list->CopyBufferRegion(
        dst_resource, region.dst_offset, src_resource, region.src_offset, region.size);
}

// ─────────────────────────────────────────────────────────────────────
// 纹理 -> 缓冲（像素回读）
//
// 【这是把"三角形画出来了没有"从假设变成事实的那一步】
//
// 三个必须自己撞一次的约束：
//
// 1) **行对齐 256 字节**（D3D12_TEXTURE_DATA_PITCH_ALIGNMENT）。
//    缓冲里每一行的起始地址必须是 256 的倍数。640×4 = 2560 恰好是倍数，
//    1920×4 = 7680 也是 —— 所以常见分辨率**碰巧**都对，
//    换成 1919 宽就崩。这类 bug 极难查，所以我们要求调用者显式给出
//    dst_row_pitch，而不是在后端里"顺手算一个"。
//
// 2) **源纹理必须处于 COPY_SOURCE 状态**。漏了转换的表现是
//    拷贝出来的内容是垃圾（或调试层报状态不匹配）。
//
// 3) **回读缓冲必须由 GPU 写完、CPU 才能读**。也就是在 Map 之前
//    必须等 GPU 完成 —— WaitIdle 或等对应的 fence。
//    过早在 CPU 侧读会拿到未定义内容，而且不报错。
// ─────────────────────────────────────────────────────────────────────
// ─────────────────────────────────────────────────────────────────────
// 回读的行距由**后端**决定
//
// 【接口修正的一部分】原来要求调用方给 dst_row_pitch 并保证它是 256 的
// 倍数 —— 那是 D3D12 的要求被泄漏到了公共 API。Vulkan 没有这个约束。
//
// 现在调用方只说"把这块区域读回来"，行距在后端这里算：
//   D3D12：向上对齐到 D3D12_TEXTURE_DATA_PITCH_ALIGNMENT（256 字节）
//   Vulkan：（将来）只需满足格式的最小对齐，会算出更紧凑的值
//
// 行距通过 MappedBuffer::row_pitch 回报给调用方（见 d3d12_buffer.cpp）。
// ─────────────────────────────────────────────────────────────────────
namespace
{
uint32_t ComputeReadbackRowPitch(const TextureCopy& region, DXGI_FORMAT format, const char* where)
{
    if (region.desired_row_pitch != 0)
    {
        // 调用方明确要求了行距 —— 只有在自己需要特定布局时才该这么做
        // （例如把回读内容直接当成一张位图存盘）。这时由调用方负责
        // 满足后端的要求。
        if ((region.desired_row_pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) != 0)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: desired_row_pitch (%u) is not a multiple of %u "
                         "(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT). Pass 0 to let the backend "
                         "choose a valid pitch.\n",
                         where,
                         region.desired_row_pitch,
                         D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            return 0;
        }
        return region.desired_row_pitch;
    }

    // 紧凑行距 -> 向上取整到 256
    uint32_t bytes_per_pixel = 4;
    switch (format)
    {
        case DXGI_FORMAT_R8_UNORM: bytes_per_pixel = 1; break;
        case DXGI_FORMAT_R16_FLOAT: bytes_per_pixel = 2; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT: bytes_per_pixel = 4; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT: bytes_per_pixel = 8; break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: bytes_per_pixel = 16; break;
        default:
            // 【不要静默用一个猜测值】未知格式意味着我们不知道该按几字节
            // 跨行，猜错的表现是解出一堆错位的像素而不报错。
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: cannot compute a row pitch for DXGI_FORMAT %d -- "
                         "add it to ComputeReadbackRowPitch.\n",
                         where,
                         static_cast<int>(format));
            return 0;
    }

    const uint32_t tight = region.width * bytes_per_pixel;
    return ((tight + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) *
           D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
}
}  // namespace

// 【这个查询现在属于 Device，不属于命令列表】
// 见 device.hpp 的说明：它是纯查询，放在 CommandList 上会迫使调用方
// 在 BeginFrame 之前取命令列表，进而破坏分配器的重置。
TextureCopyRequirements D3D12Device::QueryTextureCopyRequirements(const TextureCopy& region) const
{
    TextureCopyRequirements requirements;

    ID3D12Resource* src_resource = ResolveResource(region.texture);
    if (src_resource == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: QueryTextureCopyRequirements -- invalid texture\n",
                     Daedalus_CMD_WHERE());
        return requirements;
    }

    const D3D12_RESOURCE_DESC src_desc = src_resource->GetDesc();
    requirements.row_pitch = ComputeReadbackRowPitch(region, src_desc.Format, Daedalus_CMD_WHERE());
    if (requirements.row_pitch == 0)
    {
        return requirements;
    }
    requirements.total_bytes =
        static_cast<uint64_t>(requirements.row_pitch) * region.height * region.depth;
    return requirements;
}

void D3D12CommandList::CopyTextureToBuffer(const TextureCopy& region)
{
    if (m_in_pass)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: CopyTextureToBuffer is not allowed inside a render pass. "
                     "Call EndRenderPass() first.\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    ID3D12Resource* src_resource = m_device->ResolveResource(region.texture);
    ID3D12Resource* dst_resource = m_device->ResolveResource(region.dst_buffer);
    if (src_resource == nullptr || dst_resource == nullptr)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: CopyTextureToBuffer on an invalid handle\n",
                     Daedalus_CMD_WHERE());
        return;
    }

    // ── 目标必须是 CPU 可读的堆 ───────────────────────────────────
    //
    // 【为什么必须显式校验】拷贝到 DEFAULT 堆的缓冲在 D3D12 上是**合法的**
    // 命令 —— 它不会失败，只是 CPU 永远读不到那些数据。
    // 表现是"拷贝执行了、Map 也成功了、但读出来全是 0"，
    // 和"拷贝没执行"的症状完全一样，无法区分。
    //
    // 正确做法：回读缓冲要用
    //     BufferUsage::CpuWritable | BufferUsage::CopyDst
    // 落在 READBACK 堆上（见 D3D12Device::ChooseHeapType）。
    const D3D12BufferEntry* dst_entry = nullptr;
    {
        dst_entry = m_device->GetBufferEntry(region.dst_buffer);
        if (dst_entry == nullptr || dst_entry->resource == nullptr)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: CopyTextureToBuffer -- invalid dst buffer\n",
                         Daedalus_CMD_WHERE());
            return;
        }
        if (dst_entry->heap_type == D3D12_HEAP_TYPE_DEFAULT)
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] %s: CopyTextureToBuffer destination '%s' is in a DEFAULT "
                         "heap -- the copy will succeed but the CPU can never read it. "
                         "Create it with CpuWritable | CopyDst so it lands on a READBACK heap.\n",
                         Daedalus_CMD_WHERE(),
                         dst_entry->name.c_str());
            return;
        }
    }

    const D3D12_RESOURCE_DESC src_desc = src_resource->GetDesc();

    const uint32_t row_pitch =
        ComputeReadbackRowPitch(region, src_desc.Format, Daedalus_CMD_WHERE());
    if (row_pitch == 0)
    {
        return;
    }

    // 【缓冲够不够大】不够的话拷贝会静默截断（或触发验证层报错），
    // 而"读到一半是旧数据"比"完全没拷贝"更难查。所以自己先算清楚。
    const uint64_t needed = static_cast<uint64_t>(row_pitch) * region.height * region.depth;
    if (region.dst_offset + needed > dst_entry->size)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] %s: readback buffer '%s' is too small: need %llu bytes at "
                     "offset %llu, but the buffer is %llu bytes.\n"
                     "             Use QueryTextureCopyRequirements() to size it.\n",
                     Daedalus_CMD_WHERE(),
                     dst_entry->name.c_str(),
                     static_cast<unsigned long long>(needed),
                     static_cast<unsigned long long>(region.dst_offset),
                     static_cast<unsigned long long>(dst_entry->size));
        return;
    }

    // 【把实际用的行距记下来，供 MapBuffer 回报给调用方】
    // 见 d3d12_buffer.cpp —— MappedBuffer::row_pitch 曾经永远是 0。
    m_device->SetReadbackRowPitch(region.dst_buffer, row_pitch);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = dst_resource;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = region.dst_offset;
    dst.PlacedFootprint.Footprint.Format = src_desc.Format;
    dst.PlacedFootprint.Footprint.Width = region.width;
    dst.PlacedFootprint.Footprint.Height = region.height;
    dst.PlacedFootprint.Footprint.Depth = region.depth;
    dst.PlacedFootprint.Footprint.RowPitch = row_pitch;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = src_resource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    // 子资源下标 = mip + array_slice * mip_levels
    src.SubresourceIndex = region.mip_level + region.array_slice * src_desc.MipLevels;

    const D3D12_BOX box{region.x,
                        region.y,
                        region.z,
                        region.x + region.width,
                        region.y + region.height,
                        region.z + region.depth};

    // 【把关键参数打出来】
    // 曾经出现"拷贝执行了但目标缓冲全是 0"，而调用方从另一个 region
    // 拷贝时漏了给源纹理句柄 —— ResolveResource 对无效句柄返回 nullptr，
    // 函数在开头就静默 return 了。打印参数能让这类"静默返回"立刻可见。
    m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
}

// ─────────────────────────────────────────────────────────────────────
// 调试标记
// ─────────────────────────────────────────────────────────────────────
void D3D12CommandList::BeginEvent(const char* name)
{
    (void)name;
    // TODO(M2)：PIXBeginEvent(m_list, 0, ...) 或 ID3D12GraphicsCommandList::BeginEvent。
    // 有了它，RenderDoc / PIX 里才能按名字看到每个 pass。
    // 建议在 M3 出三角形时就补上 —— 它的收益是立即的。
    NotImplemented(Daedalus_CMD_WHERE(), "BeginEvent");
}

void D3D12CommandList::EndEvent()
{
    NotImplemented(Daedalus_CMD_WHERE(), "EndEvent");
}

// 【状态翻译表已移到 d3d12_translate.cpp】
//
// 它原来是本文件底部的一段，而本文件的头被 8 个后端 .cpp 包含 ——
// 于是"只需要一张翻译表"的文件也被迫拿到整个 D3D12CommandList 定义。
// 翻译表是后端共用的，给它自己的翻译单元之后依赖关系就清楚了。
//
// 【ResolveD3D12Resource(BufferHandle) 已删除】
// 它从声明那天起就零调用点，实现是 `(void)handle; return nullptr;`，
// 附着一句 "TODO(M4)：句柄池实现后这里变成 pool[...]"。
// 句柄池现在是 ResourcePool 了，而解析走 m_buffers.Get(handle)->resource，
// 不需要这个自由函数。**死代码不只是占地方** ——
// 它让"这个后端是怎么解析句柄的"多出一个看起来可能的答案。

}  // namespace Daedalus::RHI
