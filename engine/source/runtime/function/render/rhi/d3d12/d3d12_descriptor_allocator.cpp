//
// D3D12 描述符分配器的实现
//
#include "runtime/function/render/rhi/d3d12/d3d12_descriptor_allocator.hpp"

#include <cstdio>

namespace Daedalus::RHI
{

bool D3D12DescriptorAllocator::Initialize(ID3D12Device* device, uint32_t frames_in_flight)
{
    m_device = device;
    m_frames_in_flight = (frames_in_flight < 1) ? 1 : frames_in_flight;
    m_current_frame_slot = 0;

    // ── CBV/SRV/UAV 堆 ──────────────────────────────────────────
    //
    // 布局是两块**独立**区间，这一点是硬性要求：
    //
    //   [0, 每帧区总量)                        每帧分配（按 frame slot 分带）
    //   [每帧区总量, + 常驻区容量)              常驻分配（材质、纹理等）
    //
    // 【为什么不能共用一个游标】
    // 曾经写成"两块共用一个线性游标 + 每帧归零"，结果是：
    // 常驻分配把游标推高之后，一次 ResetFrameSlot 归零会让后续的
    // 每帧分配**从头覆写常驻描述符**。表现是"跑几帧之后材质突然变成
    // 别的东西"，而且完全没有报错。
    // 分成两块独立区间之后，这个失败模式在结构上不存在。
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = m_frames_in_flight * kDescriptorsPerFrameSlot + kPersistentCbvSrvUav;
    // 【必须带 SHADER_VISIBLE】只有着色器可见的堆才能被
    // SetGraphicsRootDescriptorTable 引用。RTV/DSV 那种非着色器可见的堆
    // 只能用 CPU 句柄。用错的表现是"绑定成功但着色器读到垃圾"。
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    heap_desc.NodeMask = 0;

    if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_cbv_srv_uav_heap))))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: CBV/SRV/UAV heap creation failed "
                     "(%u descriptors)\n",
                     heap_desc.NumDescriptors);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC sampler_desc{};
    sampler_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_desc.NumDescriptors = kPersistentSamplers;
    sampler_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    sampler_desc.NodeMask = 0;

    if (FAILED(m_device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&m_sampler_heap))))
    {
        std::fprintf(stderr, "[RHI][D3D12] descriptor allocator: sampler heap creation failed\n");
        return false;
    }

    // ── RTV / DSV 堆 ────────────────────────────────────────────
    //
    // 【Flags 必须是 NONE】RTV/DSV 不能是 shader-visible ——
    // 设成 SHADER_VISIBLE 会在 CreateDescriptorHeap 时直接失败
    // （D3D12 规定只有 CBV_SRV_UAV 与 SAMPLER 堆可以着色器可见）。
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = kPersistentRtv;
    rtv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    rtv_desc.NodeMask = 0;
    if (FAILED(m_device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&m_rtv_heap))))
    {
        std::fprintf(stderr, "[RHI][D3D12] descriptor allocator: RTV heap creation failed\n");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{};
    dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_desc.NumDescriptors = kPersistentDsv;
    dsv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    dsv_desc.NodeMask = 0;
    if (FAILED(m_device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&m_dsv_heap))))
    {
        std::fprintf(stderr, "[RHI][D3D12] descriptor allocator: DSV heap creation failed\n");
        return false;
    }

    // 【描述符大小必须向驱动查询，不能硬编码】
    // 它在不同架构上不同（64 或 32 字节都有）。硬编码 64 在 32 字节的
    // 机器上会得到错位的描述符 —— 而绑定看起来"成功了"，
    // 只是着色器读到的是别的资源的描述符。
    m_cbv_srv_uav_increment =
        m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    m_sampler_increment =
        m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    m_rtv_increment = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    m_dsv_increment = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

    m_frame_cursor = 0;
    m_persistent_cursor = 0;
    m_persistent_sampler_cursor = 0;
    m_rtv_cursor = 0;
    m_dsv_cursor = 0;

    std::printf("[RHI][D3D12] descriptor allocator: frame region %u x %u, persistent %u "
                "(CBV/SRV/UAV increment %u B); samplers %u (increment %u B)\n",
                m_frames_in_flight,
                kDescriptorsPerFrameSlot,
                kPersistentCbvSrvUav,
                m_cbv_srv_uav_increment,
                kPersistentSamplers,
                m_sampler_increment);
    return true;
}

void D3D12DescriptorAllocator::Shutdown()
{
    m_cbv_srv_uav_heap.Reset();
    m_sampler_heap.Reset();
    m_rtv_heap.Reset();
    m_dsv_heap.Reset();
    m_device = nullptr;
    m_frame_cursor = 0;
    m_persistent_cursor = 0;
    m_persistent_sampler_cursor = 0;
    m_rtv_cursor = 0;
    m_dsv_cursor = 0;
}

DescriptorRange D3D12DescriptorAllocator::AllocateRtv(uint32_t count)
{
    DescriptorRange range;
    if (count == 0 || !m_rtv_heap)
    {
        return range;
    }
    if (m_rtv_cursor + count > kPersistentRtv)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: OUT OF RTV DESCRIPTORS "
                     "(requested %u, used %u of %u)\n",
                     count,
                     m_rtv_cursor,
                     kPersistentRtv);
        return range;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(m_rtv_cursor) * m_rtv_increment;

    range.cpu = cpu;
    // RTV/DSV 堆非 shader-visible，所以**没有 GPU 句柄**。
    // 这不是遗漏：试图用它做 SetGraphicsRootDescriptorTable 在 D3D12 上
    // 就是非法的，留一个 0 值反而能让误用在调试层立刻暴露。
    range.gpu = {0};
    range.count = count;
    range.heap_index = 2;
    m_rtv_cursor += count;
    return range;
}

DescriptorRange D3D12DescriptorAllocator::AllocateDsv(uint32_t count)
{
    DescriptorRange range;
    if (count == 0 || !m_dsv_heap)
    {
        return range;
    }
    if (m_dsv_cursor + count > kPersistentDsv)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: OUT OF DSV DESCRIPTORS "
                     "(requested %u, used %u of %u)\n",
                     count,
                     m_dsv_cursor,
                     kPersistentDsv);
        return range;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_dsv_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(m_dsv_cursor) * m_dsv_increment;

    range.cpu = cpu;
    range.gpu = {0};
    range.count = count;
    range.heap_index = 3;
    m_dsv_cursor += count;
    return range;
}

void D3D12DescriptorAllocator::ResetFrameSlot(uint32_t frame_slot)
{
    // 游标归零，并记下当前是哪个 slot —— 分配时的起始偏移由它决定。
    //
    // 【为什么"归零"是安全的】BeginFrame 已经等过这个 slot 的 fence，
    // 所以它上一轮用过的描述符早就不再被 GPU 引用了。
    // 这与"命令列表每帧创建、帧末释放"是同一条原则：
    // **不要让状态跨越帧边界存活。**
    m_current_frame_slot = frame_slot;
    m_frame_cursor = 0;
}

DescriptorRange D3D12DescriptorAllocator::AllocateCbvSrvUav(uint32_t count)
{
    DescriptorRange range;
    if (count == 0 || !m_cbv_srv_uav_heap)
    {
        return range;
    }
    if (m_frame_cursor + count > kDescriptorsPerFrameSlot)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: per-frame region exhausted "
                     "(requested %u, used %u of %u in frame slot %u).\n"
                     "             Raise kDescriptorsPerFrameSlot -- growing the heap is far\n"
                     "             cheaper than the silent overwrite this prevents.\n",
                     count,
                     m_frame_cursor,
                     kDescriptorsPerFrameSlot,
                     m_current_frame_slot);
        return range;
    }

    // 本 slot 的带起点 = slot 序号 * 每slot容量 + 带内游标
    const uint32_t index = m_current_frame_slot * kDescriptorsPerFrameSlot + m_frame_cursor;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_cbv_srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_cbv_srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(index) * m_cbv_srv_uav_increment;
    gpu.ptr += static_cast<uint64_t>(index) * m_cbv_srv_uav_increment;

    range.cpu = cpu;
    range.gpu = gpu;
    range.count = count;
    range.heap_index = 0;

    m_frame_cursor += count;
    return range;
}

DescriptorRange D3D12DescriptorAllocator::AllocateSampler(uint32_t count)
{
    // 采样器不区分每帧 —— 采样器状态在一帧内不变，而且数量很少。
    // 所以直接用常驻分配。
    return AllocatePersistentSampler(count);
}

DescriptorRange D3D12DescriptorAllocator::AllocatePersistentCbvSrvUav(uint32_t count)
{
    DescriptorRange range;
    if (count == 0 || !m_cbv_srv_uav_heap)
    {
        return range;
    }
    if (m_persistent_cursor + count > kPersistentCbvSrvUav)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: persistent region exhausted "
                     "(requested %u, used %u of %u).\n",
                     count,
                     m_persistent_cursor,
                     kPersistentCbvSrvUav);
        return range;
    }

    // 常驻区紧跟在每帧区之后，与它完全隔离
    const uint32_t index = m_frames_in_flight * kDescriptorsPerFrameSlot + m_persistent_cursor;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_cbv_srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_cbv_srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(index) * m_cbv_srv_uav_increment;
    gpu.ptr += static_cast<uint64_t>(index) * m_cbv_srv_uav_increment;

    range.cpu = cpu;
    range.gpu = gpu;
    range.count = count;
    range.heap_index = 0;

    m_persistent_cursor += count;
    return range;
}

DescriptorRange D3D12DescriptorAllocator::AllocatePersistentSampler(uint32_t count)
{
    DescriptorRange range;
    if (count == 0 || !m_sampler_heap)
    {
        return range;
    }
    if (m_persistent_sampler_cursor + count > kPersistentSamplers)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] descriptor allocator: OUT OF SAMPLER DESCRIPTORS "
                     "(requested %u, used %u of %u)\n",
                     count,
                     m_persistent_sampler_cursor,
                     kPersistentSamplers);
        return range;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_sampler_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_sampler_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(m_persistent_sampler_cursor) * m_sampler_increment;
    gpu.ptr += static_cast<uint64_t>(m_persistent_sampler_cursor) * m_sampler_increment;

    range.cpu = cpu;
    range.gpu = gpu;
    range.count = count;
    range.heap_index = 1;

    m_persistent_sampler_cursor += count;
    return range;
}

D3D12DescriptorAllocator::Usage D3D12DescriptorAllocator::GetUsage(uint32_t frame_slot) const
{
    Usage usage;
    usage.frame_slot_used = m_frame_cursor;
    usage.frame_slot_capacity = kDescriptorsPerFrameSlot;
    usage.persistent_used = m_persistent_cursor;
    usage.persistent_capacity = kPersistentCbvSrvUav;
    (void)frame_slot;
    return usage;
}

}  // namespace Daedalus::RHI
