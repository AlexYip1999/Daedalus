#include "glfw_window.hpp"

namespace Daedalus
{
void GlfwWindow::Initialize(WindowCreateInfo const& createInfo)
{
    WindowSystem::Initialize(createInfo);

    glfwInit();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // 允许缩放：M2 的验收标准里有「拖窗口不崩、交换链正确重建」，
    // 禁掉缩放就没法验证那条了。
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

    // 隐藏窗口：给自动化探针用。
    //
    // 交换链的创建与渲染完全不依赖窗口"可见" —— 只有 Present 的内容
    // 没人能看见而已。所以「创建交换链 → 转状态 → 清屏 → Present」这整条
    // 路径可以在隐藏窗口上跑通，这让它变得**可自动化验证**，
    // 而不需要人去盯着屏幕看。
    //
    // 注意窗口必须真的被创建（GLFW_VISIBLE=FALSE 不等于不创建窗口）：
    // DXGI 需要一个真实的 HWND，CreateSwapChainForHwnd 不接受空句柄。
    if (!createInfo.is_visible)
    {
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    }

    m_window = glfwCreateWindow(m_width, m_height, createInfo.title, nullptr, nullptr);
}

void GlfwWindow::ShutdownSystem()
{
    glfwDestroyWindow(m_window);
    glfwTerminate();
}

void GlfwWindow::ProcessMessage()
{
    glfwPollEvents();
    m_should_close = glfwWindowShouldClose(m_window);
}

void GlfwWindow::SetTitle(char const* const text) const
{
    glfwSetWindowTitle(m_window, text);
}

std::array<uint16_t, 2> GlfwWindow::GetWindowSize() const
{
    // 【问平台，不回答记账值】
    //
    // 原来的基类实现返回 `m_width/m_height`，而它们只在 `Initialize`
    // 里写过一次 —— 于是"窗口被拖大了"这件事**永远不会被发现**，
    // 而 `EngineRenderContext::Resize`（它本来会重建交换链）就没有
    // 任何人调用。Vulkan 侧的症状是画面冻结（acquire 返回
    // OUT_OF_DATE → Present 直接 return），D3D12 侧是旧尺寸的后备缓冲
    // 被拉伸。两者都是**静默**的。（2026-10 架构审计 D15。）
    //
    // 【为什么用 framebuffer size 而不是 window size】
    // 高 DPI 下二者不同：framebuffer 是物理像素，window 是逻辑尺寸。
    // 交换链/深度/回读全都按物理像素分配，所以必须用前者 ——
    // 用逻辑尺寸会让 150% 缩放下所有尺寸相关资源都小一圈。
    int fb_width = 0;
    int fb_height = 0;
    glfwGetFramebufferSize(m_window, &fb_width, &fb_height);

    // 【最小化时是 0x0，而那不是"尺寸变了吗"的答案】
    // 窗口最小化时 framebuffer 尺寸就是 0。把它原样报上去会让宿主
    // 去重建一个 0 尺寸的交换链（后端会拒绝，而且是每帧一次）。
    // 所以退回记账值 —— 那让"最小化"表现为"尺寸没变"，
    // 也就是**不动**，这正是想要的。
    if (fb_width <= 0 || fb_height <= 0)
    {
        return {m_width, m_height};
    }

    // 【夹到 uint16_t 的范围】基类的字段是 uint16_t，而 GLFW 给的是 int。
    // 8K 宽是 7680，远在范围内；但把窄化写成显式的，比让编译器
    // 悄悄截断好 —— 后者在超宽屏上会得到一个回绕的尺寸。
    const auto clamp16 = [](int v) -> uint16_t
    {
        if (v < 0)
        {
            return 0;
        }
        if (v > 0xFFFF)
        {
            return 0xFFFF;
        }
        return static_cast<uint16_t>(v);
    };
    return {clamp16(fb_width), clamp16(fb_height)};
}

void GlfwWindow::SetWindowSize(uint16_t width, uint16_t height)
{
    // 记账值先更新：即使平台拒绝了这次 resize（隐藏窗口上某些
    // 窗口管理器会拒绝），"我认为窗口现在是这个尺寸"也必须跟上，
    // 否则下一次 `GetWindowSize()` 会报告一个我们没打算要的值。
    m_width = width;
    m_height = height;

    if (m_window != nullptr)
    {
        glfwSetWindowSize(m_window, static_cast<int>(width), static_cast<int>(height));
    }
}

void* GlfwWindow::GetNativeWindowHandle() const
{
#if defined(GLFW_EXPOSE_NATIVE_WIN32)
    // 宏在 glfw_window.hpp 里、include glfw3native.h 之前定义。
    // 细节与踩过的坑见那里的长注释。
    return static_cast<void*>(glfwGetWin32Window(m_window));
#else
    // Linux / 其它平台：直接把 GLFWwindow* 交出去，
    // 由对应后端的交换链实现决定怎么用。
    // X11 用 Display*+Window，Wayland 用 wl_display*+wl_surface* ——
    // 都在 glfw3native.h 里另有访问器，M5 加 Vulkan 后端时再接。
    return static_cast<void*>(m_window);
#endif
}

}
