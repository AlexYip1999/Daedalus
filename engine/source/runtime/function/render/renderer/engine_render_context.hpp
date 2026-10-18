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
#include "runtime/function/render/renderer/renderer.hpp"
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/types.hpp"

#include <cstdint>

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
    };

    bool Initialize(const Desc& desc);
    void Shutdown();

    // 窗口尺寸变化时调用。重建交换链与所有与尺寸绑定的资源。
    // 与尺寸无关的资源（网格、着色器）不受影响。
    bool Resize(uint32_t width, uint32_t height);

    // ── 帧 ───────────────────────────────────────────────────────
    //
    // 【这两个回调的形状是有意的复刻】
    // `DrawCallback` 在 pass 打开之后被调用 —— 调用方往里 Submit 物体。
    // `AfterPassCallback` 在 pass 结束、Present 之前被调用 —— 回读、
    // 调试绘制这类**不能出现在 pass 内**的操作放这里。
    //
    // 这正是 `--scene` 现在的形状，所以把它搬过来时行为不变。
    using DrawCallback = void (*)(const FrameContext& frame, void* user);
    using AfterPassCallback = void (*)(const FrameContext& frame, void* user);

    struct FrameCallbacks
    {
        DrawCallback draw{nullptr};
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
    void RenderFrame();

    // ── 访问 ─────────────────────────────────────────────────────
    RHI::Device* GetDevice() const
    {
        return m_device;
    }
    Renderer* GetRenderer()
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
    PassDesc m_pass{};
    FrameContext m_frame{};

    uint32_t m_width{0};
    uint32_t m_height{0};
    uint32_t m_frames_in_flight{2};
    const char* m_debug_name{nullptr};

    bool m_initialized{false};
    bool m_depth_owned{false};
};

}  // namespace Daedalus::Renderer
