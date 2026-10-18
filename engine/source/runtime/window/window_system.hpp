#pragma once

#include <cstdint>
#include <vector>
#include <array>
#include <functional>

namespace Daedalus
{

struct WindowCreateInfo
{
    uint16_t width{1280};
    uint16_t height{720};
    const char* title{"Daedalus"};
    bool is_fullscreen{false};
    // 窗口是否可见。设成 false 用于自动化探针 ——
    // 窗口仍然会被真实创建（DXGI 需要一个真实的 HWND），
    // 只是不显示出来。交换链的创建与渲染都不依赖窗口可见性。
    bool is_visible{true};
};

class WindowSystem
{
public:
    WindowSystem() = default;
    ~WindowSystem() = default;

    virtual void Initialize(WindowCreateInfo const& createInfo)
    {
        m_width = createInfo.width;
        m_height = createInfo.height;
        m_is_fullscreen = createInfo.is_fullscreen;
    }

    virtual void ShutdownSystem() = 0;
    virtual void ProcessMessage() = 0;

    virtual bool ShouldClose() const
    {
        return m_should_close;
    };

    // 【实时查询，不是"记住的值"】
    //
    // 这个方法原来返回 `m_width/m_height`，而它们**只在 `Initialize` 里
    // 被写一次** —— 于是窗口被拖动放大之后，这里仍然报告初始化时的请求值。
    // （2026-10 架构审计 D15：`EngineRenderContext::Resize` 全仓库
    //   零调用者，一半的原因就是这个"永远不变"的尺寸。）
    //
    // 契约：**返回这个窗口当前的、真实的尺寸**。采样窗口是每帧一次，
    // 所以实现里去问平台（GLFW 的 framebuffer size）是完全可接受的 ——
    // 那正是"实时"的字面意思。
    //
    // 【为什么是 framebuffer size，不是 window size】
    // 在高 DPI 下两者不同（framebuffer 是物理像素，window 是逻辑尺寸），
    // 而交换链、深度缓冲、回读缓冲全都按**物理像素**分配。用逻辑尺寸
    // 会让 150% 缩放下所有尺寸相关资源都小一圈。
    virtual std::array<uint16_t, 2> GetWindowSize() const
    {
        return {m_width, m_height};
    }

    // 主动改窗口尺寸。**测试与"按比例缩小"这类需求用**。
    //
    // 默认实现只改记账值 —— 那对无真实窗口的实现（探针替身）是对的，
    // 而且它让"尺寸变化"这条链**可以脱离操作系统的窗口管理器来验证**：
    // 只要 `GetWindowSize()` 报告的变了，宿主就该重建交换链。
    virtual void SetWindowSize(uint16_t, uint16_t) {}

    virtual void SetTitle(char const* const) const = 0;

    // 原生窗口句柄：Windows 上是 HWND，Linux/GLFW 上是 GLFWwindow*。
    // 用 void* 是为了让 RHI 的 SwapChainDesc 能接收它而不引入平台头文件 ——
    // 这是「后端类型零泄漏」规则在窗口系统这一侧的对应约束。
    virtual void* GetNativeWindowHandle() const = 0;

protected:
    uint16_t m_width{0};
    uint16_t m_height{0};

    bool m_should_close{false};
    bool m_is_fullscreen{false};
};
}
