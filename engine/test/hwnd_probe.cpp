// Decisive test: what does GetNativeWindowHandle() actually return?
// Compares the engine's accessor against GLFW's own Win32 accessors.
// ASCII-only source.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "runtime/function/window/glfw_window.hpp"

#include <cstdio>
#include <memory>

int main()
{
    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo info;
    info.width  = 640;
    info.height = 360;
    info.title  = "hwnd probe";
    window->Initialize(info);

    void* engine_handle = window->GetNativeWindowHandle();

    std::printf("=== window handle check ===\n");
    std::printf("engine GetNativeWindowHandle() = %p\n", engine_handle);

#if defined(GLFW_EXPOSE_NATIVE_WIN32)
    std::printf("GLFW_EXPOSE_NATIVE_WIN32   = DEFINED (glfwGetWin32Window path is active)\n");
#else
    std::printf("GLFW_EXPOSE_NATIVE_WIN32   = NOT DEFINED  <-- falling back to GLFWwindow*!\n");
#endif

    if (engine_handle != nullptr)
    {
        const BOOL is_window = IsWindow(static_cast<HWND>(engine_handle));
        std::printf("IsWindow(handle)           = %s\n", is_window ? "TRUE" : "FALSE  <-- not an HWND");

        wchar_t cls[256] = { 0 };
        const int n = GetClassNameW(static_cast<HWND>(engine_handle), cls, 255);
        std::printf("GetClassNameW              = %d chars: %ls\n", n, cls);

        RECT r{};
        if (GetWindowRect(static_cast<HWND>(engine_handle), &r))
        {
            std::printf("GetWindowRect              = (%ld,%ld)-(%ld,%ld)\n",
                        r.left, r.top, r.right, r.bottom);
        }
    }

    window->ShutdownSystem();
    std::printf("=== done ===\n");
    return 0;
}
