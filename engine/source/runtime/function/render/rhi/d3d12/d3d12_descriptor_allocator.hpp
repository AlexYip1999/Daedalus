//
// D3D12 描述符分配器
//
// 【它解决的问题】
// 描述符堆里的一个槽位，在"这一帧的命令列表引用它"期间**不能改内容** ——
// 否则 GPU 可能在还没执行到那条 draw 时就看到被改写的描述符。
// 所以"每帧从堆里随便拿一个槽位用"是错的：两个 frame slot 同时在飞时
// 会互相踩。
//
// 【两种分配，两种生命周期】
//
//   每帧分配（per-frame）
//     每帧常量缓冲的 CBV、临时 SRV。按 frame slot 分区，
//     BeginFrame 时把当前 slot 的游标归零即可整体复用。
//
//   常驻分配（persistent）
//     材质、纹理、采样器的描述符。这些东西活很久，
//     不能每帧重新分配 —— 那样堆会迅速耗尽，
//     而且每帧重写描述符本身也是浪费。
//
// 【为什么用两个堆而不是一个大堆】
// D3D12 明确规定：**采样器不能用 SetGraphicsRootDescriptorTable
// 之外的路径绑定，而且采样器与 CBV/SRV/UAV 不能混在同一个堆里**
// （它们来自不同类型的堆）。所以必须分开。
//
// 【当前规模】
// 每 frame slot 1024 个 CBV/SRV/UAV + 常驻 2048 个；
// 采样器 256 个常驻。对教学阶段完全够用，
// 而且这两个数字都是可见的常量而不是"随便开的"。
//
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

namespace Daedalus::RHI
{

using Microsoft::WRL::ComPtr;

// 一段已分配的描述符。heap_index 用于区分是哪个堆（CBV/SRV/UAV 还是 Sampler），
// 因为绑定时需要知道该把哪个堆设进命令列表。
struct DescriptorRange
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu { };
    D3D12_GPU_DESCRIPTOR_HANDLE gpu { };
    uint32_t                    count { 0 };
    uint32_t                    heap_index { 0 };   // 0 = CBV/SRV/UAV, 1 = Sampler, 2 = RTV, 3 = DSV

    bool IsValid() const { return count > 0; }
};

class D3D12DescriptorAllocator
{
public:
    // 每个 frame slot 的容量。要足够放下"一帧内所有动态描述符"。
    // 定得太小会在运行到某一帧时突然失败（比一开始就失败更难查）。
    static constexpr uint32_t kDescriptorsPerFrameSlot = 1024;
    // 常驻区容量：材质、纹理等长期存活的描述符。
    static constexpr uint32_t kPersistentCbvSrvUav = 2048;
    static constexpr uint32_t kPersistentSamplers = 256;

    // 采样器堆全局只有一份（采样器不区分每帧），
    // 所以它的绑定槽位是固定的。D3D12 允许在命令列表上并行设置
    // 多个采样器堆，这里只用一个。
    static constexpr uint32_t kSamplerHeapSlot = 0;

    bool Initialize(ID3D12Device* device, uint32_t frames_in_flight);
    void Shutdown();

    // 每帧开始时调用：把当前 slot 的游标归零。
    // 【不解散任何东西】只是复用 —— 这也是"按 slot 分区的意义"。
    void ResetFrameSlot(uint32_t frame_slot);

    DescriptorRange AllocateCbvSrvUav(uint32_t count);
    DescriptorRange AllocateSampler(uint32_t count);

    // 常驻分配。返回的区间永不复用（M4 阶段不做释放）。
    DescriptorRange AllocatePersistentCbvSrvUav(uint32_t count);
    DescriptorRange AllocatePersistentSampler(uint32_t count);

    // ── RTV / DSV ────────────────────────────────────────────────
    //
    // 【这两类描述符不能是 shader-visible】
    // D3D12 规定 RTV/DSV 堆只能用 CPU 句柄（OMSetRenderTargets 之类），
    // 不能通过 SetDescriptorHeaps 设进命令列表，也不能被
    // SetGraphicsRootDescriptorTable 引用。所以它们有独立的堆。
    //
    // 【为什么只做常驻分配】RTV/DSV 与资源一一对应、活多久用多久。
    // 每帧重新分配会迅速耗尽堆，而且毫无意义 —— 资源没变，
    // 视图也不需要变。
    //
    // 【为什么与交换链的后备缓冲分开】后备缓冲的 RTV 归交换链自己管
    // （重建交换链时要一起重建），这里的池子服务于 CreateTexture
    // 创建的离屏目标 —— 包括深度缓冲。
    DescriptorRange AllocateRtv(uint32_t count);
    DescriptorRange AllocateDsv(uint32_t count);

    ID3D12DescriptorHeap* GetCbvSrvUavHeap() const { return m_cbv_srv_uav_heap.Get(); }
    ID3D12DescriptorHeap* GetSamplerHeap()   const { return m_sampler_heap.Get(); }

    // 当前已经用掉多少（用于诊断"堆是不是快满了"）
    struct Usage
    {
        uint32_t frame_slot_used { 0 };
        uint32_t frame_slot_capacity { 0 };
        uint32_t persistent_used { 0 };
        uint32_t persistent_capacity { 0 };
    };
    Usage GetUsage(uint32_t frame_slot) const;

private:
    ID3D12Device* m_device { nullptr };
    uint32_t      m_frames_in_flight { 2 };

    ComPtr<ID3D12DescriptorHeap> m_cbv_srv_uav_heap;
    ComPtr<ID3D12DescriptorHeap> m_sampler_heap;

    uint32_t m_cbv_srv_uav_increment { 0 };
    uint32_t m_sampler_increment { 0 };

    // 当前 frame slot。每帧分配的**带起点**由它决定 ——
    // 不同 slot 用堆里不同的区段，所以两个 slot 同时在飞也不会互相踩。
    uint32_t m_current_frame_slot { 0 };

    // 每帧区里当前 slot 的带内游标。ResetFrameSlot 归零。
    uint32_t m_frame_cursor { 0 };

    // 常驻区游标（位于所有 frame slot 区段之后）。永不归零。
    uint32_t m_persistent_cursor { 0 };
    uint32_t m_persistent_sampler_cursor { 0 };

    // RTV / DSV 堆与游标。非 shader-visible，各自独立。
    static constexpr uint32_t kPersistentRtv = 64;
    static constexpr uint32_t kPersistentDsv = 16;
    ComPtr<ID3D12DescriptorHeap> m_rtv_heap;
    ComPtr<ID3D12DescriptorHeap> m_dsv_heap;
    uint32_t m_rtv_increment { 0 };
    uint32_t m_dsv_increment { 0 };
    uint32_t m_rtv_cursor { 0 };
    uint32_t m_dsv_cursor { 0 };
};

} // namespace Daedalus::RHI
