#pragma once
//
// D3D12 后端实现 —— 私有头
//
// 【允许出现 ID3D12*/D3D12_/DXGI 的地方就是这里和同目录的 .cpp】
// 这个约束是可机械检验的：runtime/CMakeLists.txt 里的 DaedalusRHIBoundaryCheck
// 目标会 grep 公共层，一旦后端类型泄漏到 rhi/*.hpp 或 renderer/ 就直接构建失败。
//
#include "runtime/core/thread/thread_id.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/resource_pool.hpp"
#include "runtime/render/rhi/d3d12/d3d12_descriptor_allocator.hpp"
// Device 的接口里有 MapBuffer，它返回 CommandList::MappedBuffer ——
// 一个**嵌套类型**。前向声明 CommandList 不足以声明返回它的函数，
// 编译器必须看到 MappedBuffer 的完整定义。
//
// 这也顺带说明了一件事：把 MappedBuffer 放在 CommandList 里是次优的
// —— 它俩的依赖方向本来应该是 Device 不依赖 CommandList。
// 更干净的做法是把它提到 rhi/types.hpp 里。现在先记下这个取舍。

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Daedalus::RHI
{

// COM 智能指针。Release 语义是 COM 自己的 AddRef/Release，
// 与我们在 RHI 层拒绝引用计数并不矛盾：
//   - COM 引用计数管理的是「驱动对象表里的对象何时可以销毁」，范围限于后端内部；
//   - RHI 层的 Handle{index, generation} 管理的是「上层能否安全引用某个资源」，
//     它还要回答「GPU 是否还在用」这个 COM 回答不了的问题。
using Microsoft::WRL::ComPtr;

class D3D12CommandList;
class D3D12Device;

// ─────────────────────────────────────────────────────────────────────
// 命令列表的帧内状态
//
// 为什么单独抽一个结构体、并且用 shared_ptr 共享：
// D3D12Device 需要知道「用户这一帧到底录了东西没有」（否则不该提交空列表），
// 而 CommandList 需要知道「自己是否在录制中」。两者必须看到同一份状态 ——
// 各存一份副本是必然出错的写法。
//
// 用 shared_ptr 而不是裸指针，是为了避免「Device 已经回收了状态、
// 上层还拿着 CommandList* 来调 Begin()」这类悬垂访问。
// ─────────────────────────────────────────────────────────────────────
struct D3D12CommandListState
{
    bool any_recording{false};  // 这一帧是否有人调用过 Begin()
    bool is_open{false};  // 当前是否处于录制中
};

// ─────────────────────────────────────────────────────────────────────
// 一个帧槽的全部状态
//
// 【为什么要把五样东西收进一个结构体】
//
// 它们原本是**五个并行数组**，全部按 slot 下标对齐：
//
//     m_command_allocators[slot]
//     m_command_lists[slot]
//     m_command_list_wrappers[slot]
//     m_command_list_states[slot]
//     m_frame_fence_values[slot]
//
// 而"它们必须一起改"的地方有**五处**（创建 / 两处清理 /
// BeginFrame / EndFrame）。这个形状本项目已经修过一次 ——
// 后备缓冲当时也是"五个并行数组"，修法是把它们并进池条目，
// 顺手删掉了 `FindBackBufferIndex`。
//
// 【为什么现在也修】判据不是"现在对不对"，而是"加第六个字段时会不会漏"。
// 漏掉的症状**不报错**：某个 slot 的包装对象还是上一帧的。
// 并成一个结构体之后，那种漏改变成编译错误。
//
// 【与 Vulkan 侧的对照】vulkan_device.hpp 里的 `FrameSlot` 早就是这个形状。
// 两个后端用同一种方式表达同一个概念，读的人不必在两套结构之间翻译。
// ─────────────────────────────────────────────────────────────────────
struct D3D12FrameSlot
{
    // 【命令列表为什么每帧重新创建，而不是预先创建 N 个循环复用】
    //
    // 一开始的实现是「每 frame slot 一个长期存在的 CommandList + CommandAllocator，
    // BeginFrame 里 Reset」。这个结构有一个难以收场的失败模式，实测（rhi_probe
    // --selftest）反复撞到：
    //
    //   ID3D12CommandAllocator::Reset() 只在"有命令列表正在录制并引用它"时
    //   返回 E_FAIL（见 MS 文档）。一旦某帧因为误用（End() 先于 Begin()、
    //   或 Begin() 后忘了 End()）让列表停在打开状态，那个 slot 的分配器
    //   就再也 Reset 不了 —— 而且设备没被移除、也没有其它错误线索，
    //   排查成本极高。
    //
    // 改成"每帧创建、帧末释放"之后，这个失败模式在结构上就不存在了：
    // 分配器与命令列表的绑定生命周期被严格限制在**帧内**，帧结束必然
    // 一起释放。代价是每帧一次 CreateCommandList（微秒级），
    // 换来的是状态机不再有跨帧的中间态。
    //
    // 这是本项目第三次遇到同一条原则：**不要让状态跨越帧边界存活**。
    //   1) 命令列表不要带着"打开"状态进入下一帧
    //   2) 分配器不要带着"被用过但没提交"的状态进入下一帧
    //   3) 干脆让它们只在帧内存在
    //
    // 【一个容易读错的地方：分配器与命令列表的生命周期**不同**】
    // 它们现在住在同一个结构体里，但分配器长期持有、每帧 Reset，
    // 而列表与包装对象**每帧创建、帧末释放**。结构体只是把它们
    // 按 slot 归拢，不是让它们同生共死。
    ComPtr<ID3D12CommandAllocator> allocator;  // 跨帧存在，每帧 Reset

    ComPtr<ID3D12GraphicsCommandList> list;  // 帧内有效
    std::unique_ptr<D3D12CommandList> wrapper;  // 帧内有效
    std::shared_ptr<D3D12CommandListState> state;

    // 本 slot 最后一次 signal 的 fence 值。BeginFrame 等它。
    uint64_t fence_value{0};
};

// ─────────────────────────────────────────────────────────────────────
// 交换链
//
// 【为什么后备缓冲放在这里，而不是每帧调 swapchain->GetBuffer(i)】
// GetBuffer 每次都返回同一个 COM 对象、并且**每次都增加引用计数**。
// 每帧调两次而不释放，就是一路泄漏到显存耗尽 —— 而且调试层要跑到
// 很后面才会报"资源仍在使用"。
//
// 正确做法：创建交换链时取一次、长期持有；重建时（resize）释放并重取。
//
// 【每个缓冲都要有自己的 RTV】
// flip model 下后备缓冲在轮转，GetCurrentBackBufferIndex() 每帧可能不同。
// 所以 RTV 是按缓冲下标建的，不是"一个 RTV 每帧重指"。
//
// 【current_state 的作用】
// 记录每个后备缓冲当前处于什么状态，用于：
//   1) Transition 的 before 校验（写错立刻发现，而不是等画面出问题）
//   2) 同状态转换时跳过 barrier（每次 barrier 都是真实的 GPU 等待）
// ─────────────────────────────────────────────────────────────────────
struct D3D12SwapChain
{
    ComPtr<IDXGISwapChain3> swap_chain;
    HWND hwnd{nullptr};
    ComPtr<ID3D12DescriptorHeap> rtv_heap;

    uint32_t width{0};
    uint32_t height{0};
    uint32_t buffer_count{0};
    TextureFormat format{TextureFormat::B8G8R8A8_UNORM};
    bool vsync{true};
    bool allow_tearing{false};

    // ── 创建时用的 flags。**ResizeBuffers 必须传一模一样的**────────
    //
    // 【为什么单独存一份，而不是每次现算】
    // `ResizeBuffers` 的 Flags 参数语义是"新交换链的 flags"，**不是增量**。
    // 传少了就会静默地把创建时的 flag 丢掉 —— 不报错，只是行为变了。
    //
    // 原来那里是现算的 `allow_tearing && !vsync ? ALLOW_TEARING : 0`，
    // 于是**将来**加任何一个创建期 flag 都会在第一次 resize 之后消失。
    // 把创建时真正用过的值存下来，两处就不可能分叉。
    //
    // 【它是怎么被发现的】排查退出崩溃时试过加
    // `FRAME_LATENCY_WAITABLE_OBJECT` —— 那个实验失败了（见
    // d3d12_swapchain.cpp 里 `swap_desc.Flags` 处的完整记录），
    // 但它顺带暴露了这个隐患：一旦有创建期 flag，现算就会丢。
    UINT create_flags{0};

    // 本交换链在 m_swap_chains 里的下标。
    // 后备缓冲条目要用它反查"我属于哪个交换链"——把一个句柄解析成条目之后，
    // 还能沿条目回到交换链（例如 Present、Resize 需要知道链的配置）。
    uint32_t swap_chain_index{0xFFFFFFFFu};

    ComPtr<ID3D12Resource> depth_buffer;
    TextureHandle depth_handle{};

    // ── 后备缓冲：只留句柄，其余字段全部进纹理池 ─────────────────
    //
    // 【这里原来是五个并行数组】
    //     back_buffers          资源（ComPtr）
    //     rtv_handles           RTV 描述符
    //     current_state         资源状态
    //     back_buffer_handles   RHI 句柄
    //     back_buffer_infos     尺寸/格式
    //
    // 五个数组描述的是**同一批对象**，而它们必须手工保持同步 ——
    // 任何一处漏改都会产生"句柄指向 A、状态记的是 B"这类错误，
    // 而那种错误不报错、只表现为画面不对。
    //
    // 现在这些字段全部落在 D3D12TextureEntry 里（同一个对象的字段
    // 天然同步），交换链只保留句柄数组。
    //
    // 【为什么原来要把 TextureInfo 存下来，而不是每次现查】
    // SetRenderTargets 需要知道目标尺寸来设 viewport —— 而 viewport
    // 忘了设的表现是"什么都没画出来"，且调试层不报错。现查要问 DXGI
    // （GetDesc1），存下来则是一次数组访问。
    // 并进池之后这条理由仍然成立，只是数据现在与句柄同源。
    std::vector<TextureHandle> back_buffer_handles;
};

// ─────────────────────────────────────────────────────────────────────
// 纹理条目（M4）
//
// 【RTV/DSV 必须与纹理一起创建并长期持有】
// 每帧现建现毁 RTV/DSV 会同时造成描述符堆碎片与泄露 ——
// 它们是"指向资源的视图"，资源活着的时候它们就该活着。
// 所以 CreateTexture 时按 is_render_target / is_depth_stencil 建好，
// 之后 GetRTV/GetDSV 只是查表。
// ─────────────────────────────────────────────────────────────────────
struct D3D12TextureEntry
{
    ComPtr<ID3D12Resource> resource;
    Device::TextureInfo info;
    ResourceState state{ResourceState::Common};
    // 每 mip 一个 RTV。教学阶段 mip_levels 恒为 1，但数组留着，
    // 这样加 mipmap 链时不用改结构。
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> rtvs;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    bool has_dsv{false};
    std::string name;

    // ── 后备缓冲的标记 ───────────────────────────────────────────
    //
    // 【为什么后备缓冲要进纹理池（本轮结构修正）】
    //
    // 在此之前后备缓冲有一整套自己的数组（back_buffers / rtv_handles /
    // current_state / back_buffer_handles / back_buffer_infos），
    // 也就是**五个并行数组描述的是同一批对象**。后果有两个：
    //
    //   ① 每个操作都要先问"这是后备缓冲还是纹理"——
    //      ResolveResource / GetTextureInfoOf / GetTrackedState /
    //      SetTrackedState / GetRTV / GetDSV **六处都有同一对分支**
    //   ② 解析成本是 O(交换链数 × 后备缓冲数)：`FindBackBufferIndex`
    //      在每次句柄解析时线性搜索，而它在每次 draw 的路径上
    //
    // 并进池之后，六处分支塌缩成一次查表，解析变成 O(1)。
    //
    // 【代价是池里多了一个"这一项不归我管"的状态】
    // 这是必要的：后备缓冲的资源由 DXGI 拥有，池只是持有引用；
    // 而纹理是池自己创建的，销毁要还 RTV 描述符与回收槽位。
    // 两者必须区分，否则 Destroy(后备缓冲句柄) 会去释放 DXGI 的资源。
    uint32_t swap_chain_index{0xFFFFFFFFu};
    bool is_back_buffer{false};
};

// ─────────────────────────────────────────────────────────────────────
// 采样器条目
//
// 【这里有一个两个后端之间的真实不对称，值得记住】
//
//   Vulkan 有 VkSampler **对象**：CreateSampler 真的创建一个驱动对象，
//   它是一个独立的、可长期持有的东西。
//
//   D3D12 **没有**采样器对象 —— 只有"采样器描述符"，而且它必须被写进
//   一个采样器描述符堆里才能用。换句话说 D3D12 里"采样器"是
//   **描述符内容**，不是对象。
//
// 所以这个结构体在 D3D12 后端里只保存 desc，等 CreateBindGroup 时
// 才把它写进描述符堆。看起来像"绕了一圈"，但这不是绕 ——
// 抽象层的职责正是把这个不对称抹平：上层看到的是"一个采样器句柄"，
// 两个后端各自用自己的形状去实现它。
//
// 反过来说，如果抽象层照抄 D3D12 的形状（"采样器就是描述符"），
// 那么 Vulkan 后端就得在每个 BindGroup 里重复创建 VkSampler 对象 ——
// 那既是浪费，也会让"同一个采样器被多个 BindGroup 引用"这种正常用法
// 变成资源泄漏。**照抄一方的形状，另一方就要付代价。**
// ─────────────────────────────────────────────────────────────────────
struct D3D12SamplerEntry
{
    SamplerDesc desc;
    std::string name;
};
// ─────────────────────────────────────────────────────────────────────
// 着色器条目
//
// D3D12 没有着色器对象 —— 这里只是把字节码存起来，等建 PSO 时用。
// 保留 stage 与 format 是为了在建 PSO 时做**主动校验**：
// 把 PS 当 VS 传进管线会得到一个"能创建但画不出东西"的 PSO，
// 而在这里报错能直接指出问题。
// ─────────────────────────────────────────────────────────────────────
struct D3D12ShaderEntry
{
    ShaderStage stage{ShaderStage::None};
    ShaderBytecodeFormat format{ShaderBytecodeFormat::DXIL};
    std::vector<uint8_t> bytecode;
    std::string name;
};

// ─────────────────────────────────────────────────────────────────────
// 绑定布局条目（= root signature + 绑定映射）
//
// set_to_parameter 是 PipelineLayoutDesc 到 root parameter 下标的映射。
// 绑定时要按它调用 SetGraphicsRootDescriptorTable(set_to_parameter[set])。
//
// 【为什么要显式存这个映射】
// 一个 set 可能被拆成两个 root parameter（CBV/SRV/UAV 一组、Sampler 一组），
// 所以下标不能简单用 set 值推。存下来既避免重复推导，也让"绑错表"
// 这种错误在实现上不容易发生。
// ─────────────────────────────────────────────────────────────────────
struct D3D12DeviceLayoutParameterMap
{
    // set 值 -> root parameter 下标（CBV/SRV/UAV 那一组）；0xFFFFFFFF 表示该 set 无此类资源
    //
    // 【按 set **值**索引，不是按 sets 数组里的位置】
    // 这一点在实现里曾经搞错过（见 BuildParameterMap 的说明），
    // 症状是"只声明了 set 2 时 CreateBindGroup 报 set 2 out of range"。
    // 数组长度 = 最大 set 号 + 1，所以 set 0/1/2/3 里只用 2 也能正确查表。
    std::vector<uint32_t> srv;
    // set 值 -> root parameter 下标（Sampler 那一组）；0xFFFFFFFF 表示该 set 无采样器
    std::vector<uint32_t> sampler;
    // set 值 -> 该 set 是否在 layout 里声明过。
    // 【为什么单独存一个 present 数组，而不是用 srv/sampler != 0xFFFFFFFF 判断】
    // 一个 set 可以只含采样器、或只含 CBV/SRV/UAV —— 用那两个数组判断
    // 会把"声明过但那一类为空"误判成"没声明过"。这个区别在报错信息里
    // 很重要：一个是"你写错了 set 号"，另一个是"你的 set 里没有这类资源"。
    std::vector<bool> present;
    // push constant 的 root parameter 下标；0xFFFFFFFF 表示没有
    uint32_t push_constant{0xFFFFFFFFu};
};

struct D3D12PipelineLayoutEntry
{
    ComPtr<ID3D12RootSignature> root_signature;
    D3D12DeviceLayoutParameterMap map;
    uint32_t push_constant_size{0};
    std::string name;
};

// ─────────────────────────────────────────────────────────────────────
// PSO 条目
//
// 【缓存键为什么就在这里算】
// 设计文档建议把 PSO 数量当首等 KPI 管（目标整帧两位数）。
// 缓存的判据是"所有影响 PSO 的字段都相同"，而这份结构的字段就是
// PSO 的全部输入 —— 所以把 hash 放在这里，等于让缓存键与
// PSO 的定义强制同步：**新增一个字段就会自动进入缓存键**，
// 不会出现"忘了把新状态加进 hash 导致复用错误的 PSO"这类隐蔽 bug。
// ─────────────────────────────────────────────────────────────────────
struct D3D12PipelineEntry
{
    ComPtr<ID3D12PipelineState> pipeline_state;
    PipelineLayoutHandle layout{};
    std::string name;
    // 供 the PSO KPI result line 使用
    uint64_t content_hash{0};
    uint32_t first_used_frame{0};
};

// ─────────────────────────────────────────────────────────────────────
// 缓冲条目（M4 的第一块）
//
// 【堆类型由用途决定，不能一律用 UPLOAD】
// 把静态几何放进 UPLOAD 堆是最常见的"能跑但慢十倍"的错误 ——
// 它走的是 PCIe 总线而不是显存。选堆的规则写在 ChooseHeapType 里。
// ─────────────────────────────────────────────────────────────────────
struct D3D12BufferEntry
{
    ComPtr<ID3D12Resource> resource;
    uint64_t size{0};
    // 顶点/索引缓冲的步长。用于 IASetVertexBuffers —— 它必须与 PSO
    // 输入布局里的 stride 一致，不一致的表现是"顶点数据错位"，
    // 画出乱七八糟的形状且不报错。
    uint32_t stride{0};
    BufferUsage usage{BufferUsage::None};
    D3D12_HEAP_TYPE heap_type{D3D12_HEAP_TYPE_DEFAULT};
    // 缓冲当前状态。与纹理一样需要跟踪 —— Transition 的 before 写错
    // 会触发调试层报错，这是我们发现同步问题的依据。
    ResourceState state{ResourceState::Common};
    // 最近一次回读拷贝实际使用的行距。由 CopyTextureToBuffer 填入，
    // MapBuffer 把它回报给调用方（见 MappedBuffer::row_pitch）。
    uint32_t readback_row_pitch{0};
    // 常驻映射的指针（只对 CPU 可见的堆有效）。
    // 常驻映射是 D3D12 的推荐做法：Map 一次、之后一直写，
    // 比每次 Map/Unmap 便宜得多（后者每次都要做一次同步）。
    void* mapped{nullptr};
    std::string name;
};

// ─────────────────────────────────────────────────────────────────────
// BindGroup 条目
//
// 【描述符在创建时就写好，绑定只是换一个 GPU 指针】
//
// 这是"描述符与绘制解耦"的关键：CreateBindGroup 时把 CBV/SRV/UAV
// 写进描述符堆的常驻区；绑定时只需 SetGraphicsRootDescriptorTable
// 指向那段区间。所以换材质/换常量缓冲的代价是一次指针赋值，
// 而不是重写一堆描述符。
//
// 对比 UE 的处境：它的 RDG 文档写明 *"Binding a pipeline state on the
// command list invalidates all shader bindings"* —— 换 PSO 之后所有
// 绑定都要重做。我们的 layout 与 PSO 分离，所以没这个问题。
// ─────────────────────────────────────────────────────────────────────
struct D3D12BindGroupEntry
{
    uint32_t set{0};
    // CBV/SRV/UAV 那一组的描述符区间（对应 layout 的 map.srv[set]）
    DescriptorRange srv_range;
    // Sampler 那一组（对应 layout 的 map.sampler[set]）；count==0 表示该 set 无采样器
    DescriptorRange sampler_range;
    std::string name;
};

class D3D12Device final : public Device
{
public:
    D3D12Device();
    ~D3D12Device() override;

    // 不是虚函数：后端自己的初始化 / 关闭流程，Device 接口不需要知道
    bool Initialize(const DeviceDesc& desc);
    void Shutdown();

    // ── Device 接口 ─────────────────────────────────────────────
    BackendApi GetBackendApi() const override
    {
        return BackendApi::D3D12;
    }
    const DeviceCaps& GetCaps() const override
    {
        return m_caps;
    }

    void BeginFrame() override;
    FrameResult EndFrame() override;
    DeviceStatus GetStatus() const override;
    uint32_t GetFrameIndex() const override
    {
        return m_frame_index;
    }

    // ── 线程归属（T1）─────────────────────────────────────────────
    //
    // **设备由谁创建，就归谁。** 在 `Initialize` 里记下创建线程的 id。
    //
    // 【为什么不是"某个固定的渲染线程"】
    // 因为两种渲染模式下它不同，而规则是同一条 —— 见
    // `core/thread/thread_affinity.hpp` 的文件头。
    //
    // 【为什么不是"每帧记一次"】
    // 曾经的设计是在 `BeginFrame` 里记下调用者（"帧所有者"）。落地时发现
    // 那样**盖不住帧外的调用**：资源创建、`GetCurrentBackBuffer` 在
    // 帧的生命周期之外也会发生，而它们恰恰是渲染线程化之后最需要搬的部分。
    // 改成"记住创建设备的那条线程"之后，覆盖范围变成全部，而且
    // 两种模式下**不需要分支** —— 模式只决定是谁调了 `Device::Create`。
    ThreadId GetRenderOwner() const override
    {
        return m_render_owner;
    }
    // 绝对帧号（单调递增，不回绕）。供"首次使用帧"之类的诊断用。
    uint32_t GetAbsoluteFrame() const
    {
        return m_absolute_frame;
    }
    void WaitIdle() override;

    SwapChainHandle CreateSwapChain(const SwapChainDesc& desc) override;
    void DestroySwapChain(SwapChainHandle handle) override;
    void ResizeSwapChain(SwapChainHandle handle, uint32_t width, uint32_t height) override;
    TextureHandle GetCurrentBackBuffer(SwapChainHandle handle) override;
    SwapChainInfo GetSwapChainInfo(SwapChainHandle handle) const override;
    ShaderBytecodeFormat GetShaderBytecodeFormat() const override;

    BufferHandle CreateBuffer(const BufferDesc& desc) override;
    TextureHandle CreateTexture(const TextureDesc& desc) override;
    SamplerHandle CreateSampler(const SamplerDesc& desc) override;
    ShaderHandle CreateShader(const ShaderDesc& desc) override;
    PipelineLayoutHandle CreatePipelineLayout(const PipelineLayoutDesc& desc) override;
    PipelineHandle CreateRenderPipeline(const RenderPipelineDesc& desc) override;
    BindGroupHandle CreateBindGroup(const BindGroupDesc& desc) override;

    BufferInfo GetBufferInfo(BufferHandle handle) const override;
    TextureInfo GetTextureInfo(TextureHandle handle) const override;
    void SetResourceState(TextureHandle handle, ResourceState state) override;
    void SetResourceState(BufferHandle handle, ResourceState state) override;

    // ── 状态记账（后端内部 + 校验用）──────────────────────────────
    // 纹理侧的一对（GetTrackedState / SetTrackedState）已在上方声明，
    // 实现在 d3d12_swapchain.cpp —— 后备缓冲的状态存在交换链里、
    // 不在纹理池里，所以两者必须一起处理。
    //
    // 下面是缓冲区侧对应的一对，实现在 d3d12_buffer.cpp。
    // 【为什么以前没有这一对】缓冲区的状态只写在 D3D12BufferEntry::state 里，
    // 没有任何查询路径 —— 于是带缓冲区的 Transition 完全不校验 before，
    // 而纹理那条路径校验。同一个抽象层里两条路径的校验强度不一样，
    // 这本身就是缺陷。补齐 BufferInfo::current_state 之后才有可能一致。
    bool GetTrackedBufferState(BufferHandle handle, ResourceState& out) const;
    void SetTrackedBufferState(BufferHandle handle, ResourceState state);

    TextureCopyRequirements QueryTextureCopyRequirements(const TextureCopy& region) const override;

    // 回读用的映射。实现在 d3d12_buffer.cpp，时机约束见 device.hpp 的说明。
    MappedBuffer MapBuffer(BufferHandle handle) override;
    void UnmapBuffer(BufferHandle handle) override;

    void Destroy(BufferHandle handle) override;
    void Destroy(TextureHandle handle) override;
    void Destroy(SamplerHandle handle) override;
    void Destroy(ShaderHandle handle) override;
    void Destroy(PipelineHandle handle) override;
    void Destroy(PipelineLayoutHandle handle) override;
    void Destroy(BindGroupHandle handle) override;

    CommandList* GetCommandList() override;

    MemoryStats GetMemoryStats() const override;
    PipelineStats GetPipelineStats() const override;
    TransitionStats GetTransitionStats() const override;

    void SetObjectName(BufferHandle handle, const char* name) override;
    void SetObjectName(TextureHandle handle, const char* name) override;
    void SetObjectName(PipelineHandle handle, const char* name) override;

    // ── 后端内部使用的访问器 ────────────────────────────────────
    // 上层永不接触这些。它们只对同目录的 d3d12_command_list.cpp 等可见。
    ID3D12Device* GetD3D12Device() const
    {
        return m_device.Get();
    }
    ID3D12CommandQueue* GetD3D12Queue() const
    {
        return m_command_queue.Get();
    }

private:
    // ── 只有同目录的后端实现可以访问内部解析接口 ─────────────────
    //
    // 【为什么用 friend 而不是把这些方法改成 public】
    // 它们需要 ID3D12* 与 D3D12_* 类型（GetRTV 的参数就是
    // D3D12_CPU_DESCRIPTOR_HANDLE）。一旦 public，它们就进入了
    // Device 的抽象接口 —— 而 Device 是公共层，不许出现后端类型。
    //
    // 所以规则是：Device 的**公共**接口只对上层的渲染器；
    // 后端实现之间的协作走 private + friend。
    // 这把"后端内部"与"抽象层"的边界落到了编译器能强制的地方。
    friend class D3D12CommandList;

    // 挑选适配器：按显存大小排序，能正确跳过虚拟显示适配器
    ComPtr<IDXGIAdapter4> ChooseAdapter(const DeviceDesc& desc, bool& out_is_software);
    void FillCaps(IDXGIAdapter4* adapter, const DeviceDesc& desc);
    void SetupDebugLayer(const DeviceDesc& desc);

    // ── 上传（staging）────────────────────────────────────────────
    //
    // 把一块 CPU 内存搬进一个资源，必要时经由 staging 缓冲中转。
    // 两者都返回 false 表示失败（也已打印原因）。
    //
    // 【为什么这对方法在 Device 上，而不是各自写在 buffer/texture 里】
    // 因为"经 staging 中转"这件事本身需要：新建命令列表 -> 拷贝 ->
    // 提交 -> 等待。这段流程与资源是缓冲还是纹理无关，而它需要
    // 队列、fence、事件句柄 —— 全是 Device 的私有状态。
    // 写在两边就会有两份几乎相同、但迟早不一致的提交逻辑。
    //
    // 【调用时机为什么不影响正确性 —— 这是设计里唯一一处"故意不一致"】
    // 见 .cpp 里的详细说明。简单说：录制期之外走一次性提交（立即完成），
    // 录制期之内把拷贝录进**当前**命令列表（不打断这一帧的批处理）。
    // 两条路径的可观察结果完全相同，只是代价不同。
    //
    // 具体的提交辅助函数是 .cpp 里的文件局部实现 —— 它只被这两个方法
    // 使用，没有理由出现在头文件里。
    //
    // 【created_state / final_state 为什么要传进来 —— 这是一次 bug 修正】
    // 第一版实现里我把 barrier 的 StateBefore 写成了 COMMON，因为
    // "资源不是刚创建吗，那就是 COMMON"。那是错的：CreateBuffer 按
    // **最终用途**创建资源（顶点缓冲创建时就在 VERTEX_AND_CONSTANT_BUFFER）。
    // 于是 barrier 声明了一个与事实不符的 StateBefore ——
    // 正是这一轮刚被改成硬错误的那类错误，只不过这次犯在了后端内部。
    //
    // 修正后的约定：**带 initial_data 的资源一律创建在 COPY_DEST**，
    // 上传完再转到它的最终状态。这样转换链是确定的，不依赖"资源碰巧
    // 创建在哪个状态"，也不需要在后端里反推它。
    bool UploadBufferInitialData(ID3D12Resource* dst,
                                 uint64_t size,
                                 const void* src,
                                 D3D12_RESOURCE_STATES final_state,
                                 const char* debug_name);
    bool UploadTextureInitialData(ID3D12Resource* dst,
                                  const D3D12_RESOURCE_DESC& desc,
                                  TextureFormat format,
                                  const void* src,
                                  D3D12_RESOURCE_STATES final_state,
                                  const char* debug_name);

    // ── 资源解析：把 RHI 句柄映射回 D3D12 对象 ──────────────────
    //
    // 这些是后端内部接口，给同目录的 d3d12_command_list.cpp 用。
    // 之所以做成 Device 的方法而不是自由函数：解析需要访问交换链
    // 与资源池，而它们都是 Device 的私有状态。
    ID3D12Resource* ResolveResource(TextureHandle handle) const;
    ID3D12Resource* ResolveResource(BufferHandle handle) const;
    // 后备缓冲当前处于什么状态。找不到返回 false。
    bool GetTrackedState(TextureHandle handle, ResourceState& out) const;
    void SetTrackedState(TextureHandle handle, ResourceState state);
    // 取一个纹理已创建好的 RTV / DSV。
    //
    // 【为什么是"取"而不是"建"】
    // RTV 的描述符必须在创建资源时分配并长期持有 —— 每帧现建现毁
    // 会同时造成描述符堆碎片与泄露。交换链的后备缓冲在建链时就建好 RTV，
    // M4 的离屏渲染目标也在 CreateTexture 时建好。这里只负责查表。
    bool GetRTV(TextureHandle handle, D3D12_CPU_DESCRIPTOR_HANDLE& out) const;
    bool GetDSV(TextureHandle handle, D3D12_CPU_DESCRIPTOR_HANDLE& out) const;
    bool GetTextureInfoOf(TextureHandle handle, TextureInfo& out) const;
    // 【FindBackBufferIndex 已删除】
    // 它做的是"线性搜索所有交换链的所有后备缓冲，看这个句柄是不是其中之一"，
    // 而那是**两套命名空间**才需要的操作。后备缓冲现在是纹理池里的条目，
    // 解析走 m_textures.Get(handle) —— O(1)，而且不需要问"它是哪一类"。
    //
    // 顺带一提：这个函数曾经是一个真实 bug 的现场 —— 纹理池与后备缓冲
    // 各用各的计数器、都从 1 开始，于是深度缓冲的句柄与某张后备缓冲
    // 完全相同，它把深度缓冲误判成后备缓冲，导致 viewport 变成 1x1
    // 且**一个错误都不报**。两套命名空间不只是慢，它还会制造这类错误。

    // 呈现当前交换链。由 EndFrame 调用。
    // 返回 false 表示设备已丢失（DEVICE_REMOVED / DEVICE_RESET），调用方应停止。
    bool PresentSwapChain();

    // ── 句柄池（M3 阶段的简单版本）────────────────────────────────
    //
    // 【为什么现在不做成泛型 ResourcePool<T>】
    // M4 会引入真正的池子（带空闲链表、generation 校验、悬垂句柄断言）。
    // 现在只有一个 vector + 递增下标，够用且不会误导 —— 它**不做**
    // generation 校验，所以释放后再用的句柄不会被发现。
    // 明确写下这个局限，比让它看起来像个正经池子要好。
    //
    // 规则：M3 阶段创建的着色器 / 布局 / PSO 都是"只增不减"的，
    // 不允许 Destroy —— 那正是 M4 要解决的问题。
    ShaderHandle AddShader(D3D12ShaderEntry&& entry);
    PipelineLayoutHandle AddPipelineLayout(D3D12PipelineLayoutEntry&& entry);
    PipelineHandle AddPipeline(D3D12PipelineEntry&& entry);

    D3D12ShaderEntry* GetShaderEntry(ShaderHandle handle);
    D3D12PipelineLayoutEntry* GetPipelineLayoutEntry(PipelineLayoutHandle handle);
    D3D12PipelineEntry* GetPipelineEntry(PipelineHandle handle);
    D3D12BufferEntry* GetBufferEntry(BufferHandle handle);
    D3D12BindGroupEntry* GetBindGroupEntry(BindGroupHandle handle);
    D3D12TextureEntry* GetTextureEntry(TextureHandle handle);
    TextureHandle AddTexture(D3D12TextureEntry&& entry);

    BufferHandle AddBuffer(D3D12BufferEntry&& entry);
    BindGroupHandle AddBindGroup(D3D12BindGroupEntry&& entry);
    // 回读时后端实际使用的行距。
    //
    // 【为什么存在 Device 上而不是 Buffer 上】行距是**这次拷贝**的属性，
    // 不是缓冲的固有属性 —— 同一块缓冲可以被不同尺寸的拷贝复用。
    // 但 MapBuffer 只拿到缓冲句柄，所以把最近一次的行距记在这里。
    //
    // 局限（写下来免得以后踩）：对同一块缓冲做两次不同尺寸的拷贝后再
    // Map，拿到的会是最后一次的行距。教学阶段够用；真要做多目标回读时
    // 应该改成"每次拷贝返回一个行距值"。
    void SetReadbackRowPitch(BufferHandle handle, uint32_t row_pitch);
    uint32_t GetReadbackRowPitch(BufferHandle handle) const;

    D3D12DescriptorAllocator& GetDescriptorAllocator()
    {
        return m_descriptor_allocator;
    }
    const D3D12DescriptorAllocator& GetDescriptorAllocator() const
    {
        return m_descriptor_allocator;
    }

    // 采样器池的访问（CreateBindGroup 用它取 desc 并写进采样器堆）
    D3D12SamplerEntry* GetSamplerEntry(SamplerHandle handle);
    SamplerHandle AddSampler(D3D12SamplerEntry&& entry);

    // 按用途选堆类型。抽成独立函数是因为这是 M4 里最容易"能跑但慢"的一处。
    static D3D12_HEAP_TYPE ChooseHeapType(BufferUsage usage);

    // 把调试层 InfoQueue 里积压的消息打印出来并清空。
    //
    // 【为什么它很重要】D3D12 的许多失败只返回一个 E_INVALIDARG，
    // 而真正的原因（输入布局与着色器签名不匹配、格式非法、标志冲突……）
    // 只写在 InfoQueue 里。不主动读它，就只能靠猜。
    //
    // 两类严重程度的行为**不同**：
    //   CORRUPTION    调试层直接抛异常终止进程（消息读不到，
    //                 见 docs/known-issue-dxgi-teardown.md）
    //   ERROR/WARNING 只记进队列，调用方拿到 HRESULT 之后可以读出来
    void DumpDebugMessages(const char* context);
    // 把 PipelineLayoutDesc 的 set 列表展开成 set -> root parameter 下标的映射。
    // 必须与 CreatePipelineLayout 里 parameters 的压入顺序严格一致 ——
    // 所以两处刻意用同样的遍历顺序（每个 set 先 srv 后 sampler）。
    static D3D12DeviceLayoutParameterMap BuildParameterMap(const PipelineLayoutDesc& desc);

    // 退役队列：第 N 帧请求销毁的资源，等第 N + frames_in_flight 帧的 fence 通过后再释放。
    // 这就是为什么不需要 UE 那种全局 MPMC 收尸队列 —— 见设计文档决策 1、2。
    void RetireObject(std::function<void()>&& deleter);
    // 收割退役队列。`completed_fence` 是**这次真正等到**的栅栏值 ——
    // 只有戳号不高于它的条目才释放（见 .cpp 里的说明，D03）。
    void CollectRetiredObjects(uint32_t frame_slot, uint64_t completed_fence);

    // ─────────────────────────────────────────────────────────────────
    // 排空命令队列：等**包括 Present 在内**的全部工作结束
    //
    // 【为什么 WaitIdle() 不够 —— 这是一个真实存在的覆盖缺口】
    //
    // `EndFrame` 的顺序是「提交 → **Signal** → Present」，而不是
    // 「提交 → Present → Signal」。那个顺序对帧循环是**正确的**：
    // Signal 记录的是"这个 slot 的 GPU 工作到哪了"，放在 Present 之前，
    // BeginFrame 等本 slot 时就不会顺带把呈现也等了，N-buffering 的
    // CPU/GPU 重叠才成立（见 EndFrame 第 ⑥ 步的说明）。
    //
    // 代价是：**我们的 fence 从来不覆盖 Present。**
    // 于是 `WaitIdle()` 返回时，Present 的内部收尾可能仍在进行 ——
    // 而 Present 是 DXGI 的操作，它同样引用后台缓冲。
    //
    // 在那之后销毁交换链，DXGI 释放后台缓冲时会发现"资源仍在使用"，
    // 报 CORRUPTION 并直接终止进程（退出码 2173）。这正是退出崩溃的形态。
    //
    // 【为什么"再 Signal 一次并等待"能覆盖它】
    // `ID3D12CommandQueue::Signal` 是**队列有序**的：它排在已经入队的
    // Present 之后。所以这一次 Signal 完成，就意味着队列前面的东西
    // —— 包括 Present —— 都已经处理完。
    //
    // 这正是 `known-issue-dxgi-teardown.md` 里"建议的下一步"第 4 条说的
    // "加一次 Signal + 等待"，此前一直没做。它**不需要**额外的 DXGI flag，
    // 所以也就不会再碰 `ResizeBuffers` 那条被上一次实验弄坏的路径。
    // ─────────────────────────────────────────────────────────────────
    void DrainQueue();

    // ─────────────────────────────────────────────────────────────────
    // 释放交换链持有的后备缓冲引用
    //
    // 【为什么它必须是一个单独的函数】
    //
    // 后备缓冲的条目住在纹理池里（`back_buffer_handles` 存的是它们的句柄），
    // 而条目里的 `ComPtr<ID3D12Resource>` **持有 DXGI 资源的引用**。
    // 只把句柄数组 `clear()` 而不 Release 条目，等价于"只释放了引用的一部分"，
    // DXGI 会看到引用计数不为零。
    //
    // 【这里曾经漏了一处，而它的表现极难归因】
    //
    // 这段逻辑原本只写在 `ResizeSwapChain` 里，`DestroySwapChain` 没有 ——
    // 因为 `rhi_clear` 这类程序**从不 resize**，那条路径从来没被执行过，
    // 所以漏项也从来没被发现。
    //
    // 直到在调试器里拿到完整托管栈，才看清它的真实形态：
    //
    //     D3D12TextureEntry::~D3D12TextureEntry        <- 崩溃点在这里
    //     ResourcePool<D3D12TextureEntry,TextureTag>::~ResourcePool
    //     D3D12Device::D3D12ResourcePools::~D3D12ResourcePools
    //     D3D12Device::~D3D12Device
    //     Device::Destroy
    //
    // 也就是说：后备缓冲的引用一直活到**设备析构**，比交换链本身还晚。
    // 交换链早在 `DestroySwapChain` 交给退役队列、`Shutdown` 清空队列时就没了，
    // 而纹理池条目的 `ComPtr` 直到设备析构才释放。
    //
    // 【提取成一个函数的意义】"释放引用"是一份**清单**（见 ResizeSwapChain
    // 上方那段注释），而清单抄成两份就会漏项。一处实现、两处调用，
    // 是让这份清单不可能再分叉的唯一办法。
    // ─────────────────────────────────────────────────────────────────
    void ReleaseBackBufferReferences(D3D12SwapChain& chain);

private:
    // ── 核心对象 ────────────────────────────────────────────────
    ComPtr<IDXGIFactory6> m_factory;
    ComPtr<IDXGIAdapter4> m_adapter;
    ComPtr<ID3D12Device> m_device;
    ComPtr<ID3D12InfoQueue> m_info_queue;  // 仅 Debug 且开启了调试层时有效

    // ── 队列与同步 ──────────────────────────────────────────────
    // 单队列阶段：Graphics/Compute/Copy 三类都指向这一条队列。
    // 引入多队列时这里扩成数组，Device 接口不变。
    ComPtr<ID3D12CommandQueue> m_command_queue;
    ComPtr<ID3D12Fence> m_frame_fence;
    HANDLE m_fence_event{nullptr};
    uint64_t m_next_fence_value{1};

    // ── 每帧资源 ────────────────────────────────────────────────
    //
    // 【这里原本是五个并行数组，本轮并成了一个】
    // 五个数组都必须按 slot 下标对齐，而"必须一起改"的地方有五处。
    // 合并的理由、以及为什么那个形状值得修，写在上面的
    // `D3D12FrameSlot` 定义处 —— 那里是读的人会先看到的地方。
    //
    // 【顺带修掉的一处写法陷阱】
    // 原来是 `std::vector<ComPtr<T>>`，注释提醒过"不能写成
    // `ComPtr<vector<T>>`，因为 ComPtr 删除了拷贝赋值而 vector 需要它"。
    // 现在 ComPtr 是**结构体的成员**，那个陷阱连出现的形状都没有了 ——
    // 你没法把 `std::vector<D3D12FrameSlot>` 写成别的样子。
    // 附带的好处往往比主要的那个更耐用。
    std::vector<D3D12FrameSlot> m_frame_slots;

    // ── 退役队列（按 frame slot 分槽，**每条带栅栏戳**）────────────
    //
    // 【为什么每条要带栅栏戳（D03）】
    // 契约是"第 N 帧销毁的资源，等第 N + frames_in_flight 帧的栅栏通过
    // 之后才释放"。而原来的实现按**入队时落在哪个槽**来决定何时释放：
    //
    //     帧 N 中间 `Destroy` → 入队 `queue[N % F]`
    //     `BeginFrame(N+1)` → 等的是**本槽上一次**用它的那一帧的栅栏，
    //                          也就是帧 `N+1-F` 的 → 然后清空 `queue[N % F]`
    //
    // 帧 N 的 GPU 工作**没有被等过**，而它完全可能还在引用那个资源。
    // 所以实际等待是"0 帧"而不是"F 帧" —— 少等了整整一个流水线深度。
    //
    // 【修法：戳上"本帧结束时会被 signal 的那个值"】
    // `EndFrame` 在本帧内就已经把 `m_frame_slots[slot].fence_value` 设成了
    // 本帧要 signal 的值（见那里的顺序说明），所以**入队时就能拿到它** ——
    // 不必等帧结束。收割时改成"谁的值到了才放谁"。
    //
    // 【为什么不是"多等一帧"那种近似】因为在帧内销毁的物品，其栅栏戳
    // 与帧边界销毁的**不同**（前者是本帧的、后者是下一帧的）。近似会让
    // 其中一种要么多等要么少等，而两者都可观测。
    struct RetireEntry
    {
        // 必须已 signal 的栅栏值。0 表示"设备还没有过任何 signal"
        // （初始化期），那时直接释放是安全的（GPU 上没有任何东西）。
        uint64_t fence_stamp{0};
        std::function<void()> deleter;
    };
    std::vector<std::vector<RetireEntry>> m_retire_queue;

    // ── 交换链 ──────────────────────────────────────────────────
    // 用 shared_ptr：DestroySwapChain 要把整个对象交给退役队列，
    // 而队列在第 N+frames_in_flight 帧才执行 —— 中间可能有别的引用。
    std::vector<std::shared_ptr<D3D12SwapChain>> m_swap_chains;
    // 当前"正在呈现"的交换链。单窗口阶段只有一个，Present 时要用。
    D3D12SwapChain* m_active_swap_chain{nullptr};

    // ── 资源仓库 ─────────────────────────────────────────────────
    //
    // 【这里是结构修正的落点：7 个裸 vector -> ResourcePool<T> -> 收进一个结构】
    //
    // 第一步（缺陷 7）把 7 个 std::vector<Entry> 换成 ResourcePool<T>，
    // 解决了三件事：悬垂句柄检测、槽位回收、真实的存活计数。
    //
    // 第二步（缺陷 10，本轮）把这 7 个池 + 描述符分配器 + PSO 缓存
    // 收进**一个** D3D12ResourcePools，理由是：
    //
    //   它们是同一个职责的物化 —— "把句柄变成结构体"。
    //   在此之前它们以 9 个平铺成员的形式散在设备类里，
    //   于是"设备"与"资源仓库"这两个职责在代码形状上完全混在一起。
    //
    // 【为什么这确实是设计决策 2 的后果，而不是"类太大"】
    // 决策 2 说"资源是句柄 + 结构体，不是多态对象"。
    // 那句话的**实现形式**就是"一堆按类型分的池"，
    // 而池必须有人持有 —— 在只有一个多态入口（Device）的设计里，
    // 持有者只能是 Device。
    //
    // 所以修法不是"拆一个 ResourceManager 出来"（那会引入第二个
    // 需要互相引用的对象，而它们的关系是"设备创建资源、命令列表使用资源"，
    // 拆开只会让所有权更模糊）。修法是**让这个职责在代码里有名字**：
    // 一个结构体、一段说明、以及下面那组指回池的引用。
    struct D3D12ResourcePools
    {
        ResourcePool<D3D12ShaderEntry, ShaderTag> shaders;
        ResourcePool<D3D12PipelineLayoutEntry, PipelineLayoutTag> pipeline_layouts;
        ResourcePool<D3D12PipelineEntry, PipelineTag> pipelines;
        ResourcePool<D3D12BufferEntry, BufferTag> buffers;
        ResourcePool<D3D12BindGroupEntry, BindGroupTag> bind_groups;

        // 纹理池同时承载离屏纹理与交换链的后备缓冲 —— 见 D3D12TextureEntry
        // 的 is_back_buffer 说明。这是"同一个概念不该有两套数据结构"的落点。
        ResourcePool<D3D12TextureEntry, TextureTag> textures;
        ResourcePool<D3D12SamplerEntry, SamplerTag> samplers;

        // 描述符分配器与池放在一起：它管理的也是"资源的 GPU 侧表示"
        // （CBV/SRV/UAV 与采样器描述符），生命周期与池同步。
        D3D12DescriptorAllocator descriptor_allocator;

        // PSO 内容 hash -> 已创建的句柄。这是"PSO 数量 KPI"的执行机制。
        // 【为什么它在仓库里而不在设备上】它是 PSO 池的索引，不是设备状态。
        std::unordered_map<uint64_t, PipelineHandle> pipeline_cache;
        PipelineStats pipeline_stats;
    };
    D3D12ResourcePools m_resources;

    // 兼容别名：既有实现里的 m_buffers / m_textures / … 现在解析到仓库里。
    //
    // 【为什么是引用成员而不是 #define】
    // 第一版我写的是十来个 `#define m_buffers m_resources.buffers`。那是错的：
    // **宏没有作用域**，它们会泄漏到每一个包含 d3d12_device.hpp 的翻译单元，
    // 于是任何地方写 m_buffers 都会被悄悄改写 —— 包括别的类里同名的成员。
    // 在只有一个后端时它"能用"，但那只是因为还没有第二个地方用这个标识符。
    // 又一个"靠碰巧成立"的东西。
    //
    // 引用成员有作用域、类型安全，初始化顺序也确定（它们绑定的 m_resources
    // 在类内声明更早，见成员声明顺序）。
    //
    // 【为什么保留别名而不是改掉 40 多处调用点】
    // 本轮的目标是"让职责在结构上有名字"，不是重写所有调用点。
    // 别名让这次改动**只动结构、不动语义** —— 而一个 40 处改动的 diff
    // 会让"到底有没有改到行为"变得无法审查。
    //
    // 代价：它们参与对象大小（一个引用就是一个指针）。10 个引用 = 80 字节，
    // 对照这个类其余部分（几个 vector 与 ComPtr）可以忽略。
    ResourcePool<D3D12ShaderEntry, ShaderTag>& m_shaders{m_resources.shaders};
    ResourcePool<D3D12PipelineLayoutEntry, PipelineLayoutTag>& m_pipeline_layouts{
        m_resources.pipeline_layouts};
    ResourcePool<D3D12PipelineEntry, PipelineTag>& m_pipelines{m_resources.pipelines};
    ResourcePool<D3D12BufferEntry, BufferTag>& m_buffers{m_resources.buffers};
    ResourcePool<D3D12BindGroupEntry, BindGroupTag>& m_bind_groups{m_resources.bind_groups};
    ResourcePool<D3D12TextureEntry, TextureTag>& m_textures{m_resources.textures};
    ResourcePool<D3D12SamplerEntry, SamplerTag>& m_samplers{m_resources.samplers};
    D3D12DescriptorAllocator& m_descriptor_allocator{m_resources.descriptor_allocator};
    std::unordered_map<uint64_t, PipelineHandle>& m_pipeline_cache{m_resources.pipeline_cache};
    PipelineStats& m_pipeline_stats{m_resources.pipeline_stats};

    // ── 状态 ────────────────────────────────────────────────────
    DeviceCaps m_caps;

    // 本设备归哪条线程。
    //
    // 【为什么写成默认成员初始化器，而不是在 Initialize 里赋值】
    // 因为那样就存在一条"忘了赋值"的路径 —— 而忘了赋值的表现是
    // **检查永远放行、其它探针全绿**，也就是这个项目反复吃亏的
    // "检查在，但不会失败"。写成初始化器之后，构造函数一定会跑，
    // 于是那个状态**在结构上不存在**。
    //
    // 构造函数运行在调用 `Device::Create` 的那条线程上，所以这里的
    // `ThisThreadId()` 就是"创建线程" —— 正是我们要的那个值。
    ThreadId m_render_owner{ThisThreadId()};

    // ── "渲染已经停下"（D09）─────────────────────────────────────
    //
    // 由 Shutdown 在**排空 GPU 之后**置 true，之后 Destroy* /
    // DestroySwapChain / MapBuffer / WaitIdle 不再要求调用者是
    // 归属线程 —— 因为已经没有在飞的工作了。
    //
    // 【它为什么不是 m_initialized 取反】两者含义与**时机**都不同：
    // m_initialized 在清理末尾才置 false，而排空在开头 —— 两者之间
    // 那段窗口里"设备还有效、但 GPU 已经空了"，正是这些入口要的判据。
    //
    // 【它不需要同步】只在归属线程上写，而后的读要么也在那条线程上，
    // 要么在 Join 之后（此时写已经 happens-before）。
    bool m_render_stopped{false};

public:
    // 【D09】见 hi/device.hpp 上的契约说明。
    void SetRenderStopped(bool stopped) override
    {
        m_render_stopped = stopped;
    }

private:

    uint32_t m_frame_index{0};
    uint32_t m_frames_in_flight{2};
    // 单调递增的绝对帧号，用于判断"本 slot 的命令列表是否已为本帧重置过"。
    // m_frame_index 会回绕，不能用来做这个判断。
    uint32_t m_absolute_frame{0};
    bool m_initialized{false};
    // 设备已丢失（TDR / 驱动崩溃）。一旦为真，后续所有帧都不应继续提交。
    bool m_device_lost{false};
    // 公共状态（P1c/C1）。DeviceLost 是 sticky；OutOfDate 可由 Resize 清回。
    DeviceStatus m_status{DeviceStatus::Ok};
    uint64_t m_pending_retire_count{0};

    // ── 状态转换的自检计数 ──────────────────────────────────────
    //
    // 【为什么 D3D12 也要有，尽管这里的 before 校验是"拒绝"而不是"警告"】
    // 因为探针需要**一条能在两个后端上都跑、且能失败**的断言。
    // 在此之前，"Transition 的 before 写错时后端确实发现了"这件事
    // 在 D3D12 上只能靠人读日志（render_pass_probe 里那句
    // "the next message MUST be a rejection"），那不是判据。
    //
    // first_use_after_acquire 在 D3D12 上恒为 0：后备缓冲创建出来
    // 就是 D3D12_RESOURCE_STATE_PRESENT，不存在"实际是 UNDEFINED"
    // 这个中间态。所以跨后端只能断言 mismatched_before 相等（都是 0），
    // 不能断言这个字段。
    TransitionStats m_transition_stats;

    // 后备缓冲 RHI 句柄的分配计数器。
    // M4 引入 ResourcePool<T> 之后会并入统一的句柄分配器；
    // 现在它只是保证每个后备缓冲得到一个不重复的 index。
    // 后备缓冲与纹理共用的句柄编号计数器。
    //
    // 【必须是全局唯一的，不能各数各的】
    //
    // 踩过的坑：纹理池引入后我给它开了独立的计数器，而后背缓冲也有一个，
    // 两者**都从 1 开始**。于是深度缓冲（纹理池第 1 个）与某张后背缓冲
    // 得到了完全相同的 Handle{1, 1} —— 而句柄比较用 index + generation，
    // 两者 generation 又都是 1，所以 FindBackBufferIndex 会把深度缓冲
    // 误判成后背缓冲，导致：
    //     SetRenderTargets 拿到错误尺寸的 RTV -> viewport 变成 1x1
    //     -> 整个场景什么都不画，而且一个错误都不报
    //
    // 教训：**一个索引空间只能有一个分配器。**
    // 不同资源类型可以有各自的池，但编号必须来自同一个计数器 ——
    // 否则类型安全只是表面的：Handle<Tag> 只在编译期区分，
    // 运行期的解析是按整数下标查表的。
    uint32_t m_next_handle_index{1};

    // 采样器池。
    //
    // 【注意：这里没有对应的"句柄编号计数器"】
    // 句柄编号统一走上面的 m_next_handle_index —— 见那段说明里
    // 关于"一个索引空间只能有一个分配器"的教训。
    // 采样器自带一个池容器，但编号与缓冲/纹理共用同一个计数器。
    //
    // 那为什么还要池？因为池解决的是**下标到内容的映射**，
    // 而计数器解决的是**编号的唯一性**。两者是正交的：
    // 池可以有多个（各自管自己的类型），计数器只能有一个。
    //
    // （m_samplers 已经上移到上面的池区块 —— 那里 7 个池排在一起，
    //   而它原来孤零零地留在这里，是逐次添加留下的痕迹。）

    // 适配器挑选时用：记住当前候选里显存最大的那个
    SIZE_T m_selected_video_memory{0};
};

}  // namespace Daedalus::RHI
