//
// D3D12 后端：缓冲与 CPU 回读 —— M4 的第一块
//
// 【为什么这块先在 M3 之后立刻做】
// M3 的探针能报告"shader -> root signature -> PSO -> bind -> draw 全部 ok"，
// 但那**只证明 API 调用成功**，不证明三角形真的出现在屏幕上。
// 渲染问题的症状往往只是"黑屏"，而黑屏无法告诉你哪一步错了。
//
// 像素回读把"三角形画出来了没有"从**假设**变成**事实**：
//     渲染到后备缓冲 -> CopyTextureToBuffer -> Map -> 检查像素
//
// 顺手也就把 M4 的资源系统开了一个口子：
//   - 按用途选堆类型（这是"能跑但慢十倍"的常见来源）
//   - 回读缓冲与行对齐（D3D12_TEXTURE_DATA_PITCH_ALIGNMENT）
//   - Map/Unmap 的时机约束
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/render/rhi/d3d12/d3d12_device.hpp"
// 只需要状态翻译表，不需要命令列表的定义 —— 见 d3d12_translate.hpp 的说明。
// 原来这里是 `#include "d3d12_command_list.hpp"`，代价是拿到一个
// 与本文件毫无关系的类的完整定义。
#include "runtime/render/rhi/d3d12/d3d12_translate.hpp"

// 【D09：归属检查需要它】`MapBuffer` / `UnmapBuffer` / `Destroy(BufferHandle)`
// 各有一条归属守卫。
#include "runtime/core/thread/thread_affinity.hpp"

#include <d3d12sdklayers.h>
#include <windows.h>

#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 堆类型选择
//
// 【这是 M4 里最容易"能跑但慢一个数量级"的一处】
//
//   DEFAULT   显存。GPU 读写最快。静态几何、纹理、渲染目标都应该在这里。
//   UPLOAD    CPU 可写、GPU 可读。走 PCIe，GPU 读带宽远低于显存。
//            只适合"每帧由 CPU 写一次、GPU 读一次"的常量缓冲。
//   READBACK  GPU 可写、CPU 可读。**只能用作拷贝目标**，GPU 不能直接渲染进去。
//
// 【常见错误】图省事把所有缓冲都放 UPLOAD，于是顶点数据每次绘制
// 都要跨 PCIe 总线读一遍。在小场景下看不出差别，模型一大就掉到个位数帧率，
// 而且没有任何报错。
// ─────────────────────────────────────────────────────────────────────
D3D12_HEAP_TYPE D3D12Device::ChooseHeapType(BufferUsage usage)
{
    const bool cpu_writable = HasFlag(usage, BufferUsage::CpuWritable);
    const bool copy_dst = HasFlag(usage, BufferUsage::CopyDst);

    // 回读缓冲：CPU 要读、GPU 要写，两个条件都满足才用 READBACK 堆。
    // 只判 CpuWritable 会把普通的动态常量缓冲也扔进 READBACK 堆 ——
    // 而 READBACK 堆的 GPU 写入性能很差，且不能用作文本读源之外的用途。
    if (cpu_writable && copy_dst)
    {
        return D3D12_HEAP_TYPE_READBACK;
    }
    if (cpu_writable)
    {
        return D3D12_HEAP_TYPE_UPLOAD;
    }
    return D3D12_HEAP_TYPE_DEFAULT;
}

BufferHandle D3D12Device::AddBuffer(D3D12BufferEntry&& entry)
{
    // 池负责分配槽位与世代
    return m_buffers.Allocate(std::move(entry));
}

D3D12BufferEntry* D3D12Device::GetBufferEntry(BufferHandle handle)
{
    if (m_buffers.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_buffers.Get(handle);
}

// ─────────────────────────────────────────────────────────────────────
// 创建缓冲
//
// TODO(M4 后续)：initial_data 的上传路径
//   当前占位：desc.initial_data 会被忽略并给出提示。
//   正确做法是「创建 staging（UPLOAD）缓冲 -> Map/memcpy/Unmap
//   -> 在命令列表里 CopyBuffer -> 转状态」，而 staging 缓冲必须
//   走退役队列释放（GPU 可能还在读）—— 立即 Release 是最经典的
//   一类 use-after-free，往往几十帧后才崩。
// ─────────────────────────────────────────────────────────────────────
BufferHandle D3D12Device::CreateBuffer(const BufferDesc& desc)
{
    if (desc.size == 0)
    {
        std::fprintf(stderr, "[RHI][D3D12] CreateBuffer: size is 0\n");
        return {};
    }

    const D3D12_HEAP_TYPE heap_type = ChooseHeapType(desc.usage);

    D3D12_RESOURCE_DESC resource_desc{};
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource_desc.Alignment = 0;
    resource_desc.Width = desc.size;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = DXGI_FORMAT_UNKNOWN;
    resource_desc.SampleDesc = {1, 0};
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resource_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = heap_type;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap_props.CreationNodeMask = 1;
    heap_props.VisibleNodeMask = 1;

    D3D12BufferEntry entry;
    entry.size = desc.size;
    entry.usage = desc.usage;
    entry.stride = desc.stride;
    entry.heap_type = heap_type;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed buffer>";

    // 记录一个符合实际的初始状态，供 Transition 的 before 校验。
    //
    // 【这段计算从"三分支手写"改成了调用公共层的 InitialBufferState】
    // 它原本是：
    //     READBACK 堆 -> CopyDst / Vertex -> VertexBuffer
    //     / Index -> IndexBuffer / 否则 Common
    // 而 READBACK 堆的条件是 `CpuWritable && CopyDst`（见 ChooseHeapType）。
    // Vulkan 侧写的是另一套（只看 CopyDst 位）。两者在
    // "带 CopyDst 但不带 CpuWritable"时**答案不同** ——
    // 那正是公共层那个函数存在的理由，完整说明在 types.hpp。
    //
    // 【注意这里不再提堆类型】堆类型仍然影响 creation_state（下面那段，
    // 那是 D3D12 自己的合法性要求），但它**不该影响记账状态** ——
    // 记账状态是抽象层对调用方的承诺，而堆类型是 D3D12 的实现细节。
    // 把实现细节掺进承诺，就是分歧的来源。
    entry.state = InitialBufferState(desc.usage);

    // ── 创建状态必须与堆类型匹配 ─────────────────────────────────
    //
    // 【这不是"选一个能用的值"，而是 D3D12 的硬性规定】
    // 资源在创建时能处于什么状态，取决于它所在堆的类型 ——
    // 写错了调试层会报"资源状态与堆类型不符"，而且报错信息不会
    // 提示正确值是什么。三种堆各自只有一条合法路径：
    //
    //   UPLOAD   必须是 GENERIC_READ（它 CPU 可写，创建即可读）
    //   READBACK 必须是 COPY_DEST  （GPU 只能写，CPU 只能读）
    //   DEFAULT  可以是 COPY_DEST 或"最终用途状态"；
    //            带 initial_data 时选 COPY_DEST，因为马上要往里拷，
    //            上传完再转成最终状态（转换链确定，不必反推资源现状）
    //
    // 之前这里用 entry.state 直接转 —— READBACK 堆会得到
    // COPY_DEST（恰好对），但 UPLOAD 堆会得到 COMMON（不对）。
    // 它一直没暴露是因为 UPLOAD 堆的资源都带 initial_data，
    // 走的是 Map 路径、不读这个状态。**靠"碰巧没走到"成立的分支
    // 迟早会走到**，所以这里写成显式的三分支。
    D3D12_RESOURCE_STATES creation_state = D3D12_RESOURCE_STATE_COMMON;
    if (heap_type == D3D12_HEAP_TYPE_UPLOAD)
    {
        creation_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    else if (heap_type == D3D12_HEAP_TYPE_READBACK)
    {
        creation_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    else if (desc.initial_data != nullptr)
    {
        creation_state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    else
    {
        creation_state = ToD3D12ResourceState(entry.state);
    }

    const HRESULT hr = m_device->CreateCommittedResource(&heap_props,
                                                         D3D12_HEAP_FLAG_NONE,
                                                         &resource_desc,
                                                         creation_state,
                                                         nullptr,
                                                         IID_PPV_ARGS(&entry.resource));
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateCommittedResource(buffer) failed (hr=0x%08lX)\n",
                     static_cast<unsigned long>(hr));
        return {};
    }

    if (desc.initial_data != nullptr)
    {
        // ── 上传路径 ─────────────────────────────────────────────
        //
        // 【为什么 UPLOAD 堆简单、DEFAULT 堆麻烦】
        // UPLOAD 堆 CPU 可写，直接 Map + memcpy 就行 ——
        // 这也是"每帧由 CPU 写一次的常量缓冲直接用 UPLOAD 堆"的理由。
        //
        // DEFAULT 堆在显存里，CPU 根本寻址不到，必须走
        // "staging 缓冲 + GPU 拷贝命令"。而这意味着 CreateBuffer
        // 需要提交一小段命令 —— 见 d3d12_device.cpp 里
        // UploadBufferInitialData 上方关于这个张力的完整讨论。
        if (heap_type == D3D12_HEAP_TYPE_UPLOAD)
        {
            void* mapped = nullptr;
            const D3D12_RANGE no_read{0, 0};  // 我们只写不读
            if (SUCCEEDED(entry.resource->Map(0, &no_read, &mapped)))
            {
                std::memcpy(mapped, desc.initial_data, static_cast<size_t>(desc.size));
                const D3D12_RANGE written{0, static_cast<SIZE_T>(desc.size)};
                entry.resource->Unmap(0, &written);
            }
            else
            {
                std::fprintf(stderr, "[RHI][D3D12] CreateBuffer: Map for initial data failed\n");
            }
        }
        else if (heap_type == D3D12_HEAP_TYPE_DEFAULT)
        {
            // 上传成功后把记录状态从 COPY_DEST 改成最终状态 ——
            // 后端内部的记账必须与 GPU 看到的转换一致，否则下一次
            // Transition 的 before 校验会拒绝合法调用。
            if (UploadBufferInitialData(entry.resource.Get(),
                                        desc.size,
                                        desc.initial_data,
                                        ToD3D12ResourceState(entry.state),
                                        entry.name.c_str()))
            {
                // entry.state 已经是最终状态，不需要改
            }
            else
            {
                std::fprintf(stderr,
                             "[RHI][D3D12] CreateBuffer: staging upload failed for '%s'; "
                             "the buffer contents are undefined\n",
                             entry.name.c_str());
                return {};
            }
        }
        else
        {
            // READBACK 堆：GPU 只能往里拷，CPU 只能读。给它"初始数据"
            // 在语义上就不成立 —— 那是 CPU 想往一个 CPU 不可写的地方写。
            std::fprintf(stderr,
                         "[RHI][D3D12] CreateBuffer: initial_data into a READBACK heap is "
                         "meaningless (the CPU cannot write it). '%s' ignored the data.\n",
                         entry.name.c_str());
        }
    }

    if (m_caps.debug_layer_enabled)
    {
        // 【原来是 std::wstring(entry.name.begin(), entry.name.end())】
        // 那是逐字节提升，对 ASCII 碰巧正确、对中文会变成乱码。
        // 完整说明见 d3d12_translate.hpp 的 WidenDebugName。
        entry.resource->SetName(WidenDebugName(entry.name.c_str()).c_str());
    }

    return AddBuffer(std::move(entry));
}

Device::BufferInfo D3D12Device::GetBufferInfo(BufferHandle handle) const
{
    BufferInfo info;
    const D3D12BufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        return info;
    }
    info.size = entry->size;
    info.usage = entry->usage;
    info.current_state = entry->state;
    info.is_valid = entry->resource != nullptr;
    return info;
}

ID3D12Resource* D3D12Device::ResolveResource(BufferHandle handle) const
{
    const D3D12BufferEntry* entry = m_buffers.Get(handle);
    return (entry != nullptr) ? entry->resource.Get() : nullptr;
}

bool D3D12Device::GetTrackedBufferState(BufferHandle handle, ResourceState& out) const
{
    const D3D12BufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        return false;
    }
    if (entry->resource == nullptr)
    {
        // 句柄槽位存在但资源已释放 —— 当作"查不到"，而不是返回一个
        // 可能被当作有效值使用的状态。返回 false 让调用方跳过我校验，
        // 总好过拿一个假状态去拒绝一次合法调用。
        return false;
    }
    out = entry->state;
    return true;
}

void D3D12Device::SetTrackedBufferState(BufferHandle handle, ResourceState state)
{
    D3D12BufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        return;
    }
    entry->state = state;
}

void D3D12Device::SetResourceState(BufferHandle handle, ResourceState state)
{
    // 【P1c / R-05：公共写入口】与 Texture 版同义：只更新记账、不插屏障。
    // 帧内真正的转换必须走 CommandList::Transition（那里才有阶段信息）。
    SetTrackedBufferState(handle, state);
}

// ─────────────────────────────────────────────────────────────────────
// 映射 / 解除映射
//
// 【时机约束是硬性的】Map 一个 DEFAULT 堆的缓冲会失败；而在 GPU 还在
// 写这块缓冲时 Map 会读到垃圾（或触发调试层报错）。所以调用者必须：
//   1) 只对 CpuWritable 的缓冲调用
//   2) 先确保 GPU 已完成（WaitIdle 或等对应的 fence）
//
// 【为什么常驻映射（mapped 指针缓存起来）】
// D3D12 推荐"Map 一次、之后一直用这个指针"，而不是每次读写都 Map/Unmap。
// 每次 Map 都要做一次同步，在每帧常量更新的路径上是可观的浪费。
// 这里第一次 Map 时缓存指针，之后直接返回。
// ─────────────────────────────────────────────────────────────────────
Device::MappedBuffer D3D12Device::MapBuffer(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "MapBuffer"))
    {
        return MappedBuffer{};
    }
    MappedBuffer result;

    D3D12BufferEntry* entry = GetBufferEntry(handle);
    if (entry == nullptr || entry->resource == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] MapBuffer: invalid handle\n");
        return result;
    }

    if (entry->heap_type == D3D12_HEAP_TYPE_DEFAULT)
    {
        // 这是使用错误，不是引擎错误 —— 明确说出来，并指出正确做法。
        std::fprintf(stderr,
                     "[RHI][D3D12] MapBuffer: '%s' lives in a DEFAULT heap and cannot be "
                     "mapped by the CPU. Create it with BufferUsage::CpuWritable, and if the "
                     "GPU writes it, also CopyDst so it lands on a READBACK heap.\n",
                     entry->name.c_str());
        return result;
    }

    if (entry->mapped == nullptr)
    {
        // 常驻映射：range 传 nullptr 表示整块缓冲。
        // 对于 READBACK 堆，第一次 Map 会等到 GPU 完成对该资源的写入 ——
        // 也就是说这里隐含了一次同步，但**不要依赖它**：
        // 它只在"该资源最后一次写入已提交"时才有效，
        // 而我们可能有多个 frame slot 同时在飞。
        const D3D12_RANGE read_range{0, static_cast<SIZE_T>(entry->size)};
        const HRESULT hr = entry->resource->Map(0, &read_range, &entry->mapped);
        if (FAILED(hr))
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] MapBuffer: Map failed (hr=0x%08lX) for '%s'\n",
                         static_cast<unsigned long>(hr),
                         entry->name.c_str());
            return result;
        }
    }

    result.data = entry->mapped;
    result.size = entry->size;
    // 【行距由后端回报】它来自最近一次 CopyTextureToBuffer 实际使用的值
    // （D3D12 上向上对齐到 256；Vulkan 会给更紧凑的值）。
    //
    // 调用方必须用它跨行，不能自己算 —— 自己算（例如 width*4）在常见
    // 分辨率上碰巧相等，换成奇数宽度就错位，而且不报错。
    //
    // 这个字段曾经永远是 0。而"永远为 0 的字段"比没有这个字段更糟：
    // 调用方会读它、按 0 跨行、然后解出一堆垃圾。
    result.row_pitch = entry->readback_row_pitch;
    result.is_valid = true;
    return result;
}

void D3D12Device::SetReadbackRowPitch(BufferHandle handle, uint32_t row_pitch)
{
    D3D12BufferEntry* entry = GetBufferEntry(handle);
    if (entry != nullptr)
    {
        entry->readback_row_pitch = row_pitch;
    }
}

uint32_t D3D12Device::GetReadbackRowPitch(BufferHandle handle) const
{
    const D3D12BufferEntry* entry = m_buffers.Get(handle);
    return (entry != nullptr) ? entry->readback_row_pitch : 0;
}

void D3D12Device::UnmapBuffer(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "UnmapBuffer"))
    {
        return;
    }
    D3D12BufferEntry* entry = GetBufferEntry(handle);
    if (entry == nullptr || entry->resource == nullptr || entry->mapped == nullptr)
    {
        return;
    }

    // 常驻映射的收尾：告诉驱动"我改了哪些范围"。
    //
    // 【对 READBACK 堆来说这个 range 必须是空的】
    // 我们只读不写，却报告"写了整块"会让驱动把整块缓冲标记为脏，
    // 白白付出一次回写代价。这是 D3D12 上一个有名的小陷阱：
    // 对回读缓冲 Unmap 时要传 { 0, 0 }。
    const bool is_readback = (entry->heap_type == D3D12_HEAP_TYPE_READBACK);
    const D3D12_RANGE written_range =
        is_readback ? D3D12_RANGE{0, 0} : D3D12_RANGE{0, static_cast<SIZE_T>(entry->size)};

    entry->resource->Unmap(0, &written_range);
    // 重置指针，这样下次 Map 会重新取 —— 也让"常驻映射"的生命周期
    // 显式可见，而不是一个永远不失效的裸指针。
    entry->mapped = nullptr;
}

}  // namespace Daedalus::RHI
