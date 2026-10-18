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
// 【依赖方向 —— 这段曾经是错的，而且错得有害】
//
// 原文写的是：
//
//     "本文件属于 render 层，但它 include 的 `window_system.hpp` 是平台的，
//      不是后端的…… 所以它不破坏 `check_rhi_boundary.ps1` 的公共层规则
//      （那个脚本不许出现的是 ID3D12* / Vk*）。"
//
// **本文件从来没有 include 过 `window_system.hpp`**（2026-10 架构审计
// 逐条对过 include 列表）。窗口句柄在这里只以 `void* native_window`
// 的形式穿过 —— 见 `Desc`。
//
// 留着这段的危害不是"过期的说明"，而是**它教的规则是错的**：
// 它的论证是"检查器抓不到，所以允许"。而那个脚本查的是**后端 token**
// （ID3D12*/Vk*），它从来不查层间方向 —— 所以"没被它抓到"与"分层允许"
// 是两件完全不同的事。
//
// 【真实的理由】renderer/ 不依赖平台层，不是因为检查器不查，
// 而是因为**它不需要**：交换链要的只是一个 `void*`，那已经在
// `RHI::SwapChainDesc` 里表达完了。窗口由谁创建、创建成什么样，
// 是应用层的事 —— 那些决定不该让渲染层知道。
//
// 依赖方向**真正被检查**的地方见 `engine/cmake/README.md`：
// 边界脚本只覆盖"后端类型泄漏"，层间方向目前**没有自动化检查**
// （那是 D10 被修掉时扩了覆盖范围、但仍未覆盖方向的原因）。
//
#include "runtime/core/thread/thread.hpp"
#include "runtime/frame/render_fence.hpp"
#include "runtime/render/renderer/frame_packet.hpp"
#include "runtime/render/renderer/render_mode.hpp"
#include "runtime/render/renderer/renderer.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/types.hpp"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
// 【为什么需要 <atomic>（D09）】暂停握手里有一个跨线程读写的标志
// （`m_suspend_requested`）。它必须原子 —— 普通的 bool 在两条线程上
// 读写是数据竞争，而症状是"偶尔不暂停"，正是这套机制要防的事。
#include <atomic>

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

    // ── 【P1d / G2：帧身份单一真源】────────────────────────────────
    //
    // 这一份是**消费侧**的权威帧身份：同一个数字不在这里以外的地方
    // 再从别处推导一遍。两条不变式在 RenderOnce 里逐帧断言：
    //
    //   * `frame_slot == frame_number % frames_in_flight`
    //   * `width/height` = 交换链的**实际**尺寸（`GetSwapChainInfo`），
    //     不是生产者请求的尺寸（Vulkan 的 surface 可以拒绝请求）
    //
    // 违反时计数（`FrameIdentityViolationCount()`）并打印，探针把它
    // 变成退出码 —— 一条只打印的断言等于没有断言（S03）。
    uint64_t frame_number{0};
    uint32_t frames_in_flight{0};

    // ── 生产者请求的尺寸变化（D15）───────────────────────────────
    //
    // **0 表示没有请求**（"改成 0x0"不是有意义的请求，`Resize` 自己也会
    // 拒绝它，所以 0 可以安全当空值）。非零表示"这一帧期间请把交换链
    // 改成这个尺寸"。
    //
    // 【为什么它必须出现在这里，而不是在包里面就够了】
    // 因为这些字段描述的是"这一帧"，而 `after_pass` 回调——也就是内容
    // 侧唯一能在消费线程上跑代码的地方——拿到的是 `FrameContext`，
    // 不是 `FramePacket`。请求要跨过那道边界，就必须是 `FrameContext`
    // 的一部分。
    //
    // 【它表达的仍然是意图，不是"已经改好了"】真正改尺寸的是内容侧
    // 调 `Resize`（在归属线程上）。这两个字段只是把"生产方发现了尺寸
    // 变化"这件事带到消费侧。
    uint32_t requested_width{0};
    uint32_t requested_height{0};
};

// ── 【P1d / B5：上下文生命周期单状态机】─────────────────────────────
//
// 【为什么需要它】P1d 之前"这个上下文处于哪个阶段"散落在三个布尔
// （`m_initialized`、`m_render_thread_ready`、`m_teardown_done`）里，
// 于是"Initialize 两次"、"Shutdown 之后再 RenderFrame"、"未初始化就
// Suspend"这些误用只能各自写一条 if，漏一条就是静默错误。显式状态机
// 把这些误用变成**一处**可数、可注入的不变式违约。
//
// 合法转移：
//   Uninitialized → Initializing → Running → Stopping → Stopped
//                        ↓                                ↑
//                    Uninitialized                    Suspended
//   Running ⇄ Suspended（Suspend/Resume）
enum class ContextState : uint8_t
{
    Uninitialized = 0,
    Initializing,
    Running,
    Suspended,
    Stopping,
    Stopped,
};

const char* ToString(ContextState state);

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

    // 【teardown：与 setup 对称的另一半，跑在**同一条线程**上】
    //
    // 起因是 2026-10 架构审计的 D08：内容侧建的 RHI 资源
    // （shader / layout / PSO / CB / bind group / readback）
    // **一个销毁者都没有** —— `Renderer::Shutdown` 只释放网格，
    // 其余全都活到 `RHI::Device::Destroy` 才被兜底。而"只收自己开的"
    // 是本项目明确的所有权规则（见 `renderer/mesh.hpp` 与 `material.hpp`）。
    //
    // 【为什么它必须是回调，而不是让内容自己调】
    // 因为在 `Threaded` 下**设备属于渲染线程**，而调用方（`SceneContext`）
    // 的 `ShutdownSystems` 跑在主线程上。在归属者之外销毁设备资源，
    // 两个后端都会撞上"资源仍被另一条线程使用"，而 Vulkan 侧没有退役
    // 队列兜底 —— 那是 UAF。
    //
    // `setup` 之所以在渲染线程上跑，理由与此**完全相同**（T4 的成果）。
    // 销毁是它的逆操作，所以它必须落在同一条线程上 —— 这不是对称的美感，
    // 而是同一份约束的两端。
    //
    // 【调用点】`EngineRenderContext::Shutdown` 里：
    //   停线程 → 尺寸资源 → `Renderer::Shutdown` → **teardown** → 交换链 → 设备
    // 选在 `Renderer::Shutdown` 之后，是因为那一句已经释放了网格；
    // 选在交换链与设备之前，是因为内容资源引用设备。
    using TeardownCallback = void (*)(const SetupContext& setup, void* user);

    struct SetupCallbacks
    {
        SetupCallback setup{nullptr};
        // 【可以留空】那时的语义是"这个内容没有与设备绑定的资源要收"，
        // 而 `Renderer::Shutdown` 仍然会释放网格。为 null 是合法配置。
        TeardownCallback teardown{nullptr};
        void* user{nullptr};
    };

    void SetSetupCallbacks(const SetupCallbacks& callbacks);

    // ── 尺寸变化的执行回调（D15）─────────────────────────────────
    //
    // 【它解决的是"时机"问题，而不是"谁做"问题】
    // 尺寸变化必须由**内容侧**在**设备的归属线程**上、**不在任何命令
    // 列表的生命周期内**执行。`RenderOnce` 的开头是唯一同时满足这三条的
    // 位置：它跑在消费线程上（Threaded 下 = 渲染线程），而那时上一帧的
    // 命令列表已经提交并丢弃、这一帧的还没取。
    //
    // 本类不能持有内容的类型（那是回调存在的理由），所以它只负责
    // **什么时候**调，内容负责**做什么**。
    //
    // 【试错记录：为什么不放在 `after_pass` 回调里】
    // 那里是"消费侧唯一能跑内容代码的地方"，看起来最自然。实测两个后端
    // 都以不同方式失败：D3D12 访问违例，Vulkan 回读全零。原因是
    // `after_pass` 时这一帧的命令列表**已经录入了旧后备缓冲的拷贝**，
    // 而重建会销毁那些后备缓冲 —— 那条拷贝于是指向已释放的资源。
    using ResizeCallback = void (*)(uint32_t width, uint32_t height, void* user);
    void SetResizeCallback(ResizeCallback callback, void* user);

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
    // 见 frame_queue.hpp 里 GetLastConsumedSlot 的说明。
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
    // 【P1d / B5：返回 WaitResult，而不是 void】
    // 超时必须被调用方处理 —— 以前它只打印一行然后继续，调用方在
    // "这一帧还没画完"的状态下读图（症状是读到另一张正确的图）。
    // 这是对旧签名的兼容包装：等的是"第 N 帧画完"。
    Frame::WaitResult WaitForRenderedFrames(uint64_t frame_index, uint32_t timeout_ms = 10000);

    // ── 【P1d：RenderFence —— 可查询的跨线程等待】──────────────────
    //
    // 【这三个方法对应 UE 的哪一半】UE 的 `FRenderCommandFence` 把
    // "插标记"（BeginFence）与 "查询/等待"（IsFenceComplete/Wait）分开。
    // 我们这里：
    //   * `BeginFence()` —— 取一个**值**，目标 = 当前已提交的帧数；
    //   * `IsFenceComplete(fence)` —— 纯查询，任意线程可读；
    //   * `WaitForFence(fence, timeout)` —— 阻塞等待，返回 WaitResult。
    //
    // 【为什么 fence 是值而不是对象】它只描述"等到第几帧"，没有任何
    // 生命周期/所有权。做成对象会引入"fence 什么时候失效"这个我们
    // 不需要回答的问题。
    Frame::RenderFence BeginFence() const;
    Frame::FrameProgress GetFrameProgress() const;
    bool IsFenceComplete(const Frame::RenderFence& fence) const;
    Frame::WaitResult WaitForFence(const Frame::RenderFence& fence,
                                   uint32_t timeout_ms = 10000);

    // 生产者领先渲染线程多少帧（瞬时值 / 历史最大值）。
    // 【为什么要可查询】`WaitForFence` 只能回答"到没到"；卡住时还需要
    // 回答"差多少"，否则只能取栈（D24 的教训）。
    uint32_t FramesBehind() const;
    uint32_t MaxFramesBehind() const;

    // 等待超时的累计次数。**不等于故障**（低负载下可能自然超时），
    // 但它必须可数，否则"卡住"与"还没到"无法区分。
    uint64_t FenceTimeoutCount() const;
    // 帧身份（G2）不变式违约次数；正常路径恒 0。
    uint64_t FrameIdentityViolationCount() const;
    // 上下文状态机非法转移次数；正常路径恒 0。
    uint64_t ContextInvariantViolationCount() const;
    ContextState GetContextState() const;

    // ── 【D09：让调用方取得设备的独占】────────────────────────────
    //
    // 【为什么它在**公共**接口上】因为它解决的是一个**调用方**的问题：
    // `Threaded` 下主线程要做 `WaitIdle` / `MapBuffer` 这类设备操作
    // （回读路径），而渲染线程**仍在跑** —— 它会继续消费帧、继续写回读
    // 缓冲，甚至在 resize 时销毁并重建它。`WaitForRenderedFrames` 只保证
    // "第 N 帧画完了"，**不保证渲染线程停下来了**，所以那里是一个真实的
    // 并发窗口。
    //
    // 这两个方法把渲染线程**停在帧边界**上（上一帧已 Present、下一帧未开始），
    // 于是"设备静止"从假设变成被强制的前提。加在 `Destroy*` / `MapBuffer`
    // 那些入口上的归属守卫，只有在调用方先做这一步之后才可能不误报。
    //
    // 【用法必须是配对的，而且要用 RAII】
    //     SuspendRenderThread();
    //     ... 碰设备 ...
    //     ResumeRenderThread();
    // 漏掉恢复会让渲染线程**永久停住**（症状是挂起，不是报错），
    // 所以调用方应当把恢复绑在一个析构上 —— `SceneContext::ReadBackLastFrame`
    // 就是这么做的（它有四个 return 点）。
    //
    // 【Immediate 下两者都是空操作】那种模式没有第二条线程，
    // 调用方本来就是归属者，独占天然成立。
    // 【P1d / B5：返回 bool】超时不再静默放行：false 表示"没有取得独占"，
    // 调用方必须据此放弃设备操作（以前只打印一行，调用方仍会碰设备 ——
    // 那正是这套机制要防的事）。
    bool SuspendRenderThread();
    bool ResumeRenderThread();

    // ── 【诊断：从调试器里读队列状态】（D24）─────────────────────
    //
    // 只在调试器里用，**不要在代码里做控制流** —— 那种读法本身就是竞态的。
    //
    // 【P1a：原"守恒式" `Available + (Published - Consumed) == 2` 已删】
    // 信用机制删除后它不再有意义；现在可读的是 `Published/Consumed`、
    // `FramesBehind`、`MaxFramesBehind`、`InvariantViolationCount`、
    // `OutOfOrderCount`（都在 `FramePacketQueue` 上，探针也在用）。
    const FramePacketQueue& DebugQueue() const
    {
        return m_queue;
    }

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

    // 尺寸变化的执行回调（D15）。见 `SetResizeCallback` 的说明。
    ResizeCallback m_resize_callback{nullptr};
    void* m_resize_user{nullptr};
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
    // 【P1d：改成原子】它会从主线程读（fence 查询 `GetFrameProgress`），
    // 而写发生在渲染线程；普通 uint64_t 的跨线程读写是数据竞争（S19）。
    // 条件变量的谓词在 `m_ready_mutex` 内读它 —— 原子量在最坏情况下
    // 也只是被提前看到一次，随后 notify 会再检查一遍。
    std::atomic<uint64_t> m_rendered_frames{0};

    void RenderThreadLoop();
    bool WaitForRenderThreadReady();
    void StopRenderThread();

    // （`SuspendRenderThread` / `ResumeRenderThread` 在**公共**区 —— 见那里
    //   的说明：它们解决的是**调用方**的问题，不是本类的内部细节。）

    // 渲染线程自己在帧边界上调它：应答"已暂停"，然后阻塞到被放行。
    void ParkUntilResumed();

    // ── 暂停机制的状态（D09）──────────────────────────────────────
    //
    // 【为什么用独立的互斥量 + 条件变量，不蹭 `m_ready_mutex`】
    // 因为语义不同：`m_ready_mutex` 保护的是"就绪栅栏与已渲染帧数"，
    // 而这里是"暂停握手"。共用一个锁会让两条不相关的等待互相干扰 ——
    // 比如主线程在等就绪时，渲染线程在等放行。
    std::mutex m_suspend_mutex;
    std::condition_variable m_suspend_condition;
    // 主线程置"请暂停"；渲染线程在检查点上读它。
    std::atomic<bool> m_suspend_requested{false};
    // 渲染线程置"我停了"；主线程等它。**由 `m_suspend_mutex` 保护**
    // （它是"被等的条件"，必须与条件变量配对使用）。
    bool m_render_thread_parked{false};
    // `Initialize` 的 Threaded 分支三条失败路径**共用**的收尾：
    // 先让线程退出，再按"资源是否存在"销毁设备/交换链/深度缓冲。
    // 见 .cpp 里的定义处 —— 它存在的理由就是那三条路径以前各写各的，
    // 且都不清资源（D07）。
    void AbortThreadedSetup();

    // 内容侧 teardown 是否已经跑过。**它有两个可能的调用点，位于不同线程**：
    // 渲染线程（Threaded，`RenderThreadLoop` 末尾）与主线程
    // （Immediate，`Shutdown` 里）。见 .cpp 里的说明。
    bool m_teardown_done{false};

    bool m_initialized{false};
    bool m_depth_owned{false};
    // 由 `m_ready_condition` 保护。
    bool m_render_thread_ready{false};
    // 线程报告的结果。**无论成败都要报。**
    bool m_render_thread_ok{false};

    // ── 【P1d：单状态机 + 三个计数】──────────────────────────────
    //
    // `m_context_state` 是"这个上下文处于哪个阶段"的**唯一**权威；
    // 原来的三个布尔保留（它们仍是 C++ 层的快速判断与同步条件），
    // 但任何**转移**都必须经过 `TransitionTo()`，非法转移只可能在
    // 一处被计数。
    ContextState m_context_state{ContextState::Uninitialized};
    std::atomic<uint64_t> m_context_violations{0};
    std::atomic<uint64_t> m_fence_timeouts{0};
    std::atomic<uint64_t> m_frame_identity_violations{0};
    // 生产者领先量的历史最大值（`submitted - completed`）。
    std::atomic<uint32_t> m_max_frames_behind{0};

    // 状态机转移：非法转移 → 计数 + 打印，**不改变当前状态**（调用方的
    // 代码路径已经错了，继续假装转移成功只会让错误走得更远）。
    bool TransitionTo(ContextState target, const char* why);
};

}  // namespace Daedalus::Renderer
