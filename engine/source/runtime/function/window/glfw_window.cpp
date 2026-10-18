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
