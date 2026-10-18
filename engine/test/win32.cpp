#include "runtime/engine.hpp"
#include "runtime/function/context/engine_context.hpp"
#include "runtime/function/window/win32_window.hpp"

#include <cstdio>
#include <windows.h>

namespace
{

// ─────────────────────────────────────────────────────────────────────
// 一个 GUI 程序怎么才能看到自己的日志
//
// 【这个函数存在的原因，以及一次改错】
//
// `Win32Test` 走 GUI 子系统（CMake 的 `WIN32` 标志），而那个子系统下
// 进程**没有控制台** —— `printf` / `fprintf` 没有地方可去。
//
// 我一度的做法是"把 `WIN32` 去掉、把 `wWinMain` 换成 `main`"，
// 于是它变成控制台程序，日志有了地方去。**但那破坏了工具链的识别**：
// Rider（以及任何从 `.sln` 打开工程的 IDE）按目标的 `WIN32_EXECUTABLE`
// 属性挑运行配置，那个属性从 ON 翻成 OFF 会让它原有的配置失效，
// 报「No suitable project found」。
//
// 【正确的做法是分开处理这两件事】
//   * 子系统：保持 GUI —— 它就是一个窗口程序，`WIN32` 是**诚实的描述**，
//     也是 IDE 与链接器共同认识的约定
//   * 日志：GUI 程序可以**自己给自己开一个控制台**，就是下面这几行
//
// 这两件事本来互不相干，把它们绑在一起改是那次失误的根因。
//
// 【为什么总是开，而不是"仅在没有控制台时"】
// `AllocConsole` 在已经有控制台时会失败（返回 FALSE），而那正是我们
// 想要的：从终端启动时控制台已存在，不会多弹一个窗口。
// 所以"总是调用它"本身就是正确的条件判断，不需要额外探测。
// ─────────────────────────────────────────────────────────────────────
void EnsureConsoleForDiagnostics()
{
    if (AllocConsole() == FALSE)
    {
        // 已经有控制台（从终端启动），或者分配失败。
        // 两种情况都不需要做任何事：前者已经能看输出，
        // 后者的症状是"没有日志"，而不是崩溃。
        return;
    }

    // 【这一步不能省】
    //
    // `AllocConsole` 只分配控制台并设置**标准句柄**，它不会重新绑定
    // C 运行库的 `stdin` / `stdout` / `stderr` FILE 流。GUI 子系统下
    // 那三个流在 CRT 初始化时被接到了一个无效句柄上，所以不重新打开的话，
    // `fprintf(stderr, ...)` 依然什么都写不出来 —— 控制台开着一个黑窗口，
    // 里面全空。那个症状比"没有控制台"更让人困惑。
    //
    // 【但必须逐个判断，不能无条件重定向】
    //
    // 我第一版是无条件 `freopen_s` 三个流。那会**抢走父进程的重定向**：
    // 用 `Start-Process -RedirectStandardError` 启动时，stderr 本来接在
    // 管道上、内容可被捕获；无条件重定向到 `CONOUT$` 之后，管道里一个
    // 字节都收不到 —— 实测确实如此（捕获到空文件）。
    //
    // 判据是**标准句柄是否有效**：
    //   有效   -> 父进程给了我们一个去向（管道/文件/终端），尊重它
    //   无效   -> GUI 子系统下的常态，接到新控制台上
    //
    // 这一条与"无条件清空/覆盖调用方的东西"是同一类错误：
    // **不要用一个更差的默认值去覆盖调用方已经设好的值。**
    FILE* dummy = nullptr;
    if (GetStdHandle(STD_OUTPUT_HANDLE) == nullptr ||
        GetStdHandle(STD_OUTPUT_HANDLE) == INVALID_HANDLE_VALUE)
    {
        freopen_s(&dummy, "CONOUT$", "w", stdout);
    }
    if (GetStdHandle(STD_ERROR_HANDLE) == nullptr ||
        GetStdHandle(STD_ERROR_HANDLE) == INVALID_HANDLE_VALUE)
    {
        freopen_s(&dummy, "CONOUT$", "w", stderr);
    }
    if (GetStdHandle(STD_INPUT_HANDLE) == nullptr ||
        GetStdHandle(STD_INPUT_HANDLE) == INVALID_HANDLE_VALUE)
    {
        freopen_s(&dummy, "CONIN$", "r", stdin);
    }

    // 让控制台里的中文正常显示，而不是一片问号。
    SetConsoleOutputCP(CP_UTF8);
}

}  // namespace

// 与 glfwTest 同一个样例，只换窗口系统 —— 见那里的说明。
class MinimalContext : public Daedalus::EngineRuntimeContext
{
public:
    void StartSystems() override
    {
        Daedalus::EngineRuntimeContext::StartSystems();

        window_system = std::make_unique<Daedalus::Win32Window>();

        Daedalus::WindowCreateInfo info;
        info.width = 1280;
        info.height = 720;
        info.title = "Daedalus - host loop (win32)";
        window_system->Initialize(info);
    }

    void ShutdownSystems() override
    {
        window_system->ShutdownSystem();
    }
};

// 【入口点是 wWinMain 而不是 main】
// 它与 CMake 的 `WIN32` 标志配对，两者一起表达"这是个窗口程序"。
// 这个配对带来的"没有控制台"由上面的 AllocConsole 解决 ——
// 而不是靠改子系统去回避。
int WINAPI wWinMain(HINSTANCE /*hInstance*/,
                    HINSTANCE /*hPrevInstance*/,
                    PWSTR /*pCmdLine*/,
                    int /*nCmdShow*/)
{
    // 在引擎初始化之前做：那样引擎与渲染层的所有诊断输出都能被看到。
    EnsureConsoleForDiagnostics();

    MinimalContext context;

    Daedalus::Engine engine;
    engine.SetContext(&context);

    Daedalus::Engine::Config config;
    config.target_fps = 60.0;
    config.show_stats_in_title = true;

    if (!engine.Initialize(config))
    {
        return 1;
    }

    const bool ran = engine.Run();
    engine.Shutdown();

    return ran ? 0 : 1;
}
