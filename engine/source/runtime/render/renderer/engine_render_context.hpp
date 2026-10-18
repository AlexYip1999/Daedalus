#pragma once
//
// renderer/engine_render_context.hpp —— 渲染宿主
//
// 【它补的是哪个洞】
// `engine_context.hpp` 里原来写着：
//   「渲染管线原来放在这里（unique_ptr<RenderPipeline>）。已移除：
//     渲染层的所有权归属在 M3 之后单独设计 —— 它比"挂在全局上下文上"
//     需要更多信息（谁拥有 Device、谁拥有 SwapChain、窗口 resize 时
//     谁负责重建）。」
//
// 那些信息现在有了。这个类就是那个答案，而不是把渲染塞回
// `EngineRuntimeContext` —— 那样会让"游戏内容"这个基类依赖整套渲染细节。
//
// 【它拥有什么】
//   Device、SwapChain、Renderer、深度缓冲、以及帧的开关顺序。
// 它**不**拥有游戏内容（场景、网格布局、材质）—— 那是调用方的事，
// 通过 DrawCallback 交进来。
//
// 【依赖方向】
// 本文件属于 render 层，但它 include 的 `window_system.hpp` 是平台的，
// 不是后端的 —— 后者没有 d3d12/vulkan 任何符号。所以它不破坏
// `check_rhi_boundary.ps1` 的公共层规则（那个脚本不许出现的是 ID3D12* / Vk*）。
//
#include "runtime/core/thread/thread.hpp"
#include "runtime/render/renderer/frame_packet.hpp"
#include "runtime/render/renderer/render_mode.hpp"
#include "runtime/render/renderer/renderer.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/types.hpp"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

namespace Daedalus::Renderer
{

// ─────────────────────────────────────────────────────────────────────
// 一帧里游戏能看到的东西
//
// 【为什么要把它传出去，而不是让游戏自己到处取】
// 因为"这一帧的命令列表""这一帧的后备缓冲""这一帧的 frame slot"
// 三者必须来自**同一次**帧开始。让游戏分三次去问设备，就是把
// "它们是一致的"这件事交给了运气 —— 而这个项目已经因为一次
// 顺序错位（后备缓冲取得太早）在 Vulkan 上报过两个校验错误。
// ─────────────────────────────────────────────────────────────────────
struct FrameContext
{
    RHI::Device* device{nullptr};
    Renderer* renderer{nullptr};
    RHI::CommandList* command_list{nullptr};

    RHI::SwapChainHandle swap_chain{};
    RHI::TextureHandle back_buffer{};
    RHI::TextureHandle depth_buffer{};

    uint32_t frame_slot{0};
    uint32_t width{0};
    uint32_t height{0};
};

class EngineRenderContext
{
public:
    EngineRenderContext() = default;
    ~EngineRenderContext();

    EngineRenderContext(const EngineRenderContext&) = delete;
    EngineRenderContext& operator=(const EngineRenderContext&) = delete;

    struct Desc
    {
        // 原生窗口句柄（Windows 上是 HWND）。不持有。
        void* native_window{nullptr};
        uint32_t width{1280};
        uint32_t height{720};
        RHI::BackendApi api{RHI::BackendApi::D3D12};
        uint32_t frames_in_flight{2};
        const char* debug_name{"DaedalusRenderContext"};

        // 帧的**执行策略**。默认 Immediate —— 默认值必须是
        // "现在就该通过的东西"（这条纪律在 swapchain 探针的注释里写过）。
        RenderMode render_mode{RenderMode::Immediate};
    };

    bool Initialize(const Desc& desc);
    void Shutdown();

    // ── 内容创建（T4）────────────────────────────────────────────
    //
    // 【它补的是什么洞】
    // 在这之前，"内容"（着色器、管线、网格、材质、回读缓冲）是调用方
    // 在 `EngineRenderContext::Initialize` **返回之后**、在**自己的线程上**
    // 建的。那在今天没问题（全在主线程），但它把两件事绑死了：
    //   * 设备在 A 线程创建、却被 B 线程用于创建资源
    //   * T5 之后设备属于渲染线程，而调用方建资源时还在主线程
    //
    // T1 的契约是"**设备由谁创建就归谁**"，所以正确的顺序是
    // "设备建好之后，由**设备的持有者**来建内容" —— 这个回调就是那个时刻。
    //
    // 【与帧回调的区别：它跑一次，而且早于任何一帧】
    // `FrameCallbacks` 每帧跑；本回调在 `Initialize` 内、设备与交换链
    // 就绪之后跑**恰好一次**。所以它收到的是 `SetupContext` 而不是
    // `FrameContext` —— 后者描述的"这一帧"此刻还不存在。
    //
    // 【T5 之后这一条是硬性的】那时 `Initialize` 在渲染线程上跑，
    // 于是内容创建自然落到渲染线程 —— 不需要 `RHIReleaseThreadOwnership`
    // 那种显式交接（我们的初始化不需要主线程参与）。
    struct SetupContext
    {
        RHI::Device* device{nullptr};
        Renderer* renderer{nullptr};
        RHI::SwapChainHandle swap_chain{};

        // 交换链当前的尺寸。回读区域这类"与后备缓冲同尺寸"的资源要用它，
        // 而不是窗口的请求尺寸 —— 两者在 resize 之后可能不一致。
        uint32_t width{0};
        uint32_t height{0};
    };

    // 返回 false 表示内容创建失败，`Initialize` 会失败并回滚。
    using SetupCallback = bool (*)(const SetupContext& setup, void* user);

    struct SetupCallbacks
    {
        SetupCallback setup{nullptr};
        void* user{nullptr};
    };

    void SetSetupCallbacks(const SetupCallbacks& callbacks);

    // 窗口尺寸变化时调用。重建交换链与所有与尺寸绑定的资源。
    // 与尺寸无关的资源（网格、着色器）不受影响。
    bool Resize(uint32_t width, uint32_t height);

    // ── 帧 ───────────────────────────────────────────────────────
    //
    // 【T3 之后这两个回调分属两侧，而这是刻意的】
    //
    // `BuildPacketCallback` 在**生产侧**：只往 packet 里写数据，
    //   **一个设备调用都不需要**。这是"渲染线程可以晚点出现"的前提 ——
    //   生产方不碰设备，于是它可以搬到另一条线程上。
    //
    // `AfterPassCallback` 在**消费侧**：pass 结束、Present 之前被调用，
    //   回读、调试绘制这类不能出现在 pass 内的操作放这里。它需要设备。
    //
    // 【原来的 DrawCallback 为什么消失了】
    // 它原来在 pass **内部**被调用，直接往命令列表 Submit —— 那意味着
    // "这一帧画什么"是在设备的持有者线程上现场决定的，包无从谈起。
    // 现在它退化成一次纯数据的填充，`RenderOnce` 负责把数据变成命令。
    using BuildPacketCallback = void (*)(FramePacket& packet, void* user);
    using AfterPassCallback = void (*)(const FrameContext& frame, void* user);

    struct FrameCallbacks
    {
        BuildPacketCallback build_packet{nullptr};
        AfterPassCallback after_pass{nullptr};
        void* user{nullptr};
    };

    void SetFrameCallbacks(const FrameCallbacks& callbacks);

    // pass 的描述。清屏色、深度在这里定。
    struct PassDesc
    {
        float clear_color[4]{0.04f, 0.05f, 0.07f, 1.0f};
        float clear_depth{1.0f};
        // 要不要用深度附着点。关掉时深度缓冲仍然存在（Resize 时一起建），
        // 只是本帧不绑它 —— 有些场景（比如全屏后处理）不需要。
        bool use_depth{true};
    };
    void SetPassDesc(const PassDesc& pass);

    // 渲染一帧。完整顺序：
    //   BeginFrame → 取后备缓冲 → Transition → BeginPass
    //   → DrawCallback → EndPass → EndRenderPass
    //   → AfterPassCallback → Transition → End → EndFrame
    //
    // 【这个方法现在只是一个**分派器**】
    // 上面那串顺序在 `RenderOnce()` 里，两种模式**共用同一份**。
    // 本方法只决定"在哪条线程上调用它" —— 见 render_mode.hpp 与
    // docs/render-thread-design.md §3.1b。
    void RenderFrame();

    // 运行期切换执行策略。
    //
    // 【为什么允许在跑的过程中切】因为"切一下看看还坏不坏"是排查手段，
    // 要求重启进程会把最有用的一步挡在门外。代价见实现里的说明。
    void SetRenderMode(RenderMode mode);
    RenderMode GetRenderMode() const
    {
        return m_render_mode;
    }

    // 队列统计（诊断与验收用）。
    //
    // 【为什么把队列本身暴露出去】因为"双缓冲到底有没有换"是这条队列
    // 唯一的核心性质，而它**看不出来**：一个"永远生产到第 0 块、
    // 永远从第 0 块消费"的实现照样能把计数对得整整齐齐。
    // 见 frame_packet.hpp 里 GetLastConsumedSlot 的说明。
    const FramePacketQueue& GetPacketQueue() const
    {
        return m_queue;
    }

    // 等渲染线程消费到第 `frame_index` 帧（1 基）。
    //
    // 【为什么 renderer 层需要这个 —— 它是线程引入的一个真问题】
    //
    // `Immediate` 模式下 `RenderFrame()` 返回时这一帧**已经做完了**。
    // `Threaded` 模式下它只是**发布**了，消费者是另一条线程 ——
    // 于是调用方紧接着做的事（回读、截图、销毁资源）会与"这一帧还没画完"
    // 撞上。
    //
    // 【实测症状】`--scene` 的回读在 threaded 下读到了
    // `43979/877621`，而 immediate 是 `43699/877901` —— 差 280 个像素。
    // 那**不是**渲染错了，而是读到了**另一帧**：帧数不一样，动画角度就不一样。
    // 两者都是"正确"的图像，只是不是同一张。
    //
    // 【为什么参数是帧号而不是"等到都消费完"】因为判据需要的是
    // "恰好画完 N 帧" —— "等到队列空"在生产者还在跑时永远不成立，
    // 而"等到消费数 == 发布数"没有指定是哪一个数。帧号是唯一无歧义的。
    //
    // 【为什么等的是"画完"而不是"开始画"】这里是第一次写错的地方：
    // 等到 `GetConsumedCount() >= N` 只保证消费者**取走**了第 N 帧，
    // 而 `RenderOnce` 可能才刚开头。那时去做回读会读到一张**画到一半**的图
    // —— 实测比 immediate 少 135 个几何像素，而且是确定性的
    // （三次运行同一个数字），所以它看起来像"渲染内容不同"，
    // 而不是像竞态。**确定性的错值比随机错值更容易误导。**
    //
    // 【`Immediate` 下它是空操作】那种模式没有线程，`RenderFrame()`
    // 返回时就已经满足了。
    void WaitForRenderedFrames(uint64_t frame_index, uint32_t timeout_ms = 10000);

    // ── 访问 ─────────────────────────────────────────────────────
    RHI::Device* GetDevice() const
    {
        return m_device;
    }
    Renderer* GetRenderer()
    {
        return &m_renderer;
    }
    // 只读重载：**读取统计**（`FrameStats`）不需要可写句柄。
    // 没有它，任何持有 `const EngineRenderContext&` 的地方就都读不到
    // `pipeline_switches` —— 而"读不到"的后果是那条断言根本写不出来，
    // 或者有人把 const 强转掉（比多一个重载糟得多）。
    const Renderer* GetRenderer() const
    {
        return &m_renderer;
    }
    RHI::SwapChainHandle GetSwapChain() const
    {
        return m_swap_chain;
    }
    uint32_t GetWidth() const
    {
        return m_width;
    }
    uint32_t GetHeight() const
    {
        return m_height;
    }
    const FrameContext& GetFrameContext() const
    {
        return m_frame;
    }

private:
    // ── 启动的两步（Immediate 在主线程、Threaded 在渲染线程上调用）──
    //
    // 【为什么拆成两步】因为 `Threaded` 时它们跑在渲染线程上，
    // `Immediate` 时跑在主线程上 —— 拆开之后两条路径调用的是
    // **同一段代码**，差别只在"谁调"。这正是"两种模式只有调用点不同"
    // 那条纪律在启动路径上的落点。
    bool CreateDeviceAndSwapChain(const Desc& desc);
    bool CreateRendererAndContent(const Desc& desc);

    // ── 生产：把这一帧画什么变成**纯数据** ───────────────────────
    //
    // 【它不碰设备】这条不是风格要求，是渲染线程的前提：生产方一旦需要
    // 设备（哪怕只是 `GetFrameIndex()`），生产就被钉死在设备的持有者线程上。
    void BuildPacket(FramePacket& packet);

    // ── 消费：一次渲染的全部内容（两种模式共用，一字不差）─────────
    //
    // 【为什么它被单独拆出来】
    // 因为"两种模式行为不同"是这套设计最需要防的失败。只要两种模式
    // 都调同一个函数，它们就不可能分叉 —— 分叉只可能来自调用点，
    // 而调用点只有两个，且都在 `RenderFrame()` 里一眼能看完。
    //
    // 【为什么参数是 `const FramePacket&`】
    // 它**只读**包。任何"消费时还要回看场景状态"的需求都会让两种模式
    // 再次分叉 —— 因为那种状态在多线程模式下属于另一条线程。
    void RenderOnce(const FramePacket& packet);

    // 建/毁与尺寸绑定的资源。Initialize 与 Resize 共用，
    // 因为"创建"和"重建"必须是同一段代码 —— 两份实现会在
    // 加一个新资源时只改一份，于是 resize 之后那个资源是旧的。
    bool CreateSizeDependentResources();
    void DestroySizeDependentResources();

    RHI::Device* m_device{nullptr};
    RHI::SwapChainHandle m_swap_chain{};
    RHI::TextureHandle m_depth_buffer{};

    Renderer m_renderer;
    FrameCallbacks m_callbacks{};
    SetupCallbacks m_setup_callbacks{};
    PassDesc m_pass{};
    FrameContext m_frame{};

    // 帧的**执行策略**。它与 m_callbacks / m_pass 并列，因为它是同一类东西：
    // "这一帧怎么跑"，而不是"这一帧画什么"。
    RenderMode m_render_mode{RenderMode::Immediate};

    // ── 帧数据的两处存放 ─────────────────────────────────────────
    //
    // 【为什么是两个不同的容器，而不是共用一块】
    // 因为"两种模式像素相同"这个判据必须**有鉴别力**。如果两种模式共用
    // 同一块缓冲，那条判据就退化成"同一个函数被调了两次" —— 恒真。
    //
    // 现在 `Immediate` 用 `m_immediate_packet`，`Threaded` 走队列的两块
    // 双缓冲。于是"队列把数据弄丢了/取错了半块"这类 bug 一定会在
    // Threaded 侧显形，而 Immediate 侧不受影响 —— 这就是可注入的指纹。
    //
    // 【为什么在堆上】一个包约 336 KB（Debug 实测值在启动时打印）。
    // `EngineRenderContext` 会被放在栈上（`SceneContext` 就是局部变量），
    // 直接内联会把栈打爆。整个进程只分配一次，不是每帧分配。
    std::unique_ptr<FramePacket> m_immediate_packet;
    FramePacketQueue m_queue;

    // 生产方看到的帧序号（单调递增，不回绕）。
    // 【为什么不由设备提供】`GetFrameIndex()` 是 frame slot（0..N-1 轮转），
    // 两者是不同的东西；混用会让诊断输出每隔两帧就指回帧 0。
    uint64_t m_packet_frame_index{0};

    uint32_t m_width{0};
    uint32_t m_height{0};
    uint32_t m_frames_in_flight{2};
    const char* m_debug_name{nullptr};

    // 【为什么这两个也存成成员】`Desc` 是 `Initialize` 的参数，生命周期
    // 只到那个函数返回。而 `Threaded` 模式下建设备发生在**渲染线程**上 ——
    // 那时 `Desc` 还在，但依赖"另一条线程在读我的栈参数"是一件需要论证的
    // 事，而不是显然的。存成成员就没有这个问题。
    void* m_native_window{nullptr};
    RHI::BackendApi m_device_api{RHI::BackendApi::D3D12};

    // ── 渲染线程（T5）────────────────────────────────────────────
    //
    // 【它只在 `Threaded` 模式下存在】`Immediate` 下**一条线程都没有** ——
    // 这正是那个模式名字的字面意思。
    Daedalus::Thread m_render_thread;
    // 渲染线程自己的 id。**由线程自己登记**（见 thread.hpp 的说明），
    // 再经下面的栅栏报告给主线程 —— 于是主线程读它时有同步保证。
    Daedalus::ThreadId m_render_thread_id{Daedalus::kInvalidThreadId};
    std::mutex m_ready_mutex;
    std::condition_variable m_ready_condition;

    // 渲染线程**画完**了多少帧。与队列的 `GetConsumedCount()`
    // （"取走了多少"）是两件事 —— 见 `WaitForRenderedFrames` 的说明。
    // 由 `m_ready_mutex` / `m_ready_condition` 保护与唤醒。
    uint64_t m_rendered_frames{0};

    void RenderThreadLoop();
    bool WaitForRenderThreadReady();
    void StopRenderThread();

    bool m_initialized{false};
    bool m_depth_owned{false};
    // 由 `m_ready_condition` 保护。
    bool m_render_thread_ready{false};
    // 线程报告的结果。**无论成败都要报。**
    bool m_render_thread_ok{false};
};

}  // namespace Daedalus::Renderer
