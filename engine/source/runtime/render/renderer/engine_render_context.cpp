#include "runtime/render/renderer/engine_render_context.hpp"

#include "runtime/render/renderer/render_graph.hpp"
#include "runtime/render/rhi/command_list.hpp"

#include <cstdio>
#include <cstring>
// 【D09：暂停握手里用 `wait_for` 的超时，需要 <chrono>】
#include <chrono>
// 【P0-A4：`new (std::nothrow)` 需要它（让帧包分配失败的错误路径可达）】
#include <new>

namespace Daedalus::Renderer
{

// ── 【P1d / G2 的可证伪注入】────────────────────────────────────────
//
// 默认 false。改成 true 重编后，`--scene` 必须失败（帧身份断言不成立 →
// 探针读到 frame_violations != 0 → exit≠0）。恢复 false 后必须全绿。
// 与仓库里其它注入同一纪律：编译期常量、不做环境变量。
namespace
{
constexpr bool kInjectFrameIdentityViolation = false;
// 【P1d / B5 的可证伪注入】把每一条状态转移都判为非法，用来验证
// "非法转移会计数并让 Initialize 失败"这条判据真的会失败。
constexpr bool kInjectContextStateViolation = false;
// 【P2 / M6a 的可证伪注入】在 pass 列表里多塞一个空 pass。
// 画面不变（不写颜色、不清屏），但 renderer 的 passes 计数会变成 2 ——
// 场景探针断言 passes == 1，因此必须失败。用来验证"pass 数来自数据"
// 这件事真的被检查，而不是只在正常路径上看起来对。
constexpr bool kInjectExtraPass = false;
// 【P2 / M6a-b 的可证伪注入】跳过 depth prepass，只发主通道。
// 画面**仍然相同**（主通道自己清深度），但 passes/distinct/barriers/draws
// 全都会变成单 pass 的值 —— 场景的 M6a KPI 断言必须失败。
constexpr bool kInjectSkipDepthPrepass = false;
// 【P3 / RDG-lite 的可证伪注入】在 pass 列表末尾追加一个只读 pass
// （用深度但只读、不写颜色）。它没有任何写声明 → 必须被剔除；
// 场景断言 `culled_passes == 0`，因此这条注入必然让 --scene 失败。
// 画面不变（剔除 = 什么都没执行），失败只可能来自剔除计数。
constexpr bool kInjectReadOnlyPass = false;
// 【P3 / M7b 的可证伪注入】追加一个**写深度、但之后没有任何 pass 读它**
// 的 pass（链式死输出）。M7a 的无写声明规则抓不到它（它有写声明），
// 只有 M7b 的活跃性分析会剔除。场景断言 `dead_output==0`，因此必红。
// 画面不变（该 pass 被整段跳过）。
constexpr bool kInjectDeadOutputPass = false;
}  // namespace

const char* ToString(ContextState state)
{
    switch (state)
    {
        case ContextState::Uninitialized: return "Uninitialized";
        case ContextState::Initializing: return "Initializing";
        case ContextState::Running: return "Running";
        case ContextState::Suspended: return "Suspended";
        case ContextState::Stopping: return "Stopping";
        case ContextState::Stopped: return "Stopped";
    }
    return "Unknown";
}

bool EngineRenderContext::TransitionTo(ContextState target, const char* why)
{
    // 合法转移表（蓝图 B5 / P1d）。**只有这一处**决定什么是合法的 ——
    // 多写一份判定就会分叉，而分叉的症状是"某个误用只在某条路径上被放过"。
    const ContextState from = m_context_state;
    bool legal = false;
    switch (from)
    {
        case ContextState::Uninitialized:
            legal = (target == ContextState::Initializing) || (target == ContextState::Stopping);
            break;
        case ContextState::Initializing:
            legal = (target == ContextState::Running) || (target == ContextState::Uninitialized);
            break;
        case ContextState::Running:
            legal = (target == ContextState::Suspended) || (target == ContextState::Stopping);
            break;
        case ContextState::Suspended:
            legal = (target == ContextState::Running) || (target == ContextState::Stopping);
            break;
        case ContextState::Stopping:
            legal = (target == ContextState::Stopped);
            break;
        case ContextState::Stopped:
            legal = false;  // 已停止的上下文不能复活（要重新 Initialize 一个新对象）
            break;
    }

    if constexpr (kInjectContextStateViolation)
    {
        legal = false;  // 注入：每一条转移都被判非法
    }

    if (!legal)
    {
        const uint64_t count = m_context_violations.fetch_add(1) + 1;
        std::fprintf(stderr,
                     "[render-context] CONTEXT STATE VIOLATION (%s): %s -> %s illegal "
                     "(violations=%llu)%s\n",
                     why != nullptr ? why : "?",
                     ToString(from),
                     ToString(target),
                     static_cast<unsigned long long>(count),
                     kInjectContextStateViolation ? " [INJECTED]" : "");
        std::fflush(stderr);
        return false;
    }

    m_context_state = target;
    return true;
}

EngineRenderContext::~EngineRenderContext()
{
    // 【析构不能负责全部收尾，但**必须**停线程 —— 这两件事的原因不同】
    //
    // 原来的析构只打印一句警告，理由是"设备可能在 Shutdown 之前就已经被
    // 销毁，那时去 Destroy 是在解引用悬垂指针 —— 比泄漏更糟"。
    // **那条理由只覆盖设备，完全没覆盖 T5 引入的新事实：自己那条线程
    // 还在跑。**（2026-10 架构审计 D06。）
    //
    // 不停线程的后果分两种，都不可接受：
    //   ① `Daedalus::Thread` 里的 `std::thread` 在 joinable 时析构
    //      → **`std::terminate`**。这是**确定性**的 abort，不是竞态 ——
    //      只要 Threaded 模式下有一条不调 `Shutdown()` 的退出路径就会中
    //      （游戏里最常见的形态：资产加载失败就 `return 1`）。
    //   ② 派生对象的成员（`SceneContext` 的 `m_readback_*`）可能在
    //      本对象析构之前就已经没了，而渲染线程的 `after_pass` 回调
    //      仍在读写它们 = UAF。`SceneContext` 的成员声明顺序使这一点
    //      必然成立，不是"可能"。
    //
    // 【为什么"停线程"在这里是安全的，而"销毁设备"不是】
    // 看头文件的成员声明顺序：`m_render_thread`（:356）在
    // `m_queue`（:333）、`m_renderer`（:309）、`m_callbacks`（:310）
    // **之后**声明 → 逆序析构 → **本析构体执行时它们全都还活着**。
    // 所以 `StopRenderThread()`（它要 `m_queue` 与 `m_render_thread`）
    // 在这里是完备的。
    //
    // 而设备不行：`m_device`（:305）声明在**更前面** → 更晚析构，但它的
    // 生死由**调用方**决定（`RHI::Device::Destroy` 是显式的），析构体
    // 无法知道指针是否还有效。所以这里**只停线程，仍然不碰设备** ——
    // 保留原来那句警告的位置与理由，只是不再把它当作"什么都不做"的借口。
    //
    // 【这就是"析构可以少做，但不能不做"的边界】
    // 停线程：析构能做、且必须做（它只依赖本对象自己的成员）。
    // 销毁设备：析构不能做（它依赖外部的生命周期）。
    if (m_render_thread.IsRunning())
    {
        StopRenderThread();
        std::fprintf(stderr,
                     "[render-context] '%s' destroyed while the render thread was still running. "
                     "The thread has been stopped (otherwise its std::thread would terminate the "
                     "process), but the device was NOT released -- call Shutdown() to do that.\n",
                     m_debug_name ? m_debug_name : "<unnamed>");
        return;
    }

    // 【析构不是收尾的地方，但也不能静默】
    // 与 Renderer 的约定一致：不说"我替你收好了"，而是把"你忘了"说出来。
    if (m_initialized)
    {
        std::fprintf(stderr,
                     "[render-context] '%s' destroyed without Shutdown(). The device, swap chain "
                     "and renderer were NOT released.\n",
                     m_debug_name ? m_debug_name : "<unnamed>");
    }
}

// ─────────────────────────────────────────────────────────────────────
// 尺寸相关的资源
//
// 【创建与重建必须是同一段代码】
// `Initialize` 与 `Resize` 都调它。写成两份会在"加一个新资源"时
// 只改一份，于是 resize 之后那个资源还停在旧尺寸 —— 而症状是
// 越界或画面撕裂，不是报错。
// ─────────────────────────────────────────────────────────────────────
bool EngineRenderContext::CreateSizeDependentResources()
{
    // 深度缓冲。initial_state = DepthWrite：本层会把它当作深度附着点用，
    // 所以它一开始就该在那个状态，而不是 UNKNOWN 等着第一次转换。
    RHI::TextureDesc depth_desc;
    depth_desc.width = m_width;
    depth_desc.height = m_height;
    depth_desc.format = RHI::TextureFormat::D32_FLOAT;
    depth_desc.is_depth_stencil = true;
    depth_desc.initial_state = RHI::ResourceState::DepthWrite;
    depth_desc.debug_name = "RenderContextDepth";
    m_depth_buffer = m_device->CreateTexture(depth_desc);
    if (!m_depth_buffer.IsValid())
    {
        std::fprintf(
            stderr, "[render-context] CreateTexture(depth %ux%u) failed\n", m_width, m_height);
        return false;
    }
    m_depth_owned = true;
    return true;
}

void EngineRenderContext::DestroySizeDependentResources()
{
    if (m_depth_owned && m_depth_buffer.IsValid())
    {
        m_device->Destroy(m_depth_buffer);
        m_depth_buffer = {};
        m_depth_owned = false;
    }
}

// ─────────────────────────────────────────────────────────────────────
// 生命周期
// ─────────────────────────────────────────────────────────────────────

bool EngineRenderContext::Initialize(const Desc& desc)
{
    // ── ⓪ 重入守卫：必须在**任何副作用之前** ──────────────────────
    //
    // 原来没有守卫（2026-10 架构审计 D13），于是第二次 `Initialize` 会：
    //   * `m_device = RHI::Device::Create(...)` **覆盖**第一个设备指针
    //     → 第一个设备 + 交换链 + 深度缓冲 + 窗口 **全部泄漏**，
    //       而且没有任何一条日志说这件事发生了
    //   * Threaded 变体先撞 `Thread::Start` 的"已在运行"拒绝 → 返回 false，
    //     而**第一条渲染线程仍在跑**
    //   * `m_queue.Initialize()` 再跑一遍，把在建的队列状态重置掉
    //
    // 【为什么放在参数校验之前】
    // 校验是纯读的、没有副作用，所以顺序在语义上无所谓 —— 但"重入"
    // 是比"参数不合法"**更根本**的错误：调用方搞错了对象的生命周期，
    // 而不是填错了一个字段。先报更根本的那条，诊断才不会跑偏。
    //
    // 【判据为什么是两个条件的或】
    // `m_initialized` 覆盖成功过一次的情形；`m_device != nullptr` 覆盖
    // "上一次 Initialize 失败在中途、但设备已经建出来了"的情形
    // （见 `Shutdown` 里关于 D07 的说明）。只看 `m_initialized` 会漏掉后者，
    // 而那正是会泄漏的那一种。
    if (m_initialized || m_device != nullptr)
    {
        std::fprintf(stderr,
                     "[render-context] Initialize REFUSED: '%s' is already initialized "
                     "(initialized=%d device=%s). Call Shutdown() first, or use a new instance -- "
                     "re-initializing would overwrite the device pointer and leak the whole first "
                     "generation.\n",
                     m_debug_name ? m_debug_name : "<unnamed>",
                     m_initialized ? 1 : 0,
                     m_device != nullptr ? "non-null" : "null");
        return false;
    }

    if (desc.native_window == nullptr)
    {
        std::fprintf(stderr, "[render-context] Initialize: native_window is null\n");
        return false;
    }
    if (desc.width == 0 || desc.height == 0)
    {
        std::fprintf(
            stderr, "[render-context] Initialize: zero extent (%ux%u)\n", desc.width, desc.height);
        return false;
    }

    // ── 【P1d：单状态机】────────────────────────────────────────
    // 从这里开始是 Initializing；任何一条失败路径都由下面的 guard
    // 把状态退回 Uninitialized —— 失败路径有 8 条，逐条手写一定会漏。
    if (!TransitionTo(ContextState::Initializing, "Initialize"))
    {
        return false;
    }
    struct InitStateGuard
    {
        EngineRenderContext* self;
        ~InitStateGuard()
        {
            if (self->m_context_state == ContextState::Initializing)
            {
                self->TransitionTo(ContextState::Uninitialized, "Initialize failed");
            }
        }
    } init_state_guard{this};

    m_width = desc.width;
    m_height = desc.height;
    m_frames_in_flight = desc.frames_in_flight;
    // 【这两个必须存成成员】`Threaded` 下建设备发生在**渲染线程**上，
    // 那时 `Desc`（`Initialize` 的栈参数）还在，但依赖"另一条线程在读
    // 我的栈参数"是一件需要论证的事。存成成员就没有这个问题。
    // 漏掉它们的症状是 `native_window is null` —— 交换链建不出来，
    // 而报错指向的是"窗口句柄为空"，不是"你忘了赋值"。
    m_native_window = desc.native_window;
    m_device_api = desc.api;
    // 直接赋值，不走 SetRenderMode —— 那里会打印一行"模式切换"，
    // 而初始化不是切换（它没有"从哪来"）。启动时说一次模式由
    // 调用方自己打印（探针会把它写进验收输出）。
    m_render_mode = desc.render_mode;

    // 【调用者线程 —— 它是判据的一半，不是诊断噪音】
    // `Threaded` 下"真的有第二条线程"这件事，只有把**调用者的 id** 与
    // **渲染线程的 id** 放在一起才看得出来。
    //
    // 【为什么不能用 `content setup on thread N` 那句】它是渲染线程
    // **自己**打的（内容创建回调就跑在渲染线程上），拿它去跟渲染线程的 id
    // 比，等于拿线程比自己 —— 那条判据因此曾经被写成**恒真**。
    std::fprintf(stderr, "[render] Initialize: caller thread %u\n", Daedalus::ThisThreadId());

    // ── 帧数据的存放（T3）────────────────────────────────────────
    //
    // FramePacketQueue::kSlotCount 块包缓冲（队列）+ 1 块 immediate 包，
    // **在堆上**。见 renderer/frame_packet.hpp 的文件头：一个包约 106 KB，
    // 而 `EngineRenderContext` 会被放在栈上（`SceneContext` 就是栈上的
    // 局部变量）—— 内联进去会把栈打爆，而且是在运行期、在别人的机器上。
    //
    // 【把大小打印出来】它是一份文档会引用的数字，也是"容量是不是
    // 悄悄变大了"的第一手证据。这类数字不打印出来，就只能靠人去算。
    //
    // 【P0-A4：这里的 "x3" 是过期数字】队列已从 2 块改成 3 块
    // （MaxReady=1 → MaxReady+2=3），加上 immediate 那份一共 4 块。
    // 数字改成从常量算：**能自动生成的就别手写**。
    const size_t packet_bytes = FramePacketQueue::PacketBytes();
    const size_t total_packets = 1 + FramePacketQueue::kSlotCount;
    std::fprintf(stderr,
                 "[render] frame packet: %zu bytes each, x%zu (immediate x1 + queue x%u) = %zu bytes\n",
                 packet_bytes,
                 total_packets,
                 FramePacketQueue::kSlotCount,
                 packet_bytes * total_packets);

    // 【P0-A4：`make_unique` 抛异常，不会返回 nullptr】原来的
    // `if (m_immediate_packet == nullptr)` 是**死分支**：内存不足时
    // 抛出 `bad_alloc` 直接穿出 Initialize，而不是走那条"报错返回 false"。
    // 用 nothrow 让错误路径可达（两条分配都改掉）。
    m_immediate_packet.reset(new (std::nothrow) FramePacket());
    if (m_immediate_packet == nullptr || !m_queue.Initialize())
    {
        std::fprintf(stderr, "[render-context] Initialize: frame packet allocation failed\n");
        return false;
    }
    m_debug_name = desc.debug_name;

    // (设备/交换链/渲染器/内容的创建已抽成下面两个函数 —— 因为
    //  `Threaded` 模式下它们是**渲染线程**调的，而 `Immediate` 下是
    //  主线程调的。两条路径调用同一段代码，差别只在"谁调"。)
    if (m_render_mode == RenderMode::Threaded)
    {
        // 【这一行原来带着一句假注释："线程体里会检查它"】
        //
        // `RenderThreadLoop` **从来没有读过 `m_initialized`**
        // （2026-10 架构审计 D18 逐行对过）。
        //
        // 【它为什么不只是"过期的说明"】那句话在为**置位时机**背书：
        // 有了它，在 `Start()` **之前**置 `m_initialized = true` 看起来是
        // 安全的（"线程会检查它"）。而实际上那个窗口里 `m_device` 还是
        // nullptr —— 任何读到"已初始化"就去用设备的人都会解引用空指针。
        // 我实现 D13 的重入守卫时正是先读了这句话，才不得不自己去核一遍。
        //
        // 【真实情况】它置在这里是因为**启动序列需要一个"正在初始化"的
        // 标记**：三条失败路径（起线程失败、就绪超时、setup 失败）都要
        // 把它回滚成 false（现在统一走 `AbortThreadedSetup`）。
        // 它不是给线程读的，是给**本对象的状态机**用的。
        m_initialized = true;

        if (!m_render_thread.Start("DaedalusRenderThread",
                                   [this]
                                   {
                                       RenderThreadLoop();
                                   }))
        {
            std::fprintf(stderr,
                         "[render-context] FAILED to start the render thread. Refusing to continue "
                         "rather than silently falling back to Immediate (that would make 'both "
                         "modes render the same' trivially true).\n");
            AbortThreadedSetup();
            return false;
        }

        // 超时是必须的：线程里任何一处失败都会让它不报告就绪，
        // 而没有超时的等待会把失败变成一次挂起。
        if (!WaitForRenderThreadReady())
        {
            std::fprintf(stderr,
                         "[render-context] the render thread never became ready (see its log "
                         "above for the reason)\n");
            // 【注意这里**不能**只 `m_initialized = false` 就返回】
            // 原代码正是那么做的，于是"主线程放弃了、但渲染线程之后把设备
            // 建成功了"这一种情形留下一个**永不销毁的设备**（D07）。
            // `AbortThreadedSetup` 等线程退出、再按**资源是否存在**收尾。
            AbortThreadedSetup();
            return false;
        }

        if (!m_render_thread_ok)
        {
            // 【这句话不能写成 "FAILED to start"】线程**确实起来了**，
            // 失败的是它的 setup。第一版两句用了同一段文案，
            // 于是"起来了但建失败"被读成"没起来" —— 要查的地方完全不同。
            std::fprintf(stderr,
                         "[render-context] the render thread started but its setup FAILED\n");
            AbortThreadedSetup();
            return false;
        }

        std::fprintf(
            stderr, "[render-context] up: device owned by render thread %u\n", m_render_thread_id);

        TransitionTo(ContextState::Running, "Initialize ok (threaded)");
        return true;
    }

    // Immediate：全部在主线程上，一行线程都不起。
    if (!CreateDeviceAndSwapChain(desc) || !CreateRendererAndContent(desc))
    {
        return false;
    }

    m_initialized = true;
    TransitionTo(ContextState::Running, "Initialize ok (immediate)");
    return true;
}

bool EngineRenderContext::CreateDeviceAndSwapChain(const Desc& desc)
{
    // 【这里没有 `native_window` 守卫，而且不该有】
    //
    // 2026-10 我差点在这里加一条：当时读到"`native_window` 为 null 时
    // 后端各自拒绝"，就以为公共层没有守卫。**实际上 `Initialize` 开头
    // 已经检查过了**（本文件 :74，打印 `[render-context] Initialize:
    // native_window is null`）。再加一条会得到两处检查、两处文案，
    // 而它们迟早会分叉 —— 这正是本项目反复踩的那类"同一概念两份实现"。
    //
    // 【本函数**不**校验设备：它没有设备可校验】
    // 设备是**本函数自己创建**的（下面 `RHI::Device::Create`），
    // `Desc` 里没有 device 字段。Threaded 下整条 `CreateDeviceAndSwapChain`
    // 跑在渲染线程上 —— 那正是 T1"设备由谁创建就归谁"的来源。
    RHI::DeviceDesc device_desc;
    device_desc.api = desc.api;
    device_desc.frames_in_flight = desc.frames_in_flight;
    device_desc.debug_name = desc.debug_name;

    // （`m_width` / `m_height` 在 `Initialize` 开头已经取过 `desc` 的值 ——
    //   这里不重复赋值，那只会多一处要同步的地方。）
    m_device = RHI::Device::Create(device_desc);
    if (m_device == nullptr)
    {
        std::fprintf(stderr, "[render-context] could not create a device\n");
        return false;
    }

    RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = desc.native_window;
    swap_desc.width = m_width;
    swap_desc.height = m_height;
    m_swap_chain = m_device->CreateSwapChain(swap_desc);
    if (!m_swap_chain.IsValid())
    {
        std::fprintf(stderr, "[render-context] CreateSwapChain failed\n");
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
        return false;
    }

    if (!CreateSizeDependentResources())
    {
        m_device->DestroySwapChain(m_swap_chain);
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
        return false;
    }
    return true;
}

bool EngineRenderContext::CreateRendererAndContent(const Desc& desc)
{
    RendererDesc renderer_desc;
    renderer_desc.device = m_device;
    renderer_desc.debug_name = desc.debug_name;
    if (!m_renderer.Initialize(renderer_desc))
    {
        std::fprintf(stderr, "[render-context] Renderer::Initialize failed\n");
        DestroySizeDependentResources();
        m_device->DestroySwapChain(m_swap_chain);
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
        return false;
    }

    // ── 内容创建（T4）────────────────────────────────────────────
    //
    // 【这个位置就是 T4 的全部内容】设备、交换链、渲染器都好了，
    // 而**帧循环还没开始** —— 于是内容创建与"谁拥有设备"是同一条线程，
    // 不需要任何交接机制。
    //
    // 【T5 之后它跑在哪条线程上，由调用者决定】`Immediate` 时是主线程，
    // `Threaded` 时是渲染线程（因为整段都在 `RenderThreadLoop` 里被调）。
    // **回调自己不知道也不关心** —— 它只检查"我是不是设备的 owner"，
    // 而那在两种模式下都成立。
    if (m_setup_callbacks.setup != nullptr)
    {
        SetupContext setup;
        setup.device = m_device;
        setup.renderer = &m_renderer;
        setup.swap_chain = m_swap_chain;
        // 【用交换链的实际尺寸，不是 `m_width`/`m_height`】
        // 两者通常相同，但 resize 之后窗口请求尺寸与实际生效尺寸
        // 可能不一致，而回读区域必须与后备缓冲一致。
        //
        // 【取一次，不取两次】`GetCurrentBackBuffer` 会随帧轮转，
        // 两次调用之间有理论上的窗口；而这里要的是"同一个"后备缓冲的尺寸。
        const RHI::TextureHandle back_buffer = m_device->GetCurrentBackBuffer(m_swap_chain);
        const RHI::Device::TextureInfo back_buffer_info = m_device->GetTextureInfo(back_buffer);
        setup.width = back_buffer_info.width;
        setup.height = back_buffer_info.height;

        if (!m_setup_callbacks.setup(setup, m_setup_callbacks.user))
        {
            std::fprintf(stderr, "[render-context] content creation callback failed\n");
            m_renderer.Shutdown();
            DestroySizeDependentResources();
            m_device->DestroySwapChain(m_swap_chain);
            RHI::Device::Destroy(m_device);
            m_device = nullptr;
            return false;
        }
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 渲染线程（T5）
// ─────────────────────────────────────────────────────────────────────

bool EngineRenderContext::WaitForRenderThreadReady()
{
    std::unique_lock<std::mutex> lock(m_ready_mutex);
    return m_ready_condition.wait_for(lock,
                                      std::chrono::seconds(10),
                                      [this]
                                      {
                                          return m_render_thread_ready;
                                      });
}

void EngineRenderContext::RenderThreadLoop()
{
    // ① 先登记身份。必须在**任何设备调用之前** —— 设备就是本线程
    // 马上要建的，而 `Device` 会把创建线程记成 owner。
    m_render_thread_id = Daedalus::ThisThreadId();

    // ② 建设备、交换链、渲染器、内容。
    //
    // 【为什么整段都在这条线程上】设备的 owner 在构造时就定了，
    // 所以"谁来用"必须等于"谁来建"。
    Desc desc;
    desc.native_window = m_native_window;
    desc.width = m_width;
    desc.height = m_height;
    desc.api = m_device_api;
    desc.frames_in_flight = m_frames_in_flight;
    desc.debug_name = m_debug_name;
    desc.render_mode = m_render_mode;

    const bool ok = CreateDeviceAndSwapChain(desc) && CreateRendererAndContent(desc);

    if (ok)
    {
        // 【`mine` 与 `owner` 是两个不同的量，T1 的契约靠它们的相等来确认】
        // `mine` 是本线程领到的 id，`owner` 是**设备记录的**创建线程。
        //
        // 【但"渲染线程真的是另一条线程吗"不能靠这一行】它要拿本线程的 id
        // 与**调用者**的 id 比 —— 而调用者那行由主线程在 `Initialize` 开头打。
        //
        // 【这条判据第一版写错了，值得记】它拿这里的 `owner` 去跟调用者比，
        // 而 `owner == m_render_thread_id`（两者来自同一个表达式），
        // 于是那条检查**恒真**。是注入验证发现的：谎报渲染线程 id 之后
        // 验收照样通过。**一条恒真的判据在自动化里等于没有判据。**
        std::fprintf(stderr,
                     "[render-thread] up: mine=%u owner=%u %s\n",
                     m_render_thread_id,
                     m_device->GetRenderOwner(),
                     (m_render_thread_id == m_device->GetRenderOwner()) ? "owns-device"
                                                                        : "MISMATCH");
    }

    // ③ 报告就绪（或失败）。**无论成败都要报** —— 不报的话主线程只能
    // 等到超时，而超时的诊断是"它没就绪"，不是真正的失败原因。
    {
        const std::lock_guard<std::mutex> lock(m_ready_mutex);
        m_render_thread_ok = ok;
        m_render_thread_ready = true;
    }
    m_ready_condition.notify_all();

    if (!ok)
    {
        std::fprintf(stderr, "[render-thread] setup FAILED; exiting\n");
        return;
    }

    // ④ 帧循环。
    //
    // 【为什么用 `TryConsume` + 短暂让出，而不是阻塞的 `Consume`】
    // "暂时没有帧"与"再也不会有帧"是两件事，而阻塞版分不出来。
    // 一旦主线程停止发布（正在关停），阻塞版会让渲染线程永远等在
    // 条件变量上，而主线程此刻正在等它退出 —— **那是死锁。**
    //
    // 【每帧画完之后通知一次】那是 `WaitForRenderedFrames` 等的信号。
    // 注意它与队列的 `GetConsumedCount()` 是两件事：
    // 后者在 `TryConsume()` 返回时就 ++ 了，那时 `RenderOnce` 才刚开头。
    const auto note_rendered = [this]
    {
        {
            const std::lock_guard<std::mutex> lock(m_ready_mutex);
            m_rendered_frames.fetch_add(1, std::memory_order_release);
        }
        // 【P1d：更新"最大领先"高水位】领先量 = 提交数 - 已完成数。
        // 峰值只可能出现在"刚画完一帧"这一刻之后的一瞬；放进这个
        // 已加锁的位置，把它变成累计、可事后查询的事实（与队列的
        // MaxFramesBehind 同源判据，后者量的是队列深度）。
        {
            const uint64_t submitted = m_queue.GetPublishedCount();
            const uint64_t completed = m_rendered_frames.load(std::memory_order_acquire);
            const uint32_t behind =
                submitted > completed ? static_cast<uint32_t>(submitted - completed) : 0;
            if (behind > m_max_frames_behind.load(std::memory_order_relaxed))
            {
                m_max_frames_behind.store(behind, std::memory_order_relaxed);
            }
        }
        m_ready_condition.notify_all();
    };

    while (!m_queue.IsStopRequested())
    {
        // ── 【暂停检查必须在**帧边界**上】（D09）──────────────────
        //
        // 位置是刻意的：在等包**之前**。于是暂停发生在"上一帧已经画完、
        // 下一帧还没开始"那一刻 —— 正是主线程安全地碰设备的唯一时机。
        //
        // 【为什么主线程需要它】`SceneContext::ReadBackLastFrame()` 跑在
        // 主线程，而它要做 `WaitIdle` / `MapBuffer` / `UnmapBuffer`
        // —— 全是设备操作。而渲染线程**仍在跑**：它会继续消费帧、
        // 继续写那块回读缓冲，甚至在 resize 时销毁并重建它。
        // `WaitForRenderedFrames` 只保证"第 N 帧画完了"，**不保证
        // 渲染线程停下来了** —— 所以那里是一个真实的并发窗口。
        //
        // 有了这一段，"主线程碰设备"与"渲染线程跑帧"就互斥了 ——
        // 而那正是 D09 想给那些入口加守卫时缺的前提。
        if (m_suspend_requested.load(std::memory_order_acquire))
        {
            ParkUntilResumed();
            continue;  // 恢复后重新取包（期间可能有新包，也可能已请求停止）
        }

        // 【等"下一帧 或 退出"，不是自旋】见
        // `FramePacketQueue::WaitForPacketOrStop` 的说明：只阻塞等帧会
        // 在关停时死锁，只自旋会烧 CPU。同一个条件变量同时覆盖两件事。
        //
        // 【超时值保持默认的 100ms —— 我试过收到 5ms，实测**改变了像素**】
        //
        // 收小它的动机是"让暂停请求被更快看到"。实测结果：
        //
        //     --scene --render-mode threaded  →  geometry 43699 → 43834
        //                                       clear    877901 → 877766
        //     而 WaitForRenderedFrames 从"不超时"变成"每次都超时"
        //
        // 原因不是暂停机制本身，而是**轮询频率变了之后渲染线程多跑了一帧**：
        // 原来生产者领先、消费者每 100ms 才醒一次，于是主线程在
        // `WaitForRenderedFrames` 里等到的"第 N 帧"与交换链里那张图是同一张；
        // 5ms 之后消费者追上了那个尾帧，主线程读到的就**换了一帧**。
        //
        // 那是"读到了另一张（同样正确的）图"—— 但**签名变了就是判据破了**，
        // 而这一整套验证的价值正建立在"四组合逐字节相同"上。
        // 所以恢复 100ms：代价是暂停最多晚 100ms 生效，而它只发生在
        // 回读那一刻（一次），换来的是基线不动。
        //
        // 【如果将来真的需要更快的暂停】正确的做法是让暂停**打断那次等待**
        // （用 `m_suspend_condition` 而不是靠超时轮询），而不是缩短超时 ——
        // 缩短超时会顺带改变消费者的调度节奏，而那是**判据**的一部分。
        const FramePacket* packet = m_queue.WaitForPacketOrStop();
        if (packet == nullptr)
        {
            // 【P0-A1：fatal 必须变成"线程停下来"，而不是继续空转】
            // 不变式违约说明队列记账已不可信；继续跑只会把错误拖远，
            // 而探针/验收靠的是"失败可见"，不是"失败后还能画几帧"。
            if (m_queue.HasFatalError())
            {
                std::fprintf(stderr,
                             "[render-thread] FATAL: frame queue invariant violated "
                             "(%llu violation(s)) -- stopping the render thread now.\n",
                             static_cast<unsigned long long>(
                                 m_queue.InvariantViolationCount()));
                break;
            }
            continue;
        }
        RenderOnce(*packet);
        // 【P1：读完必须显式释放】（第 10 轮）
        // 漏掉这一行会让那一块永远停在 Reading，症状是生产者卡住 ——
        // 而那正是 D24 ② 的形态。见 frame_queue.hpp 里 `ReleaseSlot()` 的说明。
        m_queue.ReleaseSlot();
        note_rendered();
    }

    // ⑤ 退出前把已发布但还没消费的帧跑完。
    //
    // 【为什么不能直接退】否则最后一帧会被丢掉，而回读在主线程 ——
    // 它会读到一张**没画完的图**。那看起来像渲染 bug，不像关停 bug。
    //
    // 【P0-A1】fatal 时不排空：队列已经不可信，`TryConsume()` 会立即
    // 返回 nullptr，这里显式写出来是为了让"为什么没排空"有可读原因。
    if (m_queue.HasFatalError())
    {
        std::fprintf(stderr,
                     "[render-thread] skipping drain: frame queue is in a fatal state.\n");
    }
    while (!m_queue.HasFatalError())
    {
        const FramePacket* packet = m_queue.TryConsume();
        if (packet == nullptr)
        {
            break;
        }
        RenderOnce(*packet);
        m_queue.ReleaseSlot();
        note_rendered();
    }

    // ⑥ 【P1a：归还槽位信用已删除】
    // 那一步存在的理由是"主线程可能阻塞在 BeginProduce 的信用上"。
    // 信用机制删除后，生产者只等"这一块是 Free"；线程退出前已经
    // drain 完所有已发布帧，生产者要么拿到 Free 槽位，要么收到 stop。
    m_queue.RequestStop();

    // ⑦ 设备是本线程的，所以渲染层资源也由本线程释放。
    m_renderer.Shutdown();

    // ⑧ 内容侧的 teardown —— **必须在渲染线程上**（D08）
    //
    // 位置在 `Renderer::Shutdown()` **之后**：那一句已经释放了网格，
    // 而场景的材质登记项引用 PSO / 布局 / BindGroup，先摘材质再销毁它们。
    //
    // 【为什么不能由主线程在 `Shutdown()` 里代劳】
    // 实测过那种写法，threaded 模式下会打印
    // `content teardown on thread 1 (device owner 2, DIFFERENT)` ——
    // 主线程销毁渲染线程的设备资源。它之所以没出事，是因为那些
    // `Destroy` 入口**没有归属守卫**（D09，静默绕过），而不是因为那样是对的。
    //
    // 内容创建跑在哪条线程上，销毁就必须跑在哪条线程上。
    if (m_setup_callbacks.teardown != nullptr && !m_teardown_done)
    {
        SetupContext teardown_context;
        teardown_context.device = m_device;
        teardown_context.renderer = &m_renderer;
        teardown_context.swap_chain = m_swap_chain;
        teardown_context.width = m_width;
        teardown_context.height = m_height;
        m_setup_callbacks.teardown(teardown_context, m_setup_callbacks.user);
        m_teardown_done = true;
    }

    std::fprintf(stderr, "[render-thread] down\n");
}

void EngineRenderContext::ParkUntilResumed()
{
    // 【这条线程停在这里，直到主线程放行】**在帧边界上**，
    // 所以设备此刻是静止的（上一帧的 `EndFrame` 已经提交并 Present）。
    {
        const std::lock_guard<std::mutex> lock(m_suspend_mutex);
        m_render_thread_parked = true;
    }
    m_suspend_condition.notify_all();

    // 【等"放行 或 退出"】两件事共用一个条件变量，理由与
    // `WaitForPacketOrStop` 把"有帧"与"要停"合并是同一个：
    // 分开等会漏掉一个，而漏掉"要停"就是关停时死锁。
    std::unique_lock<std::mutex> lock(m_suspend_mutex);
    m_suspend_condition.wait(lock,
                             [this]
                             {
                                 return !m_suspend_requested.load(std::memory_order_acquire) ||
                                        m_queue.IsStopRequested();
                             });
    m_render_thread_parked = false;
}

bool EngineRenderContext::SuspendRenderThread()
{
    // 【为什么 Immediate 下是空操作】那种模式**没有第二条线程** ——
    // 调用方本来就是设备的归属者，独占已经天然成立。
    // 让它也走一遍暂停/放行只会多出两个无意义的状态转换。
    if (m_render_mode != RenderMode::Threaded || !m_render_thread.IsRunning())
    {
        return true;
    }

    if (m_context_state != ContextState::Running)
    {
        m_context_violations.fetch_add(1);
        std::fprintf(stderr,
                     "[render-context] SuspendRenderThread REFUSED: context is %s\n",
                     ToString(m_context_state));
        return false;
    }

    {
        // 【这里**不能**是 `const std::unique_lock`】`wait_for` 要释放并
        // 重新获取这把锁，所以它取的是非 const 引用（编译错误会明说
        // "cannot convert from const std::unique_lock to ...&"）。
        std::unique_lock<std::mutex> lock(m_suspend_mutex);
        m_suspend_requested.store(true, std::memory_order_release);
        // 【等它真的停住，不是等它收到请求】
        // 只置标志就返回，渲染线程可能正好在 `RenderOnce` 中间 ——
        // 那时主线程去碰设备就是我们要防的那件事。所以必须等应答。
        //
        // 超时只是保险：正常情况下渲染线程在 5ms 内就会到检查点
        // （`WaitForPacketOrStop(5)` 的周期）。
        m_suspend_condition.wait_for(lock,
                                     std::chrono::milliseconds(2000),
                                     [this]
                                     {
                                         return m_render_thread_parked ||
                                                !m_render_thread.IsRunning();
                                     });
    }

    if (!m_render_thread_parked)
    {
        // 【说出来，而不是静默放行】静默放行会让调用方在"以为独占"的
        // 情况下碰设备 —— 那正是这一整套机制要防的。P1d 起返回 false，
        // 调用方**必须**据此放弃设备操作（以前只打印，调用方照样碰）。
        m_fence_timeouts.fetch_add(1);
        std::fprintf(stderr,
                     "[render-context] SuspendRenderThread: the render thread did not park "
                     "within 2s (timeouts=%llu). Returning false -- the caller must NOT touch "
                     "the device; it does not have exclusive access.\n",
                     static_cast<unsigned long long>(m_fence_timeouts.load()));
        return false;
    }

    // ── 【告诉设备"渲染停了"，这样销毁类入口的判据才成立】（D09）──
    //
    // 位置在**确认停住之后**：早置位会让"还没停就允许任意线程销毁"。
    //
    // 【为什么暂停也算"停了"】因为那些入口真正需要的前提是
    // "没有在飞的工作"，而暂停恰好给了这个前提 —— 与关停给的是同一件事，
    // 只是线程还活着。`ThreadAffinity::RenderOwnerOrStopped` 那一档
    // 表达的就是这两种情形的并集。
    if (m_device != nullptr)
    {
        m_device->SetRenderStopped(true);
    }

    TransitionTo(ContextState::Suspended, "SuspendRenderThread");
    return true;
}

bool EngineRenderContext::ResumeRenderThread()
{
    if (m_render_mode != RenderMode::Threaded || !m_render_thread.IsRunning())
    {
        return true;
    }
    if (m_context_state != ContextState::Suspended)
    {
        // 【重复 Resume 是有害的静默操作】它会把"已停"提前收回，
        // 让渲染线程在调用方仍以为独占时开始跑帧。
        m_context_violations.fetch_add(1);
        std::fprintf(stderr,
                     "[render-context] ResumeRenderThread REFUSED: context is %s\n",
                     ToString(m_context_state));
        return false;
    }

    // 【先收回"已停"，再放行渲染线程】顺序不能反：反过来的话，
    // 渲染线程可能已经开始下一帧，而设备还以为"已停"——
    // 那正是这一整套要防的窗口。
    if (m_device != nullptr)
    {
        m_device->SetRenderStopped(false);
    }

    {
        const std::lock_guard<std::mutex> lock(m_suspend_mutex);
        m_suspend_requested.store(false, std::memory_order_release);
    }
    m_suspend_condition.notify_all();
    TransitionTo(ContextState::Running, "ResumeRenderThread");
    return true;
}

void EngineRenderContext::StopRenderThread()
{
    if (!m_render_thread.IsRunning())
    {
        return;
    }
    // 顺序不能反：先让**生产侧**醒来，再要求消费侧退出。
    // 【P1a：原来这里先调 `ReturnAllCredits()`】信用机制删除后，生产者
    // 等的是"这一块是 Free"，下面锁内的 `RequestStop()`（含 `WakeAll()`）
    // 已经能唤醒它；并且它还必须同时通知挂起中的渲染线程（见下）。

    // ── 【D24 ② 的第二半：请求停止必须**也**唤醒一个挂起的渲染线程】──
    //
    // `SuspendRenderThread()` 让渲染线程停在 `ParkUntilResumed()` 里等
    // `m_suspend_condition`。而 `m_queue.RequestStop()` 里的 `WakeAll()`
    // 通知的是**队列那个**条件变量（`m_ready`）—— 两个 `condition_variable`
    // 互不影响，于是那条线程永远不醒，`Join()` 永久等待。
    //
    // 【为什么"谓词写对了"不够】`ParkUntilResumed()` 的谓词里**确实**检查了
    // `m_queue.IsStopRequested()` —— **但谓词只在被唤醒时才求值**，
    // 而这次唤醒永远不会来。这是条件变量最经典的坑。
    //
    // 【锁的作用域是刻意的：`Join()` **不在**锁内】
    //   持锁置标志 + 通知   → 关掉"置标志与进入等待之间"那个窗口
    //   释锁再 Join          → 否则渲染线程醒来后想拿这把锁就会被我们挡住
    {
        const std::lock_guard<std::mutex> lock(m_suspend_mutex);
        m_queue.RequestStop();
        m_suspend_condition.notify_all();
    }

    m_render_thread.Join();

    // 【线程真的退出了 —— 现在"已停"是事实，不是意图】（D09）
    //
    // 位置在 `Join()` **之后**：`Join` 返回意味着那条线程已经结束，
    // 于是它的写与这里的读之间有了 happens-before —— 这也正是那个
    // 普通 bool 不需要额外同步的理由。
    //
    // 关停路径上后面的 `DestroySwapChain` / `Destroy` 都靠它放行
    // （那时归属线程已经不在，而销毁必须在它之后 —— Vulkan 侧是 UAF）。
    if (m_device != nullptr)
    {
        m_device->SetRenderStopped(true);
    }
}

void EngineRenderContext::AbortThreadedSetup()
{
    // 【这个函数存在的理由：失败路径以前各写各的，而且都不清资源】
    //
    // `Initialize` 的 Threaded 分支有三条失败路径（起线程失败、就绪超时、
    // setup 失败），它们原来都只是 `m_initialized = false; return false;`。
    // 问题在于**渲染线程可能已经把设备建出来了** —— 主线程的放弃与线程的
    // 成功是两件独立的事，所以那三条路径都可能留下一个永远不会被销毁的
    // 设备、交换链、深度缓冲（2026-10 架构审计 D07）。
    //
    // 现在三条路径都走这里，于是它们**不可能分叉** —— 与"两种模式共用
    // 同一段 `RenderOnce`"是同一个手法：把重复的收尾收敛成一个调用点，
    // 分叉就只可能来自这个函数本身，而它一眼能看完。
    //
    // 【为什么先 Join 再收资源，而不是反过来】
    // 设备属于那条线程（T1）。在它还活着的时候去 `Destroy`，两个后端都会
    // 撞上"资源仍在被另一条线程使用"—— 而 Vulkan 侧的资源销毁没有退役
    // 队列兜底，那是 UAF。所以：先让线程彻底退出，再按事实收尾。
    if (m_render_thread.IsRunning())
    {
        m_queue.RequestStop();
        m_render_thread.Join();
    }

    // 【按"资源是否存在"收尾，不按标志位】理由见 `Shutdown` 里那段说明。
    // `Shutdown` 的守卫是 `!m_initialized && m_device == nullptr`，而在
    // 这三条失败路径上 `m_device` **可能非空** —— 所以直接调它是安全的，
    // 而且它做的正是我们要的（尺寸资源 → renderer → 交换链 → 设备）。
    // `m_initialized` 此时是 false，`Shutdown` 末尾会再置一次，无害。
    Shutdown();
}

void EngineRenderContext::Shutdown()
{
    // 【守卫查的是"还有没有东西要收"，不是"标志位说初始化成功了"】
    //
    // 原来的守卫是 `if (!m_initialized) return;`，而它在**失败路径上是错的**
    // （2026-10 架构审计 D07）：
    //
    //   `Initialize` 的 Threaded 分支有两条失败路径（超时、setup 失败）会
    //   `m_initialized = false` 之后直接 return。而**渲染线程可能已经把
    //   设备建好了** —— 它的 setup 与主线程的超时是两件事，
    //   只不过主线程先放弃了。于是：
    //
    //       m_initialized == false   而   m_device != nullptr
    //
    //   任何以 `m_initialized` 为判据的收尾都会**整体空转** → D3D12/Vulkan
    //   设备、交换链、深度缓冲**永不销毁**，而且析构体也不警告（它测的
    //   也是 `m_initialized`）。**静默泄漏，没有任何一条日志。**
    //
    //   顺带暴露的是同一个问题有两个不同判据：`SceneContext` 用
    //   `GetDevice() != nullptr`，本类用 `m_initialized` —— 而它们在失败
    //   路径上正好相反。
    //
    // 【为什么"看资源"是对的、"看标志位"是错的】
    // 标志位记录的是**意图**，资源记录的是**事实**。收尾要对事实负责：
    // 设备在就销毁它，不在就跳过。这样无论 `Initialize` 走到哪一步失败，
    // 收尾都是幂等且完整的。
    //
    // 【为什么"线程还在跑"也要处理】
    // 超时路径里主线程已经 `Join()` 过，但 setup 失败路径与"从未走到
    // Start"都不是 —— 而 `~EngineRenderContext` 已知会停线程。
    // 这里显式写出来，是为了让"停线程"成为**本函数的第一件事**这件事
    // 在代码里可见，而不是藏在别处。
    if (!m_initialized && m_device == nullptr)
    {
        return;
    }

    // 【P1d：单状态机】Stopping 覆盖"清理中"；结束后才 Stopped。
    // 允许从 Uninitialized 进入 Stopping：失败初始化留下的资源必须能收。
    TransitionTo(ContextState::Stopping, "Shutdown");

    // 【顺序是有依据的，不是随手排的】
    //
    //   ⓪ 渲染线程**必须最先停**：它拥有设备，所以后面每一步都要在
    //      它退出之后才安全。
    //   ① Renderer::Shutdown：释放网格等渲染层资源，**必须在设备之前**
    //      （DestroyMeshes 需要 Device&）。Threaded 下由渲染线程在退出时
    //      做掉了；`Renderer::Shutdown` 有 `m_shutdown_done` 守卫，
    //      所以这里再调一次是安全的空操作。
    //   ② 尺寸资源、交换链、设备：由外向内。
    StopRenderThread();

    if (m_device != nullptr)
    {
        DestroySizeDependentResources();
        m_renderer.Shutdown();

        // ── 内容侧的 teardown（D08）────────────────────────────────
        //
        // 【只有 Immediate 会走到这里 —— 这不是巧合，是"归属"决定的】
        //
        // 第一次实现把 teardown 只放在这一个汇合点，结果 threaded 模式下
        // 实测打印出：
        //
        //     [scene] content teardown on thread 1 (device owner 2, DIFFERENT)
        //
        // 也就是说**主线程在销毁渲染线程的设备资源**。它之所以没有立刻
        // 出事，正是因为那些 `Destroy` 入口**没有归属守卫** —— 那恰好是
        // D09 记的缺陷：静默绕过。
        //
        // 内容创建跑在渲染线程上（T4），所以销毁也必须跑在渲染线程上 ——
        // 这不是对称的美感，而是同一份约束的两端。Threaded 下由
        // `RenderThreadLoop` 的退出路径调用（那里也调 `Renderer::Shutdown`）。
        //
        // 【`m_teardown_done` 为什么必须存在】因为它有**两个可能**的调用点，
        // 而两者在不同线程上：渲染线程（Threaded，`RenderThreadLoop` 末尾）
        // 与主线程（Immediate，这里）。标志位保证内容只被拆一次 ——
        // 拆两次的后果是第二次作用在已释放的句柄上（句柄已被置无效，
        // 所以是"打印一堆话然后返回"，不是 UAF，但那已经是噪音）。
        if (m_setup_callbacks.teardown != nullptr && !m_teardown_done)
        {
            SetupContext teardown_context;
            teardown_context.device = m_device;
            teardown_context.renderer = &m_renderer;
            teardown_context.swap_chain = m_swap_chain;
            teardown_context.width = m_width;
            teardown_context.height = m_height;
            m_setup_callbacks.teardown(teardown_context, m_setup_callbacks.user);
            m_teardown_done = true;
        }

        m_device->DestroySwapChain(m_swap_chain);
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
    }

    // 【下次 `Initialize` 时要能重新拆】虽然 `Initialize` 现在拒绝重入，
    // 但把"拆过了"这个状态带出 `Shutdown` 会让下一个改动它的人踩坑。
    m_teardown_done = false;

    m_swap_chain = {};
    m_render_thread_id = Daedalus::kInvalidThreadId;
    m_render_thread_ready = false;
    m_initialized = false;
    // 【`m_depth_owned` 也要一起复位】否则下一次（失败的）`Initialize`
    // 会以为深度缓冲还在自己手上。
    m_depth_owned = false;

    TransitionTo(ContextState::Stopped, "Shutdown done");
}

bool EngineRenderContext::Resize(uint32_t width, uint32_t height)
{
    if (!m_initialized)
    {
        return false;
    }

    // 【尺寸为 0 时什么都不做，且这不是错误】
    // 窗口最小化时 framebuffer 尺寸就是 0x0。此时去建 0 尺寸的纹理
    // 或交换链会让后端报错（D3D12 的 "zero extent" 检查就是为此加的），
    // 而用户只是把窗口最小化了。
    if (width == 0 || height == 0)
    {
        return false;
    }
    if (width == m_width && height == m_height)
    {
        return false;
    }

    // 【等 GPU 空下来再重建】
    //
    // 尺寸相关的资源（深度缓冲）此刻可能正被上一帧的 GPU 工作引用。
    // 本项目已知 D3D12 在"渲染之后重建"这条路径上会崩
    // （见 docs/known-issue-d3d12-resize.md），而 WaitIdle 是那条
    // 未解问题在**这一层**能做的最保守的选择。
    //
    // 注意：它不解决那个已知崩溃（那个崩溃在 ResizeBuffers 内部），
    // 只是保证我们自己释放的东西确实没人用了。
    m_device->WaitIdle();

    DestroySizeDependentResources();
    m_device->ResizeSwapChain(m_swap_chain, width, height);

    m_width = width;
    m_height = height;

    if (!CreateSizeDependentResources())
    {
        std::fprintf(stderr,
                     "[render-context] resize to %ux%u failed while recreating the depth buffer\n",
                     width,
                     height);
        return false;
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 帧
// ─────────────────────────────────────────────────────────────────────

void EngineRenderContext::SetFrameCallbacks(const FrameCallbacks& callbacks)
{
    m_callbacks = callbacks;
}

Frame::RenderFence EngineRenderContext::BeginFence() const
{
    // 目标 = "到目前为止提交的帧数"（1 基）。Immediate 下生产即完成，
    // 所以这个 fence 立刻满足 —— 语义与"没有线程"一致。
    const uint64_t submitted = (m_render_mode == RenderMode::Threaded)
                                   ? m_queue.GetPublishedCount()
                                   : m_packet_frame_index;
    return Frame::RenderFence(submitted, submitted);
}

Frame::FrameProgress EngineRenderContext::GetFrameProgress() const
{
    Frame::FrameProgress progress;
    const bool threaded = (m_render_mode == RenderMode::Threaded);
    progress.submitted = threaded ? m_queue.GetPublishedCount() : m_packet_frame_index;
    progress.consumed = threaded ? m_queue.GetConsumedCount() : m_packet_frame_index;
    // `m_rendered_frames` 是原子量：它会被主线程读（fence 查询），
    // 而写发生在渲染线程 —— 原来的普通成员是 S19 那类跨线程数据竞争。
    progress.completed =
        threaded ? m_rendered_frames.load(std::memory_order_acquire) : m_packet_frame_index;
    return progress;
}

bool EngineRenderContext::IsFenceComplete(const Frame::RenderFence& fence) const
{
    if (!fence.IsValid())
    {
        return true;
    }
    return fence.IsComplete(GetFrameProgress());
}

Frame::WaitResult EngineRenderContext::WaitForFence(const Frame::RenderFence& fence,
                                                    uint32_t timeout_ms)
{
    Frame::WaitResult result;
    result.frame_number = fence.FrameNumber();
    result.waited_ms = timeout_ms;

    if (!fence.IsValid())
    {
        result.status = Frame::WaitStatus::Ok;
        return result;
    }

    if (m_render_mode != RenderMode::Threaded)
    {
        // 没有线程：`RenderFrame()` 返回时这一帧已经做完了。
        result.status = Frame::WaitStatus::Ok;
        return result;
    }

    // ① 等"这一帧画完"。等的是 completed，不是 consumed —— 消费者取走
    //    第 N 帧时 `RenderOnce` 可能才刚开头（见 hpp 里的实测记录）。
    {
        std::unique_lock<std::mutex> lock(m_ready_mutex);
        const bool reached =
            m_ready_condition.wait_for(lock,
                                       std::chrono::milliseconds(timeout_ms),
                                       [this, &fence]
                                       {
                                           return m_rendered_frames.load(std::memory_order_acquire) >=
                                                  fence.FrameNumber();
                                       });
        if (!reached)
        {
            m_fence_timeouts.fetch_add(1);
            // 【超时必须能被调用方看到】这是 P1d 的核心改动：以前这里
            // 只打印一行就继续，调用方接着去读一张没画完的图。
            std::fprintf(stderr,
                         "[render-context] WaitForFence(%llu) timed out after %u ms at %llu "
                         "rendered (timeouts=%llu)\n",
                         static_cast<unsigned long long>(fence.FrameNumber()),
                         timeout_ms,
                         static_cast<unsigned long long>(
                             m_rendered_frames.load(std::memory_order_acquire)),
                         static_cast<unsigned long long>(m_fence_timeouts.load()));
            result.status = m_queue.IsStopRequested() ? Frame::WaitStatus::Stopped
                                                      : Frame::WaitStatus::Timeout;
            return result;
        }
    }

    // ② 再等"已发布的包都被消费掉"。为什么两个都要等：上面的等待保证
    //    "那一帧真的被渲染过"，这一个保证队列排空（生产者领先一帧是常态，
    //    只看后者会在生产者还在跑时永远不成立）。
    if (!m_queue.WaitForAllConsumed(timeout_ms))
    {
        m_fence_timeouts.fetch_add(1);
        std::fprintf(stderr,
                     "[render-context] WaitForFence(%llu): the queue did not drain within %u ms "
                     "(published=%llu consumed=%llu, timeouts=%llu)\n",
                     static_cast<unsigned long long>(fence.FrameNumber()),
                     timeout_ms,
                     static_cast<unsigned long long>(m_queue.GetPublishedCount()),
                     static_cast<unsigned long long>(m_queue.GetConsumedCount()),
                     static_cast<unsigned long long>(m_fence_timeouts.load()));
        result.status = m_queue.HasFatalError()
                            ? Frame::WaitStatus::Fatal
                            : (m_queue.IsStopRequested() ? Frame::WaitStatus::Stopped
                                                         : Frame::WaitStatus::Timeout);
        return result;
    }

    if (m_queue.HasFatalError() || m_context_violations.load() != 0)
    {
        result.status = Frame::WaitStatus::Fatal;
        return result;
    }
    if (m_context_state == ContextState::Stopping || m_context_state == ContextState::Stopped)
    {
        result.status = Frame::WaitStatus::Stopped;
        return result;
    }
    result.status = Frame::WaitStatus::Ok;
    return result;
}

Frame::WaitResult EngineRenderContext::WaitForRenderedFrames(uint64_t frame_index,
                                                            uint32_t timeout_ms)
{
    // 兼容包装：等"第 N 帧画完"。
    const Frame::RenderFence fence(frame_index, m_queue.GetPublishedCount());
    return WaitForFence(fence, timeout_ms);
}

uint32_t EngineRenderContext::FramesBehind() const
{
    const Frame::FrameProgress progress = GetFrameProgress();
    if (progress.submitted <= progress.completed)
    {
        return 0;
    }
    const uint64_t behind = progress.submitted - progress.completed;
    return behind > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(behind);
}

uint32_t EngineRenderContext::MaxFramesBehind() const
{
    return m_max_frames_behind.load(std::memory_order_acquire);
}

uint64_t EngineRenderContext::FenceTimeoutCount() const
{
    return m_fence_timeouts.load(std::memory_order_acquire);
}

uint64_t EngineRenderContext::FrameIdentityViolationCount() const
{
    return m_frame_identity_violations.load(std::memory_order_acquire);
}

uint64_t EngineRenderContext::ContextInvariantViolationCount() const
{
    return m_context_violations.load(std::memory_order_acquire);
}

ContextState EngineRenderContext::GetContextState() const
{
    return m_context_state;
}

void EngineRenderContext::SetSetupCallbacks(const SetupCallbacks& callbacks)
{
    m_setup_callbacks = callbacks;
}

void EngineRenderContext::SetResizeCallback(ResizeCallback callback, void* user)
{
    m_resize_callback = callback;
    m_resize_user = user;
}

void EngineRenderContext::SetPassDesc(const PassDesc& pass)
{
    m_pass = pass;
}

void EngineRenderContext::SetRenderMode(RenderMode mode)
{
    if (mode == m_render_mode)
    {
        return;
    }

    // ── 初始化之后**拒绝**切换 ───────────────────────────────────
    //
    // 【为什么拒绝，而不是"等这一帧做完再切"】
    // 因为**设备的归属在启动时就定了**（T1：设备由谁创建就归谁）。
    // `Immediate` 下设备由调用方线程创建，`Threaded` 下由渲染线程创建。
    // 要在运行期换模式，就得换"谁是设备的 owner" —— 那是
    // `RHIReleaseThreadOwnership` 那种**显式交接**，是另一件事，
    // 不该藏在一次 `SetRenderMode` 里。
    //
    // 【为什么必须先拒绝：两个方向都会坏，而且坏法不同】
    //   I -> T：`Initialize` 只在模式为 Threaded 时起线程（本文件 :133），
    //           所以**没有任何消费者**。生产者在发完第一帧后就会等在
    //           "没有待取的包"这个条件上（`BeginProduce` 按设计无超时），
    //           症状是挂起，不是崩溃。
    //   T -> I：渲染线程仍活着，主线程同时走 Immediate 分支 → 两条线程
    //           同时进 `Renderer::BeginFrame/RenderOnce`。Debug 下主线程的
    //           `GetCommandList()` 被归属断言拒绝返回 nullptr（Release 下
    //           断言被裁掉，变成对 Renderer/Device 的数据竞争）。
    //
    // 【为什么这次判据是 `m_initialized` 而不是别的】
    // 启动路径（`--render-mode`）不经过这里 —— 它写的是
    // `desc.render_mode`（:97），在 `Initialize` 内部赋值。所以
    // "`m_initialized == false`"精确地等于"这次设置仍然是启动期设置"，
    // 也就是唯一安全的那一次。
    //
    // 【修法为什么是"拒绝"而不是"实现交接"】
    // 完整交接的形状是明确的：先等渲染线程把在飞的帧做完 → 停掉它 →
    // 把设备所有权交回去 → 反向重建。难点全在交接，不在开关。
    // 那是一步独立的工作，而**当前这个 API 零调用点** —— 也就是说
    // 现在没有人在等它。拒绝是那一步之前唯一诚实的形状：
    // 它把"允许但两条路都坏"换成"明确拒绝"，而后者可以被验证。
    if (m_initialized)
    {
        std::fprintf(stderr,
                     "[render] SetRenderMode REFUSED: render mode is fixed at Initialize time. "
                     "Requested %s -> %s, but this context is already initialized.\n"
                     "         Reason: the device belongs to the thread that created it (T1), and "
                     "that thread differs between the two modes. Switching at runtime would need "
                     "an explicit ownership handover -- see EngineRenderContext::SetRenderMode.\n"
                     "         Pass the mode in RenderContextDesc::render_mode (or use the "
                     "--render-mode startup argument) instead.\n",
                     ToString(m_render_mode),
                     ToString(mode));
        return;
    }

    // 【这一条注释是原样保留的】它记着当时的判断，而那个判断至今成立：
    // 等真要接运行期切换时，这一步该写在"交接"里，而不是写在开关里。
    //
    // 【为什么直接切，而不是"等这一帧做完再切"】
    // 因为 `Immediate` 模式下 `RenderFrame()` 返回时这一帧**已经做完了**。
    // `Threaded` 模式（T3/T5）之后这里要多一步：等渲染线程把在飞的帧
    // 处理完再切 —— 否则一个 packet 会用新模式的归属断言去跑旧模式的
    // 数据。到那时这条要求会写在 `T4` 的 fence 上。
    std::fprintf(
        stderr, "[render] render mode: %s -> %s\n", ToString(m_render_mode), ToString(mode));

    m_render_mode = mode;
}

// ─────────────────────────────────────────────────────────────────────
// 分派器：两种模式的区别**只在这里**
// ─────────────────────────────────────────────────────────────────────
void EngineRenderContext::RenderFrame()
{
    // 【P1d / 单状态机】只有在 Running 时才能画帧。
    // Suspended 是调用方显式暂停的状态（它可能正握着设备独占），
    // 此时生产新帧会让"暂停"的语义失效；Stopping/Stopped 同理。
    if (m_context_state != ContextState::Running)
    {
        m_context_violations.fetch_add(1);
        std::fprintf(stderr,
                     "[render-context] RenderFrame REFUSED: context is %s (violations=%llu)\n",
                     ToString(m_context_state),
                     static_cast<unsigned long long>(m_context_violations.load()));
        std::fflush(stderr);
        return;
    }
    if (!m_initialized)
    {
        return;
    }

    switch (m_render_mode)
    {
        case RenderMode::Immediate:
        {
            // 调用线程直接跑。没有线程、没有队列 —— 这也是"没有线程"的
            // 字面意思：Immediate 模式下**不存在**渲染线程。
            //
            // 【但它仍然走 packet】"单线程"不是"绕过 packet"，而是
            // "packet 就地消费"。这样两种模式下包都是唯一的数据形状，
            // 不存在"单线程能跑、多线程跑不了"的字段。
            //
            // 【为什么用 m_immediate_packet 而不是队列的两块】见
            // engine_render_context.hpp 里那段说明：共用会让判据失去
            // 鉴别力。分开之后，队列里的 bug 只影响 Threaded 侧。
            if (m_immediate_packet == nullptr)
            {
                return;
            }
            BuildPacket(*m_immediate_packet);
            RenderOnce(*m_immediate_packet);
            return;
        }

        case RenderMode::Threaded:
        {
            // 【T5：消费者真的是另一条线程】
            //
            // 主线程只做生产侧两步（写包、发布），`RenderOnce` 由渲染线程
            // 调用 —— 而它调的是**同一个函数**，一字不差。
            //
            // 【`BeginProduce()` 现在可能阻塞】只有两块缓冲，生产者领先
            // 两帧之后必须等消费者还回一块。见 frame_queue.hpp 里
            // `m_slot_credits` 的说明 —— 这条背压在 T3 下永远不触发，
            // 到这里才第一次真的工作。
            BuildPacket(m_queue.BeginProduce());
            m_queue.Publish();
            return;
        }
    }

    // 新增模式时忘了写分支 -> 这里必须能炸，而不是静默什么都不做。
    std::fprintf(stderr, "[render] FATAL: unhandled RenderMode\n");
}

// ─────────────────────────────────────────────────────────────────────
// 生产：把这一帧画什么变成纯数据
// ─────────────────────────────────────────────────────────────────────
void EngineRenderContext::BuildPacket(FramePacket& packet)
{
    // 【重置而不是清空整块】`objects` 是 1024 项的大数组，逐项清零是
    // 每帧几百 KB 的无谓写入。只把"有多少项有效"归零 ——
    // 消费方只看 `object_count` 之内的项。
    packet.object_count = 0;
    packet.overflow_count = 0;
    packet.pass_count = 0;
    packet.pass_overflow_count = 0;

    // 【帧号由生产方推进，不从设备取】
    // `m_device->GetFrameIndex()` 是 frame slot（0..N-1 轮转），
    // 而这个是不回绕的帧序号。两者是不同的东西，混用会让诊断输出
    // 每隔两帧就指回帧 0。设备侧另有一个 m_absolute_frame，但那是
    // 设备的知识 —— 生产方不该为了一个诊断数字去碰设备。
    packet.frame_index = m_packet_frame_index++;

    if (m_callbacks.build_packet != nullptr)
    {
        m_callbacks.build_packet(packet, m_callbacks.user);
    }

    // ── 【P2 / M6a-b：pass 拓扑 = depth prepass + main color】─────────
    //
    // 【为什么是这两个 pass，而不是一个 in-pass 的"先写深度再画颜色"】
    // prepass 的意义是"主通道的每个像素只着色一次、深度只测试不写"。
    // 这要求两个 pass 的**固定功能状态不同**（颜色写关 vs 开、
    // 深度写开 vs 只读），而固定功能状态属于 PSO —— 一个 pass 里只有
    // 一条 PSO，所以它必须是两个 pass。这正是 M6a 用数据结构表达拓扑
    // 的第一个真用例：拓扑变了，但消费侧一行没改。
    //
    // 【load 语义】主通道 **Load** 深度（prepass 刚写好），prepass **Clear**
    // 深度；颜色只在主通道 Clear。这是多 pass 共享附件的两个必写字段。
    {
        bool depth_prepass_added = false;
        if (m_pass.use_depth && !kInjectSkipDepthPrepass)
        {
            FramePass* prepass = packet.AddPass();
            if (prepass != nullptr)
            {
                prepass->kind = FramePassKind::DepthPrepass;
                prepass->first_object = 0;
                prepass->object_count = packet.object_count;
                prepass->use_depth = true;
                prepass->write_color = false;
                prepass->clear_color = false;
                prepass->clear_depth = true;
                prepass->depth_clear = m_pass.clear_depth;
                std::snprintf(prepass->debug_name, sizeof(prepass->debug_name), "DepthPrepass");
                depth_prepass_added = true;
            }
        }

        FramePass* main_pass = packet.AddPass();
        if (main_pass == nullptr)
        {
            std::fprintf(stderr,
                         "[render] FATAL: FramePacket::kMaxFramePasses (%u) exceeded -- a pass "
                         "would be silently dropped. Raise the cap in renderer/frame_packet.hpp.\n",
                         kMaxFramePasses);
        }
        else
        {
            main_pass->kind = FramePassKind::MainColor;
            main_pass->first_object = 0;
            main_pass->object_count = packet.object_count;
            main_pass->use_depth = m_pass.use_depth;
            main_pass->write_color = true;
            main_pass->clear_color = true;
            main_pass->clear_depth = !depth_prepass_added;
            for (uint32_t c = 0; c < 4; ++c)
            {
                main_pass->color[c] = m_pass.clear_color[c];
            }
            main_pass->depth_clear = m_pass.clear_depth;
            std::snprintf(main_pass->debug_name, sizeof(main_pass->debug_name), "MainColor");
        }

        if constexpr (kInjectExtraPass)
        {
            // 注入：一个不写颜色、什么都不清的额外 pass。消费侧的循环会
            // 如实把它当成额外 pass 跑（BeginPass/EndPass 配对），于是
            // `passes` 比期望多 1。**画面不变**，失败只可能来自计数判据。
            FramePass* extra = packet.AddPass();
            if (extra != nullptr)
            {
                *extra = packet.passes[packet.pass_count - 1];
                extra->object_count = 0;
                extra->write_color = false;
                extra->clear_color = false;
                extra->clear_depth = false;
                std::snprintf(extra->debug_name, sizeof(extra->debug_name), "InjectedEmpty");
            }
        }

        if constexpr (kInjectReadOnlyPass)
        {
            // 注入：只读 pass（用深度、但不写任何东西）→ RDG-lite 必须剔除。
            FramePass* read_only = packet.AddPass();
            if (read_only != nullptr)
            {
                *read_only = packet.passes[packet.pass_count - 1];
                read_only->kind = FramePassKind::MainColor;
                read_only->write_color = false;
                read_only->clear_color = false;
                read_only->use_depth = true;
                read_only->clear_depth = false;
                read_only->object_count = packet.object_count;
                std::snprintf(
                    read_only->debug_name, sizeof(read_only->debug_name), "InjectedReadOnly");
            }
        }

        if constexpr (kInjectDeadOutputPass)
        {
            // 注入：写深度、但之后没有任何 pass 读它 → 链式死输出。
            FramePass* dead = packet.AddPass();
            if (dead != nullptr)
            {
                *dead = packet.passes[packet.pass_count - 1];
                dead->kind = FramePassKind::DepthPrepass;
                dead->first_object = 0;
                dead->object_count = 0;
                dead->write_color = false;
                dead->clear_color = false;
                dead->use_depth = true;
                dead->clear_depth = false;
                std::snprintf(
                    dead->debug_name, sizeof(dead->debug_name), "InjectedDeadOutput");
            }
        }
    }

    // 【越界必须响亮】固定容量换来的正是"能报出来"这件事 ——
    // 静默截断会让"少画了几个物体"看起来像场景的问题。
    //
    // 挡住越界写入的是 `FramePacket::AddObject()`；这里负责**把它说出来**。
    // 两件事分开写是刻意的：判界只有一处（包里），而报错只有一处（这里）。
    if (packet.overflow_count != 0)
    {
        std::fprintf(stderr,
                     "[render] FATAL: %u object(s) did not fit in the frame packet "
                     "(FramePacket::kMaxObjects = %u, %u kept). Raise the cap in "
                     "renderer/frame_packet.hpp -- silently dropping draws would look like a scene bug.\n",
                     packet.overflow_count,
                     FramePacket::kMaxObjects,
                     packet.object_count);
    }
    if (packet.pass_overflow_count != 0)
    {
        std::fprintf(stderr,
                     "[render] FATAL: %u pass(es) did not fit in the frame packet "
                     "(FramePacket::kMaxFramePasses = %u, %u kept).\n",
                     packet.pass_overflow_count,
                     kMaxFramePasses,
                     packet.pass_count);
    }
}

void EngineRenderContext::RenderOnce(const FramePacket& packet)
{
    // ── ⓪ 上一帧留下的尺寸请求：在这里生效（D15）──────────────────
    //
    // 【为什么是这个位置，而不是 `after_pass` 里】
    // 试过 `after_pass` —— 那是"消费侧唯一能跑内容代码的地方"，
    // 听起来是对的位置，实测两个后端都以不同方式炸了：
    //
    //     D3D12 ：访问违例（exit 0xC0000005）
    //     Vulkan：回读全零（geometry=0 all_zero=360000）
    //
    // 根因是**时机**：`after_pass` 时这一帧的命令列表**已经录入了旧后备
    // 缓冲的拷贝**，而 `Resize` 会销毁那些后备缓冲、在池里创建新的 ——
    // 刚录的那条拷贝于是指向一块已释放的资源。
    //
    // 正确的位置必须满足两条：**在设备的归属线程上**（`RenderOnce` 满足），
    // 且**不在任何命令列表的生命周期内**。这里两条都满足：
    //   * `RenderOnce` 整个跑在消费线程上 —— Threaded 下就是渲染线程
    //   * 上一帧的命令列表在 `EndFrame` 里已经提交并丢弃，
    //     而这一帧的还没取（下面才 `BeginFrame`）
    //
    // 【为什么"销毁会重建"这件事在这里是前提而不是巧合】
    // 命令列表是**每帧新建**的（见 device 的 `GetCommandList` 契约：
    // 分配器与列表的绑定不跨帧边界）。所以"上一帧录的东西已经不在了"
    // 是一条**结构性**保证，而不是时机凑巧。
    //
    // 【`transplant` 的方向】请求从包来（生产方写的），但要执行的是
    // **内容侧**的代码 —— 而本类不能持有内容的类型。所以走回调：
    // `m_resize_callback` 由内容注册，这里只负责"什么时候"。
    if ((packet.requested_width != 0 || packet.requested_height != 0) &&
        m_resize_callback != nullptr)
    {
        m_resize_callback(packet.requested_width, packet.requested_height, m_resize_user);
    }

    // ── ① 帧开始 ─────────────────────────────────────────────────
    //
    // 【顺序：BeginFrame 必须在前，取后备缓冲在后】
    //
    // 这一条是实测撞出来的：把 GetCurrentBackBuffer 放在 BeginFrame 之前
    // 会让 Vulkan 报 VUID-VkPresentInfoKHR-pImageIndices-01430
    // （image is in VK_IMAGE_LAYOUT_UNDEFINED），而 D3D12 毫无症状。
    // 原因：它在 Vulkan 侧就是 vkAcquireNextImageKHR，必须在
    // "等待上一帧完成"（BeginFrame 内部）之后发生。
    // 详见 renderer.hpp 的 BeginFrame 契约。
    m_renderer.BeginFrame();

    // ── ② 命令列表：拿不到就配对收尾后跳过 ───────────────────────
    //
    // 【为什么判空本来就有意义】
    // `GetCommandList()` 有**四条**返回 nullptr 的路径，而且都是合法的
    // 运行期状态，不是"不该发生"：
    //   D3D12  归属断言拒绝（`d3d12_resources.cpp:410`）
    //          `CreateCommandList` 失败（`:444`）—— 设备丢失 / 资源耗尽
    //          slot 越界（`:422`）
    //   Vulkan 归属断言拒绝，或 `!m_frame_open`（`vulkan_swapchain.cpp:1619`）
    // 原来这里直接对结果 `cmd->Begin()`：Debug 下访问违例，而"设备丢失"
    // 本该有一条能读的诊断。
    //
    // 【教训：判空不能挪到 `BeginFrame()` 之前（我试过，被实测否掉）】
    // 试过把这段提到 `m_renderer.BeginFrame()` 上面 —— **Vulkan 立刻
    // 每一帧都返回 nullptr**：
    //
    //     [RHI][Vulkan] GetCommandList called outside BeginFrame/EndFrame.
    //                   The command pool for this slot may still be in use by the GPU.
    //
    // 也就是说在 Vulkan 上"能拿到命令列表"**本身就是 `BeginFrame` 建立的
    // 状态**（它内部才 `vkBeginCommandBuffer` / 开帧）。所以顺序不能动，
    // 只能在**已经开帧之后**处理拿不到的情况 —— 那就必须配对收尾。
    //
    // 【配对收尾照抄同文件下面 slot 越界那个分支的形状】
    // 它也是"已经开帧、但要放弃这一帧"，做法是 `cmd->End();
    // m_renderer.EndFrame();` 再 return。这里多一层考虑：**cmd 是 nullptr，
    // 所以不能调 `cmd->End()`** —— 命令列表根本不存在，没有什么要结束的。
    // 渲染器那一侧则必须收，否则 `BeginFrame` 会永远配不上 `EndFrame`。
    RHI::CommandList* cmd = m_device->GetCommandList();
    if (cmd == nullptr)
    {
        std::fprintf(stderr,
                     "[render] RenderOnce: GetCommandList() returned null (device lost, or the "
                     "caller is not the render-owner thread). Closing the renderer frame that "
                     "BeginFrame() just opened, and skipping this frame entirely.\n");
        // 拿不到命令列表：这一帧不呈现，但必须配对收尾（结果忽略）。
        (void)m_renderer.EndFrame();
        return;
    }

    cmd->Begin();

    const RHI::TextureHandle back_buffer = m_device->GetCurrentBackBuffer(m_swap_chain);
    const uint32_t frame_slot = m_device->GetFrameIndex();

    // ── 边界检查必须在**任何按 slot 索引之前** ───────────────────
    //
    // 【为什么它从后面提到了这里】R4a 之后，`pass.frame_bind_group` 也要按
    // slot 取，而那是构造 PassDesc 时的事 —— 排在 BeginPass 之后就太晚了。
    // 越界索引是 UB，所以它必须先发生。
    if (frame_slot >= FramePacket::kMaxFrameSlots)
    {
        std::fprintf(stderr,
                     "[render] FATAL: frame slot %u >= FramePacket::kMaxFrameSlots (%u). "
                     "Raise the constant -- indexing below would read past the array.\n",
                     frame_slot,
                     FramePacket::kMaxFrameSlots);
        cmd->End();
        (void)m_renderer.EndFrame();
        return;
    }

    // 把本帧的上下文填好。游戏在 draw 回调里只看这一份 ——
    // 见 FrameContext 的说明（三者必须来自同一次帧开始）。
    m_frame.device = m_device;
    m_frame.renderer = &m_renderer;
    m_frame.command_list = cmd;
    m_frame.swap_chain = m_swap_chain;
    m_frame.back_buffer = back_buffer;
    m_frame.depth_buffer = m_depth_buffer;
    m_frame.frame_slot = frame_slot;

    // ── 【P1d / G2：帧身份单一真源】───────────────────────────────
    //
    // 帧号来自包（生产方推进的单调序号），slot 来自设备（本帧实际用的），
    // 尺寸来自交换链的**实际值** —— 三者在这里一次性写进 FrameContext，
    // 之后本函数的每一处都只读这一份，不再从别处推导。
    m_frame.frame_number = packet.frame_index;
    m_frame.frames_in_flight = m_frames_in_flight;

    const RHI::SwapChainInfo swap_chain_info = m_device->GetSwapChainInfo(m_swap_chain);
    if (swap_chain_info.is_valid)
    {
        // 【为什么要用实际值】Vulkan 的交换链尺寸归 surface 所有：
        // 请求 1024x576 实际可能仍是 640x360（见 `GetSwapChainInfo`）。
        // P1d 之前这里用的是 `m_width/m_height`（请求值），于是
        // `FrameContext.width/height` 在 Vulkan 上是一个假事实。
        m_frame.width = swap_chain_info.width;
        m_frame.height = swap_chain_info.height;
        // 单一真源同步：`GetWidth()/GetHeight()` 也返回实际值。
        m_width = swap_chain_info.width;
        m_height = swap_chain_info.height;
    }
    else
    {
        m_frame.width = m_width;
        m_frame.height = m_height;
    }

    // ── 【G2 的两条不变式：违反必须计数并被探针变成退出码】──────────
    //
    //  ① 帧号与 slot 的一致性：`slot == frame_number % frames_in_flight`。
    //     它是"帧身份唯一"的可检验形式；注入方式是把等式右端故意改错
    //     （`kInjectFrameIdentityViolation`）。
    //  ② 尺寸非零且来自实际交换链（上面的写法保证；这里断言它真的成立）。
    //
    // 【为什么失败不是中止渲染】计数 + 打印让这一帧继续跑完（诊断信息
    // 更完整），由探针读取计数并决定退出码 —— 与不变式违约同一纪律。
    {
        const uint32_t injected_frame_number =
            static_cast<uint32_t>(m_frame.frame_number +
                                  (kInjectFrameIdentityViolation ? 1u : 0u));
        const bool slot_ok =
            m_frames_in_flight != 0 &&
            frame_slot == (injected_frame_number % m_frames_in_flight);
        const bool size_ok = m_frame.width > 0 && m_frame.height > 0;
        if (!slot_ok || !size_ok)
        {
            const uint64_t violations = m_frame_identity_violations.fetch_add(1) + 1;
            std::fprintf(stderr,
                         "[render] FRAME IDENTITY VIOLATED (frame=%llu slot=%u fif=%u w=%u h=%u "
                         "swapchain_valid=%d violations=%llu)%s\n",
                         static_cast<unsigned long long>(m_frame.frame_number),
                         frame_slot,
                         m_frames_in_flight,
                         m_frame.width,
                         m_frame.height,
                         swap_chain_info.is_valid ? 1 : 0,
                         static_cast<unsigned long long>(violations),
                         kInjectFrameIdentityViolation ? " [INJECTED]" : "");
            std::fflush(stderr);
        }
    }

    // 【把生产方的尺寸请求搬进 `FrameContext`】（D15）
    //
    // `FramePacket` 是生产侧的类型，而消费侧的内容代码（`after_pass`
    // 回调）拿到的是 `FrameContext` —— 请求要跨过那道边界，
    // 就必须是 `FrameContext` 的一部分。见那里的字段说明。
    //
    // 【为什么是"搬运"而不是"在这里执行"】执行要调内容的 `Resize`，
    // 而 `EngineRenderContext` 不能持有内容的类型（回调才是那道边界）。
    // 所以这里只搬运，执行由内容在归属线程上做。
    m_frame.requested_width = packet.requested_width;
    m_frame.requested_height = packet.requested_height;

    // ── ② passes：**完全由 packet 驱动** ───────────────────────────
    //
    // 【从这里往下不再看任何场景状态】
    // 这是"包是完整的帧描述"这句话的可检验形式：把这一段单独拿出来看，
    // 它的输入只有 packet 与设备。任何"还要回看 scene 的某个成员"的需求
    // 都会让两种模式再次分叉 —— 因为那种状态在多线程模式下属于另一条线程。
    //
    // 【M6a：循环体对每个 pass 做同样的事】**这一层不再知道"这一帧应该
    // 有几个 pass"** —— 那是 packet 里的数据。当前 `--scene` 填 1 个
    // 主通道，所以像素与签名不变；下一个增量只改生产侧（多填一个
    // depth prepass），消费侧这段一个字都不用改。
    if (packet.pass_count == 0)
    {
        std::fprintf(stderr,
                     "[render] FATAL: FramePacket::pass_count == 0 -- a frame with no passes "
                     "cannot be rendered (producer bug).\n");
    }

    // 每帧数据整个 pass 组只写一次：所有 pass 共用 set 0 的内容。
    //
    // 【为什么这一步必须在这里、而不能在生产方】
    // 因为 frame slot 只有这一刻才知道。生产方要是在生产时就需要它，
    // 生产就被逼回渲染线程，队列白建。见 renderer/frame_packet.hpp 的文件头。
    //
    // 安全性来自 frame slot 的纪律：BeginFrame 已经等过本 slot 上一帧的
    // fence，所以这块缓冲早就不再被 GPU 引用。
    const RHI::BufferHandle frame_cb = packet.frame_constant_buffers[frame_slot];
    if (frame_cb.IsValid())
    {
        RHI::Device::MappedBuffer mapped = m_device->MapBuffer(frame_cb);
        if (mapped.is_valid)
        {
            std::memcpy(mapped.data, &packet.frame, sizeof(packet.frame));
            m_device->UnmapBuffer(frame_cb);
        }
    }

    // ── 【P3 / M7b：链式死输出剔除 —— 先看整帧，再执行】───────────
    //
    // M7a 的剔除发生在 `Renderer::BeginPass`（它只看得到当前 pass）。
    // M7b 需要"后面还有谁读我写的东西"，所以计划必须提前到整帧可见的
    // 位置 —— 这里。判据来自 `RenderGraph::ComputeLiveness`（纯 CPU，
    // 已有 headless contract 检查）：一个 pass 的写入只有两种被需要的
    // 理由 —— ① 被后续 pass 读；② 是帧末外部输出（back buffer 会被
    // present / 回读）。线性执行、无别名，所以一遍扫描就够。
    bool pass_live[kMaxFramePasses] = {};
    {
        RenderGraph::FrameResourceUse uses[kMaxFramePasses * 3];
        uint32_t use_count = 0;
        const auto add_use = [&uses, &use_count](RHI::TextureHandle texture,
                                                 uint32_t pass_index,
                                                 bool write,
                                                 bool external_output)
        {
            if (!texture.IsValid() || use_count >= kMaxFramePasses * 3)
            {
                return;
            }
            RenderGraph::FrameResourceUse& use = uses[use_count++];
            use.texture = texture;
            use.pass_index = pass_index;
            use.write = write;
            use.external_output = external_output;
        };

        for (uint32_t i = 0; i < packet.pass_count && i < kMaxFramePasses; ++i)
        {
            const FramePass& frame_pass = packet.passes[i];
            if (frame_pass.write_color)
            {
                // 颜色写到 back buffer：它在帧末被 present / 回读，是外部输出。
                add_use(back_buffer, i, true, true);
            }
            if (frame_pass.use_depth)
            {
                if (frame_pass.kind == FramePassKind::DepthPrepass)
                {
                    add_use(m_depth_buffer, i, true, false);
                }
                else
                {
                    add_use(m_depth_buffer, i, false, false);
                }
            }
        }

        if (!RenderGraph::ComputeLiveness(uses, use_count, packet.pass_count, pass_live))
        {
            // 计划失败时**不做剔除**：宁可多执行，也不要在参数异常时
            // 静默丢 pass（丢 pass 的表现是画面缺东西，很难归因）。
            for (uint32_t i = 0; i < kMaxFramePasses; ++i)
            {
                pass_live[i] = true;
            }
        }
    }

    uint32_t dead_output_pass_count = 0;
    for (uint32_t i = 0; i < packet.pass_count && i < kMaxFramePasses; ++i)
    {
        if (!pass_live[i])
        {
            ++dead_output_pass_count;
        }
    }
    m_renderer.CountDeadOutputCulled(dead_output_pass_count);

    for (uint32_t pass_index = 0; pass_index < packet.pass_count; ++pass_index)
    {
        if (!pass_live[pass_index])
        {
            continue;  // M7b：链式死输出，整段跳过（不 BeginPass、不提交）
        }

        const FramePass& frame_pass = packet.passes[pass_index];

        Renderer::PassDesc pass;
        pass.depth_only = (frame_pass.kind == FramePassKind::DepthPrepass);
        if (frame_pass.write_color)
        {
            pass.color[0] = back_buffer;
            pass.color_count = 1;
            pass.load_color[0] = frame_pass.clear_color ? RHI::LoadOp::Clear : RHI::LoadOp::Load;
            for (uint32_t c = 0; c < 4; ++c)
            {
                pass.clear_color[0][c] = frame_pass.color[c];
            }
        }
        pass.depth = m_depth_buffer;
        pass.has_depth = frame_pass.use_depth;
        pass.load_depth = frame_pass.clear_depth ? RHI::LoadOp::Clear : RHI::LoadOp::Load;
        pass.clear_depth = frame_pass.depth_clear;
        // set 0（每帧全局）的绑定 —— 按 slot 取，整个 pass 共用一份。
        pass.frame_bind_group = packet.frame_bind_groups[frame_slot];
        pass.debug_name =
            frame_pass.debug_name[0] != '\0' ? frame_pass.debug_name : "FramePass";

        // ── 【P3 / RDG-lite：把资源声明翻译成 pass 的屏障需求】──────
        //
        // 生产侧只声明**语义**（写颜色 / 用深度 / 深度写或读），这里
        // 才把句柄填进去 —— 生产方不碰设备（拿不到 back buffer 句柄）。
        // Renderer 据此自动发屏障，并根据"有没有写声明"剔除死 pass。
        auto add_decl = [&pass](RHI::TextureHandle texture,
                                RHI::ResourceState state,
                                bool write)
        {
            if (!texture.IsValid() || pass.resource_count >= Renderer::PassDesc::kMaxResourceDecls)
            {
                return;
            }
            Renderer::PassDesc::ResourceDecl& decl = pass.resources[pass.resource_count++];
            decl.texture = texture;
            decl.state = state;
            decl.write = write;
        };
        if (frame_pass.write_color)
        {
            add_decl(back_buffer, RHI::ResourceState::RenderTarget, true);
        }
        if (frame_pass.use_depth)
        {
            const bool depth_write = (frame_pass.kind == FramePassKind::DepthPrepass);
            add_decl(m_depth_buffer,
                     depth_write ? RHI::ResourceState::DepthWrite : RHI::ResourceState::DepthRead,
                     depth_write);
        }

        // Present -> RenderTarget 的转换由 Renderer::BeginPass 发出，
        // 这里不再重复 —— 重复会让 Vulkan 拿到两条针对同一张图的屏障。
        m_renderer.BeginPass(pass);

        const uint32_t first = frame_pass.first_object;
        const uint32_t end = first + frame_pass.object_count;
        if (end > packet.object_count)
        {
            std::fprintf(stderr,
                         "[render] FATAL: pass '%s' object range [%u,%u) exceeds the packet's %u "
                         "object(s). The pass is clamped to avoid an out-of-bounds read.\n",
                         pass.debug_name,
                         first,
                         end,
                         packet.object_count);
        }
        const uint32_t clamped_end = end > packet.object_count ? packet.object_count : end;
        for (uint32_t i = first; i < clamped_end; ++i)
        {
            // 每个物体现在是**自描述**的：世界矩阵在它自己身上（走 push
            // constant），句柄都与 slot 无关。所以这里什么都不用解析。
            m_renderer.Submit(packet.objects[i]);
        }

        // 【M6a：EndPass 现在拥有 EndRenderPass】每开一个 pass 必须配对
        // 关闭；让调用方记得调是漏写一次的静默错误来源。回读拷贝在所有
        // pass 结束后才发（pass 内不允许拷贝，Vulkan 硬边界）。
        m_renderer.EndPass();
    }

    if (m_callbacks.after_pass != nullptr)
    {
        m_callbacks.after_pass(m_frame, m_callbacks.user);
    }

    // ── ③ 回到 Present ──────────────────────────────────────────
    cmd->Transition(back_buffer, RHI::ResourceState::RenderTarget, RHI::ResourceState::CopySrc);
    cmd->Transition(back_buffer, RHI::ResourceState::CopySrc, RHI::ResourceState::Present);
    // 【M6a KPI：这两条也是屏障】它们发生在本层之外，但"这一帧发了多少
    // 屏障"是帧的属性 —— 不记进来的话 barrier_count 只覆盖一半。
    m_renderer.CountExternalBarriers(2);

    cmd->End();

    // ── 【P1c / C1：帧结果必须被消费，而不是丢弃】──────────────────
    //
    // 设备丢失/交换链失效此前只在后端内部打印；上层继续跑帧循环，
    // 表现是"画面卡住但进程看起来正常"。现在：
    //   * DeviceLost      → 停渲染线程（继续提交只会刷同一条错误）；
    //   * SwapChainOutOfDate → 报出来；Resize 路径会重建，下一帧继续；
    //   * Suspended/归属拒绝 → 这一帧未呈现，但不算设备故障。
    const RHI::FrameResult frame_result = m_renderer.EndFrame();
    if (frame_result.status == RHI::DeviceStatus::DeviceLost)
    {
        std::fprintf(stderr,
                     "[render] FATAL: device lost while ending frame %llu -- stopping the "
                     "render thread (recreating the device is the only recovery, not implemented).\n",
                     static_cast<unsigned long long>(frame_result.submitted_frame_count));
        m_queue.RequestStop();
    }
    else if (frame_result.status == RHI::DeviceStatus::SwapChainOutOfDate)
    {
        std::fprintf(stderr,
                     "[render] note: swap chain is out of date after frame %llu -- it must be "
                     "rebuilt (ResizeSwapChain); continuing until then.\n",
                     static_cast<unsigned long long>(frame_result.submitted_frame_count));
    }
}

}  // namespace Daedalus::Renderer
