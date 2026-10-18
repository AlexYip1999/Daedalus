#pragma once

#include <cstdint>
#include <vector>
#include <array>
#include <functional>

namespace Daedalus{

    struct WindowCreateInfo{
        uint16_t    width  { 1280 };
        uint16_t    height { 720 };
        const char* title  { "Daedalus" };
        bool        is_fullscreen { false };
        // 窗口是否可见。设成 false 用于自动化探针 ——
        // 窗口仍然会被真实创建（DXGI 需要一个真实的 HWND），
        // 只是不显示出来。交换链的创建与渲染都不依赖窗口可见性。
        bool        is_visible    { true };
    };
    
    class WindowSystem{
    public:
        WindowSystem()  = default;
        ~WindowSystem() = default;

        virtual void Initialize(WindowCreateInfo const& createInfo){
            m_width  = createInfo.width;
            m_height = createInfo.height;
            m_is_fullscreen = createInfo.is_fullscreen;
        }

        virtual void ShutdownSystem() = 0; 
        virtual void ProcessMessage() = 0;

        virtual bool ShouldClose() const{ return m_should_close; };

        virtual std::array<uint16_t, 2> GetWindowSize() const{ return { m_width, m_height }; }
 
        virtual void SetTitle(char const* const) const = 0;

        // 原生窗口句柄：Windows 上是 HWND，Linux/GLFW 上是 GLFWwindow*。
        // 用 void* 是为了让 RHI 的 SwapChainDesc 能接收它而不引入平台头文件 ——
        // 这是「后端类型零泄漏」规则在窗口系统这一侧的对应约束。
        virtual void* GetNativeWindowHandle() const = 0;

    protected:
        uint16_t m_width   { 0 };
        uint16_t m_height  { 0 };

        bool m_should_close  { false };
        bool m_is_fullscreen { false };

    };
}
