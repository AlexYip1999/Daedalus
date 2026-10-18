#include "runtime/render/renderer/engine_render_context.hpp"

#include "runtime/render/rhi/command_list.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::Renderer
{

EngineRenderContext::~EngineRenderContext()
{
    // 【析构不是收尾的地方，但也不能静默】
    // 与 Renderer 的约定一致：不说"我替你收好了"，而是把"你忘了"说出来。
    // 因为设备可能在 Shutdown 之前就已经被销毁，那时去 Destroy 是在
    // 解引用悬垂指针 —— 比泄漏更糟。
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
    // 两块包缓冲，**在堆上**。见 frame_packet.hpp 的文件头：
    // 一个包约 336 KB，而 `EngineRenderContext` 会被放在栈上
    // （`SceneContext` 就是栈上的局部变量）—— 内联进去会把栈打爆，
    // 而且是在运行期、在别人的机器上。
    //
    // 【把大小打印出来】它是一份文档会引用的数字，也是"容量是不是
    // 悄悄变大了"的第一手证据。这类数字不打印出来，就只能靠人去算。
    std::fprintf(stderr,
                 "[render] frame packet: %zu bytes each, x3 (immediate + queue x2) = %zu bytes\n",
                 FramePacketQueue::PacketBytes(),
                 FramePacketQueue::PacketBytes() * 3);

    m_immediate_packet = std::make_unique<FramePacket>();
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
        m_initialized = true;  // 线程体里会检查它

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
            m_initialized = false;
            return false;
        }

        // 超时是必须的：线程里任何一处失败都会让它不报告就绪，
        // 而没有超时的等待会把失败变成一次挂起。
        if (!WaitForRenderThreadReady())
        {
            std::fprintf(stderr,
                         "[render-context] the render thread never became ready (see its log "
                         "above for the reason)\n");
            m_queue.RequestStop();
            m_render_thread.Join();
            m_initialized = false;
            return false;
        }

        if (!m_render_thread_ok)
        {
            // 【这句话不能写成 "FAILED to start"】线程**确实起来了**，
            // 失败的是它的 setup。第一版两句用了同一段文案，
            // 于是"起来了但建失败"被读成"没起来" —— 要查的地方完全不同。
            std::fprintf(stderr,
                         "[render-context] the render thread started but its setup FAILED\n");
            m_render_thread.Join();
            m_initialized = false;
            return false;
        }

        std::fprintf(
            stderr, "[render-context] up: device owned by render thread %u\n", m_render_thread_id);

        return true;
    }

    // Immediate：全部在主线程上，一行线程都不起。
    if (!CreateDeviceAndSwapChain(desc) || !CreateRendererAndContent(desc))
    {
        return false;
    }

    m_initialized = true;
    return true;
}

bool EngineRenderContext::CreateDeviceAndSwapChain(const Desc& desc)
{
    RHI::DeviceDesc device_desc;
    device_desc.api = desc.api;
    device_desc.frames_in_flight = desc.frames_in_flight;
    device_desc.debug_name = desc.debug_name;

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
            ++m_rendered_frames;
        }
        m_ready_condition.notify_all();
    };

    while (!m_queue.IsStopRequested())
    {
        // 【等"下一帧 或 退出"，不是自旋】见
        // `FramePacketQueue::WaitForPacketOrStop` 的说明：只阻塞等帧会
        // 在关停时死锁，只自旋会烧 CPU。同一个条件变量同时覆盖两件事。
        const FramePacket* packet = m_queue.WaitForPacketOrStop();
        if (packet == nullptr)
        {
            continue;
        }
        RenderOnce(*packet);
        note_rendered();
    }

    // ⑤ 退出前把已发布但还没消费的帧跑完。
    //
    // 【为什么不能直接退】否则最后一帧会被丢掉，而回读在主线程 ——
    // 它会读到一张**没画完的图**。那看起来像渲染 bug，不像关停 bug。
    while (const FramePacket* packet = m_queue.TryConsume())
    {
        RenderOnce(*packet);
        note_rendered();
    }

    // ⑥ 把槽位信用还给生产者。
    // 主线程此刻可能正阻塞在 `BeginProduce()` 里等它。
    m_queue.ReturnAllCredits();

    // ⑦ 设备是本线程的，所以渲染层资源也由本线程释放。
    m_renderer.Shutdown();

    std::fprintf(stderr, "[render-thread] down\n");
}

void EngineRenderContext::StopRenderThread()
{
    if (!m_render_thread.IsRunning())
    {
        return;
    }
    // 顺序不能反：先让**生产侧**不再等待，再要求消费侧退出。
    // 只 `RequestStop()` 不够 —— 它唤醒的是等在消费侧的线程，
    // 而主线程可能正等在 `BeginProduce()` 的信用上。
    m_queue.ReturnAllCredits();
    m_queue.RequestStop();
    m_render_thread.Join();
}

void EngineRenderContext::Shutdown()
{
    if (!m_initialized)
    {
        return;
    }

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
        m_device->DestroySwapChain(m_swap_chain);
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
    }

    m_swap_chain = {};
    m_render_thread_id = Daedalus::kInvalidThreadId;
    m_render_thread_ready = false;
    m_initialized = false;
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

void EngineRenderContext::WaitForRenderedFrames(uint64_t frame_index, uint32_t timeout_ms)
{
    if (m_render_mode != RenderMode::Threaded)
    {
        // 没有线程 —— `RenderFrame()` 返回时这一帧已经做完了。
        return;
    }

    std::unique_lock<std::mutex> lock(m_ready_mutex);
    const bool reached = m_ready_condition.wait_for(lock,
                                                    std::chrono::milliseconds(timeout_ms),
                                                    [this, frame_index]
                                                    {
                                                        return m_rendered_frames >= frame_index;
                                                    });
    if (!reached)
    {
        // 【超时要说出来，不能静默继续】静默继续会让调用方读到一张
        // 没画完的图，而那看起来像渲染 bug，不像同步 bug。
        std::fprintf(stderr,
                     "[render-context] WaitForRenderedFrames(%llu) timed out at %llu rendered\n",
                     static_cast<unsigned long long>(frame_index),
                     static_cast<unsigned long long>(m_rendered_frames));
    }
}

void EngineRenderContext::SetSetupCallbacks(const SetupCallbacks& callbacks)
{
    m_setup_callbacks = callbacks;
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

    // 【为什么直接切，而不是"等这一帧做完再切"】
    // 因为 `Immediate` 模式下 `RenderFrame()` 返回时这一帧**已经做完了**。
    // `Threaded` 模式（T3/T5）之后这里要多一步：等渲染线程把在飞的帧
    // 处理完再切 —— 否则一个 packet 会用新模式的归属断言去跑旧模式的
    // 数据。到那时这条要求会写在 `T4` 的 fence 上。
    //
    // 【现在就把这个判断写下来，是因为它是一条**未来才会成立**的约束】
    // 而不是"以后再说"。留着不写，T5 的实现者不会知道这里有个坑。
    std::fprintf(
        stderr, "[render] render mode: %s -> %s\n", ToString(m_render_mode), ToString(mode));

    m_render_mode = mode;
}

// ─────────────────────────────────────────────────────────────────────
// 分派器：两种模式的区别**只在这里**
// ─────────────────────────────────────────────────────────────────────
void EngineRenderContext::RenderFrame()
{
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
            // 两帧之后必须等消费者还回一块。见 frame_packet.hpp 里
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

    // pass 描述在包里，因为"这一帧怎么画"也是帧内容的一部分。
    for (uint32_t c = 0; c < 4; ++c)
    {
        packet.clear_color[c] = m_pass.clear_color[c];
    }
    packet.clear_depth = m_pass.clear_depth;
    packet.use_depth = m_pass.use_depth;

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
                     "frame_packet.hpp -- silently dropping draws would look like a scene bug.\n",
                     packet.overflow_count,
                     FramePacket::kMaxObjects,
                     packet.object_count);
    }
}

void EngineRenderContext::RenderOnce(const FramePacket& packet)
{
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

    RHI::CommandList* cmd = m_device->GetCommandList();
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
        m_renderer.EndFrame();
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
    m_frame.width = m_width;
    m_frame.height = m_height;

    // ── ② pass：**完全由 packet 驱动** ───────────────────────────
    //
    // 【从这里往下不再看任何场景状态】
    // 这是"包是完整的帧描述"这句话的可检验形式：把这一段单独拿出来看，
    // 它的输入只有 packet 与设备。任何"还要回看 scene 的某个成员"的需求
    // 都会让两种模式再次分叉 —— 因为那种状态在多线程模式下属于另一条线程。
    Renderer::PassDesc pass;
    pass.color[0] = back_buffer;
    pass.color_count = 1;
    for (uint32_t c = 0; c < 4; ++c)
    {
        pass.clear_color[0][c] = packet.clear_color[c];
    }
    pass.depth = m_depth_buffer;
    pass.has_depth = packet.use_depth;
    pass.clear_depth = packet.clear_depth;
    // set 0（每帧全局）的绑定 —— 现在按 slot 取，整个 pass 共用一份。
    pass.frame_bind_group = packet.frame_bind_groups[frame_slot];
    pass.debug_name = "EnginePass";

    // Present -> RenderTarget 的转换由 Renderer::BeginPass 发出，
    // 这里不再重复 —— 重复会让 Vulkan 拿到两条针对同一张图的屏障。
    m_renderer.BeginPass(pass);

    // ── ② 每帧数据：**整个 pass 只写一次** ───────────────────────
    //
    // 【为什么这一步必须在这里、而不能在生产方】
    // 因为 frame slot 只有这一刻才知道。生产方要是在生产时就需要它，
    // 生产就被逼回渲染线程，队列白建。见 frame_packet.hpp 的文件头。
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

    for (uint32_t i = 0; i < packet.object_count; ++i)
    {
        // 每个物体现在是**自描述**的：世界矩阵在它自己身上（走 push
        // constant），句柄都与 slot 无关。所以这里什么都不用解析。
        m_renderer.Submit(packet.objects[i]);
    }

    m_renderer.EndPass();

    // 【pass 的结束必须显式发，而且必须在这里】
    // 因为下面的 after_pass 回调要发回读拷贝，而拷贝命令
    // **不能出现在 pass 内** —— 这是 Vulkan 的硬边界。
    cmd->EndRenderPass();

    if (m_callbacks.after_pass != nullptr)
    {
        m_callbacks.after_pass(m_frame, m_callbacks.user);
    }

    // ── ③ 回到 Present ──────────────────────────────────────────
    cmd->Transition(back_buffer, RHI::ResourceState::RenderTarget, RHI::ResourceState::CopySrc);
    cmd->Transition(back_buffer, RHI::ResourceState::CopySrc, RHI::ResourceState::Present);

    cmd->End();
    m_renderer.EndFrame();
}

}  // namespace Daedalus::Renderer
