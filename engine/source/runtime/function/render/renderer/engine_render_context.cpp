#include "runtime/function/render/renderer/engine_render_context.hpp"

#include "runtime/function/render/rhi/command_list.hpp"

#include <cstdio>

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
        std::fprintf(stderr, "[render-context] CreateTexture(depth %ux%u) failed\n", m_width, m_height);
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
        std::fprintf(stderr, "[render-context] Initialize: zero extent (%ux%u)\n",
                     desc.width,
                     desc.height);
        return false;
    }

    m_width = desc.width;
    m_height = desc.height;
    m_frames_in_flight = desc.frames_in_flight;
    m_debug_name = desc.debug_name;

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

    m_initialized = true;
    return true;
}

void EngineRenderContext::Shutdown()
{
    if (!m_initialized)
    {
        return;
    }

    // 【顺序是有依据的，不是随手排的】
    //
    //   ① 清掉回调：它指向游戏侧的 lambda/函数，而游戏可能在
    //      本函数之后立刻销毁自己。
    //   ② Renderer::Shutdown：释放网格等渲染层资源。**必须在设备之前**，
    //      因为 DestroyMeshes 需要 Device&。
    //   ③ 尺寸资源、交换链、设备：由外向内。
    m_renderer.SetPreRecordCallback(nullptr, nullptr);

    if (m_device != nullptr)
    {
        DestroySizeDependentResources();
        m_renderer.Shutdown();
        m_device->DestroySwapChain(m_swap_chain);
        RHI::Device::Destroy(m_device);
        m_device = nullptr;
    }

    m_swap_chain = {};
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

void EngineRenderContext::SetPassDesc(const PassDesc& pass)
{
    m_pass = pass;
}

void EngineRenderContext::RenderFrame()
{
    if (!m_initialized)
    {
        return;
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

    RHI::CommandList* cmd = m_device->GetCommandList();
    cmd->Begin();

    const RHI::TextureHandle back_buffer = m_device->GetCurrentBackBuffer(m_swap_chain);
    const uint32_t frame_slot = m_device->GetFrameIndex();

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

    // ── ② pass ──────────────────────────────────────────────────
    Renderer::PassDesc pass;
    pass.color[0] = back_buffer;
    pass.color_count = 1;
    for (uint32_t c = 0; c < 4; ++c)
    {
        pass.clear_color[0][c] = m_pass.clear_color[c];
    }
    pass.depth = m_depth_buffer;
    pass.has_depth = m_pass.use_depth;
    pass.clear_depth = m_pass.clear_depth;
    pass.debug_name = "EnginePass";

    // Present -> RenderTarget 的转换由 Renderer::BeginPass 发出，
    // 这里不再重复 —— 重复会让 Vulkan 拿到两条针对同一张图的屏障。
    m_renderer.BeginPass(pass);

    if (m_callbacks.draw != nullptr)
    {
        m_callbacks.draw(m_frame, m_callbacks.user);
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
