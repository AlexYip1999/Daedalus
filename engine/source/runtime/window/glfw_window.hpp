#pragma once

#include "window_system.hpp"
#include "3rdparty/glfw/include/GLFW/glfw3.h"

// ─────────────────────────────────────────────────────────────────────
// 【必须在 include glfw3native.h 之前定义】
//
// glfw3native.h 只在 GLFW_EXPOSE_NATIVE_WIN32 已定义时才声明
// glfwGetWin32Window。它内部那段 `#if defined(_WIN32) && defined(GLFW_WIN32)`
// 形式的自动判断永远不会成立 —— 因为 GLFW_WIN32 是 **CMake 变量**，
// 不是预处理器宏。
//
// 【踩过的坑】漏了这个定义时，glfwGetWin32Window 不会被声明，
// GlfwWindow::GetNativeWindowHandle() 就会走到 #else 分支，
// 把一个 GLFWwindow* 当成 HWND 交出去。DXGI 收到非法句柄后返回的是
// **E_ACCESSDENIED (0x80070005)**，而不是任何一句"无效 HWND" ——
// 排查成本极高，因为错误信息与真实原因完全脱节。
//
// 验证工具：engine/test/hwnd_probe.cpp 会打印这个宏是否定义、
// 以及 IsWindow(handle) 是否为真。构建后可直接运行。
// ─────────────────────────────────────────────────────────────────────
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#endif

#include "3rdparty/glfw/include/GLFW/glfw3native.h"

namespace Daedalus
{

class GlfwWindow : public WindowSystem
{
public:
    GlfwWindow() = default;
    ~GlfwWindow() = default;

    virtual void Initialize(WindowCreateInfo const& createInfo) override;
    virtual void ShutdownSystem() override;
    virtual void ProcessMessage() override;

    virtual void SetTitle(char const* const text) const override;

    // 实时向 GLFW 要当前 framebuffer 尺寸 —— 见基类里的契约说明。
    // 拖动窗口之后这里立刻反映新尺寸，于是宿主能发现变化。
    virtual std::array<uint16_t, 2> GetWindowSize() const override;

    // 真的去改窗口尺寸（`glfwSetWindowSize`），并同步记账值。
    virtual void SetWindowSize(uint16_t width, uint16_t height) override;

    // 返回 GLFWwindow*（Linux）或 HWND（Windows）。
    // 为什么 Windows 上要往下取一层 HWND 而不是直接把 GLFWwindow* 交出去：
    // DXGI 的 CreateSwapChainForHwnd 只认 HWND。这个转换放在窗口系统里做，
    // RHI 层就不需要知道 GLFW 的存在 —— 这正是 SwapChainDesc::native_window
    // 用 void* 的原因。
    virtual void* GetNativeWindowHandle() const override;

protected:
    GLFWwindow* m_window{nullptr};
};

}
