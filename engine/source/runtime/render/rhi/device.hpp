#pragma once
//
// Device —— 抽象层的唯一入口
//
// 【抽象机制到此为止】
// 上层通过 Device* 基类指针调用，多态不再往下传染成 IRHIBuffer / IRHITexture 一族。
// 资源是句柄 + 结构体，不是多态对象。这是本设计与 UE 的重要区别：
// UE 的机制先行（60 个 FRHICommand* + 全套 FRHI* 资源类）恰恰漏掉了
// 绑定模型这种真正重要的事。
//
// 见设计文档第 0 节：抽象边界现在定死，抽象机制最后再定。
//
#include "runtime/core/thread/thread_id.hpp"
#include "runtime/render/rhi/types.hpp"
#include "runtime/render/rhi/descriptors.hpp"
#include "runtime/render/rhi/readback.hpp"
#include "runtime/render/rhi/diagnostics.hpp"

namespace Daedalus::RHI
{

class CommandList;

class Device
{
public:
    virtual ~Device() = default;

    // ── 后端注册表（见决策 8）────────────────────────────────────
    // 后端通过静态自注册进入这里，而不是像 UE 那样用「每平台一个
    // PlatformDynamicRHI.cpp + 条件编译」选入。
    // 这样「有哪些后端」是运行时数据结构，不是构建配置。
    using BackendFactory = Device* (*)(const DeviceDesc&);

    static void RegisterBackend(BackendApi api, const char* name, BackendFactory factory);

    // 成功返回非空。请求的后端未注册时返回 nullptr（不抛异常）。
    static Device* Create(const DeviceDesc& desc);

    // ── 适配器枚举（P1c / C3）：**不需要创建设备** ──────────────────
    //
    // 【为什么是静态的】枚举发生在"决定用哪块卡"之前 —— 此时不应该有
    // 设备。旧实现是 D3D12-only 的 `Backend::EnumerateD3D12Adapters()`
    // （只打印），Vulkan 侧同功能甚至没有公共入口。
    //
    // 【契约】
    //   * 返回**总数**（可能大于 capacity）；
    //   * capacity=0 时只查询数量、不写 out（允许 out=nullptr）；
    //   * out 按后端枚举顺序填 min(总数, capacity) 项；
    //   * 后端未注册时返回 0（不失败）；
    //   * 任意线程可调用；内部按需创建临时 instance/工厂，调用返回后释放。
    using AdapterEnumerator = uint32_t (*)(AdapterInfo* out, uint32_t capacity);
    static void RegisterAdapterEnumerator(BackendApi api, AdapterEnumerator fn);
    static uint32_t EnumerateAdapters(BackendApi api, AdapterInfo* out, uint32_t capacity);

    // 该后端**产出**的着色器字节码格式（P1c / C6）。
    //
    // 【为什么需要它】上层目前按后端手填 ".dxil/.spv" 与入口名
    // （`scene_context.cpp` 的 `m_desc.shader_extension`，值来自 CLI）。
    // 那是后端知识泄漏：新增一个后端就多一处手填。这个查询让"引擎需要
    // 什么格式的字节码"成为后端回答的问题。
    virtual ShaderBytecodeFormat GetShaderBytecodeFormat() const = 0;

    // 销毁必须走这里而不是 delete：后端在析构前需要等待 GPU 空闲
    static void Destroy(Device* device);

    // 已注册后端的名字，用于启动日志 / --list-backends
    static void LogRegisteredBackends();

    // ── 基本信息 ────────────────────────────────────────────────
    virtual BackendApi GetBackendApi() const = 0;
    virtual const DeviceCaps& GetCaps() const = 0;

    // 拥有这个设备的那条线程（T1 的"设备由谁创建就归谁"）。
    //
    // 【T4 之前它只在两个后端内部可用】两个后端各自有一个非虚的
    // `GetRenderOwner()`，而 `Device` 接口上没有它 —— 于是**上层拿不到**，
    // 只有后端自己的断言能用。T4 需要它做一件不同的事：让内容创建
    // 回调**自己证明**它跑在正确的线程上（见 scene_context.cpp）。
    //
    // 【为什么这个区别重要】"后端内部能用"只够维持断言；而
    // "上层能用"才让**安排回调的人**能就地检查自己的安排对不对 ——
    // 否则报错会出现在 RHI 层的某个 `CreateBuffer` 上，
    // 指向症状而不是原因。
    virtual ThreadId GetRenderOwner() const = 0;

    // ── 【D09：告诉设备"渲染已经停下来了"】────────────────────────
    //
    // 归属检查对**销毁**类入口要补一个例外：关停路径上所有者线程已经退出，
    // 而那时销毁设备资源是**正确顺序**（线程还活着时销毁，Vulkan 侧没有
    // 退役队列兜底 —— 那是 UAF）。所以那些入口的判据是
    // "所有者线程**或**已停"（`ThreadAffinity::RenderOwnerOrStopped`）。
    //
    // 【为什么需要这个方法，而不是让后端自己判断】"渲染停了没"这件事
    // **只有上层知道**：它来自 `EngineRenderContext` 的两种情形 ——
    //   ① `StopRenderThread()`：线程**退出**了（关停）
    //   ② `SuspendRenderThread()`：线程**停住**了（回读时取独占）
    // 后端从内部看不出这两者，而两者都让销毁类入口变得安全。
    //
    // 【为什么不复用 `m_initialized` 一类标志】那些是**对象生命周期**，
    // 而这是**跨线程前置条件**。混在一起会让"设备还在、但渲染停了"
    // 这个中间状态无法表达 —— 而它正是这些入口需要的那一档。
    //
    // 【调用契约】由归属线程在①/②发生时置 true，恢复时置 false。
    // 它是普通的 bool，不需要同步：写发生在归属线程停止**之前**，
    // 而后的读要么在那条线程上，要么在线程停住之后（此时写已经
    // happens-before）。
    virtual void SetRenderStopped(bool stopped) = 0;

    // ── 帧生命周期（顺序固定，不要打乱）──────────────────────────
    //
    //   BeginFrame()  等待当前 frame slot 的上一帧完成 -> 重置该 slot 的
    //                 命令列表与分配器 -> 开放录制
    //   （录制：GetCommandList() -> Begin/.../End）
    //   EndFrame()    提交命令 -> Present -> Signal fence -> 推进 frame slot
    //                 -> 收割已过期 slot 的退役队列
    //
    // 退役队列的判据就是 frame slot 的 fence：第 N 帧请求销毁的资源，
    // 在第 N + frames_in_flight 帧的 fence 通过后真正释放。
    // 不建全局 MPMC 收尸队列（UE 那条路实测每帧 >5ms）——见决策 1、2。
    virtual void BeginFrame() = 0;

    // 【P1c / C1：返回这一帧的结果，而不是 void】
    // 设备丢失 / 交换链 out-of-date / 归属守卫拒绝 / Present 失败都必须
    // 能从返回值读出来。上层（`EngineRenderContext`）据此停止渲染循环，
    // 而不是"画面卡住但进程看起来还在跑"。
    // 契约见 `diagnostics.hpp` 的 `FrameResult`。
    virtual FrameResult EndFrame() = 0;

    // 设备当前状态（sticky）。见 `diagnostics.hpp` 的 `DeviceStatus`。
    // 【调用时机】可以在任意时刻读；通常在上层发现帧结果异常后再读一次，
    // 判断是"需要重建交换链"还是"设备已死"。
    virtual DeviceStatus GetStatus() const = 0;

    virtual uint32_t GetFrameIndex() const = 0;  // [0, frames_in_flight)

    // 阻塞直到 GPU 空闲。仅用于：初始化、resize、截图、退出。
    // 绝不要每帧调用它 —— 那等于放弃 CPU/GPU 重叠。
    virtual void WaitIdle() = 0;

    // ── 交换链 ──────────────────────────────────────────────────
    virtual SwapChainHandle CreateSwapChain(const SwapChainDesc& desc) = 0;
    virtual void DestroySwapChain(SwapChainHandle handle) = 0;
    virtual void ResizeSwapChain(SwapChainHandle handle, uint32_t width, uint32_t height) = 0;

    // 当前帧应该渲染到哪张后备缓冲。BeginFrame 之后调用有效。
    virtual TextureHandle GetCurrentBackBuffer(SwapChainHandle handle) = 0;

    // 交换链的**实际**尺寸/格式/缓冲数（纯查询，任意线程）。
    //
    // 【契约】
    //   * 前置：无（无效句柄不失败，返回 `is_valid=false`）；
    //   * 后置：ResizeSwapChain 成功返回后立即反映**实际**值 ——
    //     D3D12 是请求值，Vulkan 是 surface 决定的值，二者都由后端如实回报；
    //   * 这是 `FrameContext.width/height` 的唯一合法来源（不能用请求值）。
    // 【防住的具体失败】`correspondence` §八 第 2 条：同一句 resize 在
    // 两个后端上尺寸不同，而公共层原本没有任何 API 能读到"实际"。
    virtual SwapChainInfo GetSwapChainInfo(SwapChainHandle handle) const = 0;

    // ── 资源创建 ────────────────────────────────────────────────
    // 这里允许调用 Create*。CommandList 上不允许 —— 见 command_list.hpp 顶部说明。
    virtual BufferHandle CreateBuffer(const BufferDesc& desc) = 0;
    virtual TextureHandle CreateTexture(const TextureDesc& desc) = 0;
    virtual SamplerHandle CreateSampler(const SamplerDesc& desc) = 0;
    virtual ShaderHandle CreateShader(const ShaderDesc& desc) = 0;
    virtual PipelineLayoutHandle CreatePipelineLayout(const PipelineLayoutDesc& desc) = 0;
    virtual PipelineHandle CreateRenderPipeline(const RenderPipelineDesc& desc) = 0;
    virtual BindGroupHandle CreateBindGroup(const BindGroupDesc& desc) = 0;
    // 【P1c：`FenceHandle CreateFence()` 已删除】两个后端都是 NotImplemented，
    // 而它让 `DeviceCaps.timeline_fence` 有了一个"看起来能实现"的假承诺。
    // 用户级 fence 是独立设计（蓝图 D-F），到时按 B2 四件套一次引入。

    // ── 资源查询 ────────────────────────────────────────────────
    //
    // 【current_state 是缺陷 6 的修正，它的作用不是"多一个可用字段"】
    //
    // 在此之前，资源处在什么状态只有**后端内部**知道（D3D12Device 的
    // 影子状态表），上层看不见。于是产生了两个后果：
    //   1) 调用方只能靠记忆写 Transition 的 before，写错了无从核对
    //   2) 排查"屏障发错"这类问题时，没有权威来源可以对照
    //
    // 更关键的是它与校验的关系：Transition 的 before 参数原本只是
    // "调用者的声明"，后端发现不符时只打印一行警告然后照样发屏障 ——
    // 那是"检查了但不拦"，价值接近于零。现在 current_state 是可查询的
    // 权威值，before 不符就升级为硬错误（见 d3d12_command_list.cpp）。
    //
    // 这与 UE 的做法**方向相反**，值得对照着看：UE 的 RHI 用隐式状态跟踪
    // 自己算出 before 并自动插入转换，调用方不必声明、也无从写错。
    // 代价是上层彻底失去对同步的认知 —— 写错了会被自动纠正，
    // 于是永远不会真正理解屏障。我们宁可让错误暴露。
    //
    // 边界要说清楚：这个字段是**诊断与校验**用的，不是"读出来自己
    // 拼屏障"用的。状态转换的唯一入口仍然是 CommandList::Transition。
    struct BufferInfo
    {
        uint64_t size{0};
        BufferUsage usage{BufferUsage::None};
        ResourceState current_state{ResourceState::Undefined};
        bool is_valid{false};
    };
    struct TextureInfo
    {
        uint32_t width{0}, height{0}, depth{0};
        uint16_t mip_levels{0}, array_size{0};
        TextureFormat format{TextureFormat::Unknown};
        ResourceState current_state{ResourceState::Undefined};
        bool is_valid{false};
    };
    virtual BufferInfo GetBufferInfo(BufferHandle handle) const = 0;
    virtual TextureInfo GetTextureInfo(TextureHandle handle) const = 0;

    // 把资源留在某个状态。用于跨帧的初始状态设定，不要在帧中间随意调用。
    virtual void SetResourceState(TextureHandle handle, ResourceState state) = 0;

    // 与 Texture 版并列的 Buffer 版（P1c / R-05）。
    //
    // 【为什么需要它】`GetBufferInfo().current_state` 已经公开了 buffer 的
    // 状态（可读），却没有对应的**写**入口 —— 跨帧初始状态（render graph
    // 的地基）无法通过公共接口建立，调用方只能"伪造一次 Transition"绕过去。
    //
    // 【契约】前置：帧外 + 设备所有者线程；后置：`GetBufferInfo().current_state`
    // 等于新状态；它**只更新记账、不插屏障**，帧内仍必须显式 Transition。
    // 【防住的具体失败】M7 的 pass 声明需要把 buffer 设到期望初始状态再进图。
    virtual void SetResourceState(BufferHandle handle, ResourceState state) = 0;

    // ── 回读所需大小的查询 ──────────────────────────────────────
    //
    // 调用方在建回读缓冲之前就得知道该建多大，而大小 = 后端决定的行距 × 行数。
    //
    // 【为什么在 Device 而不是 CommandList】
    // 它是一次纯查询：不录制任何东西、不依赖命令列表状态。放在 CommandList 上
    // 会迫使调用方在 BeginFrame 之前调 GetCommandList()，而那个调用会创建
    // 命令列表并关联到分配器 —— 随后 BeginFrame 重置分配器就失败了。
    // 症状是 `CommandAllocator::Reset failed`，与"查询尺寸"看起来毫无关系。
    //
    // 通用规则：**属于帧生命周期的东西才放在 CommandList 上。**
    // （TextureCopy 与 TextureCopyRequirements 定义在 readback.hpp ——
    //   Device 与 CommandList 双方都要用，放任一方都会循环包含）
    virtual TextureCopyRequirements
    QueryTextureCopyRequirements(const TextureCopy& region) const = 0;

    // ── 回读用的映射 ────────────────────────────────────────────
    //
    // 【为什么映射属于 Device，而不是 CommandList】
    // 映射必须发生在**录制期之外**：GPU 还在写一块缓冲时映射它会读到垃圾，
    // 而录制期恰恰是"命令已经排好队但还没执行"的状态。
    // 所以它不是命令，是命令之外的 CPU 操作 —— 归 Device。
    //
    // 【硬性调用约束】两条都必须满足，否则拿到的是垃圾数据且不报错：
    //   1) 只对该缓冲 usage 含 CpuWritable 的有效
    //      （D3D12 上：UPLOAD 或 READBACK 堆）
    //   2) 调用前必须确保 GPU 已完成对它最后写入的那一批命令
    //      （WaitIdle，或等对应的 fence）
    struct MappedBuffer
    {
        void* data{nullptr};
        uint64_t size{0};
        // 【这个字段在修正缺陷 1 之后才有真值】
        // 它由**后端的回读路径**设置（见 CommandList::CopyTextureToBuffer），
        // 因为行距是后端决定的布局细节。
        //
        // 曾经它永远是 0 —— 而一个永远为 0 的字段比没有这个字段更糟：
        // 调用方会读它、按 0 跨行、然后解码出一堆垃圾。
        // 这与"调用方自己记住传进去的 row_pitch"是同一个问题的两面。
        uint32_t row_pitch{0};
        bool is_valid{false};
    };
    virtual MappedBuffer MapBuffer(BufferHandle handle) = 0;
    virtual void UnmapBuffer(BufferHandle handle) = 0;

    // ── 销毁（进退役队列，不是立即释放）──────────────────────────
    virtual void Destroy(BufferHandle handle) = 0;
    virtual void Destroy(TextureHandle handle) = 0;
    virtual void Destroy(SamplerHandle handle) = 0;
    virtual void Destroy(ShaderHandle handle) = 0;
    virtual void Destroy(PipelineHandle handle) = 0;
    virtual void Destroy(PipelineLayoutHandle handle) = 0;
    virtual void Destroy(BindGroupHandle handle) = 0;

    // ── 命令录制 ────────────────────────────────────────────────
    // 【P1c：原先的 `GetCommandList(QueueType)` 改为无参】公共层只有一个
    // 命令列表类型；`Compute/Copy` 从来没有对应实现（没有 Dispatch、
    // 没有 compute PSO，copy 也走同一个列表）。一个"看起来能选队列"的
    // 参数是假概念（B4）。
    virtual CommandList* GetCommandList() = 0;

    // ── 描述符与内存现状（用于 --dump-caps / 泄漏排查）────────────
    struct MemoryStats
    {
        uint64_t total_allocated_bytes{0};

        // 【M4 之前这两个恒为 0】
        // 为什么现在不"先填个有效值"：真正权威的存活对象统计来自 M4 的
        // 句柄池（ResourcePool<T>），在它存在之前，这两个字段只能是假的。
        // 填一个看起来合理的数字比返回 0 更糟 —— 它会让泄漏检测
        // 在不知不觉中失效，而"泄漏检测失效"比"暂时没有泄漏检测"危险得多。
        uint64_t live_buffer_count{0};
        uint64_t live_texture_count{0};

        // pending_retire_count 现在就是真实的：退役队列已经工作
        // （RetireObject / CollectRetiredObjects）。
        uint64_t pending_retire_count{0};

        // ── 采样器 ───────────────────────────────────────────────
        //
        // 【为什么采样器要单独一个字段】
        // 因为它是最早能在**两个后端**上都跑通的资源类型：
        //   D3D12：采样器只是 desc 登记（描述符在 BindGroup 时写入）
        //   Vulkan：VkSampler 是独立对象，但创建路径同样不需要管线与描述符集
        //
        // 于是它成了"同一份 ResourcePool 在两个后端上行为是否一致"的
        // 唯一可对照对象。把这个数暴露出来，跨后端探针就能用**返回值**
        // 而不是解析日志来验证资源生命周期 ——
        // 前者是可证伪的判据，后者只是"看起来对"。
        uint64_t live_sampler_count{0};
    };
    virtual MemoryStats GetMemoryStats() const = 0;

    virtual PipelineStats GetPipelineStats() const = 0;

    // ── 资源状态转换的自检计数 ──────────────────────────────────
    //
    // 与 PipelineStats 同一个理由：把「后端发现了调用者的错误」变成
    // 返回值，而不是让人去读日志。见 descriptors.hpp 里 TransitionStats
    // 的说明。
    virtual TransitionStats GetTransitionStats() const = 0;

    // ── 调试标记 ────────────────────────────────────────────────
    virtual void SetObjectName(BufferHandle handle, const char* name) = 0;
    virtual void SetObjectName(TextureHandle handle, const char* name) = 0;
    virtual void SetObjectName(PipelineHandle handle, const char* name) = 0;
};

// ─────────────────────────────────────────────────────────────────────
// 后端注册入口
//
// 每个后端 .cpp 内部提供 Register*()，由 rhi.cpp 的 InitializeRHI() 统一调用。
// Device::Create() 内部会保证它至少被执行过一次，所以上层不调用也不会出错；
// 但建议在 main() 开头显式调用，这样启动日志里「有哪些后端」排在最前面。
//
// 之所以不用「静态对象构造期自注册」，是因为静态初始化顺序不确定，
// 且链接器可能把「看起来没被引用」的目标文件整个丢掉（/OPT:REF）——
// 表现是「后端莫名没注册上」，极难排查。
// ─────────────────────────────────────────────────────────────────────
void InitializeRHI();

namespace Backend
{
// 【用构建宏，不用平台宏 —— 这是 D11 的另一半】
//
// 原来这里是 `#if PLATFORM_WINDOWS`。问题是：**定义侧不受它保护。**
// `d3d12/*.cpp` 由 `file(GLOB_RECURSE)` 无条件编入，`d3d12_device.cpp`
// 里 `RegisterD3D12()` 的定义一直都在；只有**声明**被平台宏藏起来了。
//
// 于是同一个概念由两个维度分别判定：
//     声明：PLATFORM_WINDOWS
//     链接：有没有 d3d12.lib
//     注册：调用点（`rhi.cpp`）
// 三者可以互相矛盾，而矛盾的表现是一个指向**公共头**的链接错误。
//
// 现在三者读同一个宏（`Daedalus_RHI_HAS_D3D12`，由 CMake
// `runtime/CMakeLists.txt:69` 定义）。平台那个维度仍然存在，只是
// **收敛到 CMake 一处**：那里由 `PLATFORM_WINDOWS` 决定宏的取值。
#if Daedalus_RHI_HAS_D3D12
void RegisterD3D12();  // d3d12/d3d12_device.cpp
#endif
// 【Vulkan 的声明为什么无条件存在】
// 它不像 D3D12 那样只在 Windows 上存在 —— Vulkan 是跨平台的。
// "这个后端有没有被编进来"由 `Daedalus_RHI_HAS_VULKAN` 决定，而那是
// **构建配置**，与平台是两个维度。见下面那条说明。
void RegisterVulkan();  // vulkan/vulkan_device.cpp

// 打印可枚举的适配器。用于 --probe 与排查「选错显卡」。
// 【它是 D3D12 专属的，所以与 `RegisterD3D12` 同一个守卫】
// 这条以前是没有守卫的，而它的定义在 `d3d12/` 里 —— 也就是说在
// `Daedalus_RHI_HAS_D3D12=0` 的构建里，任何调用它的代码都会链接失败。
#if Daedalus_RHI_HAS_D3D12
void EnumerateD3D12Adapters();
#endif
}

}  // namespace Daedalus::RHI
