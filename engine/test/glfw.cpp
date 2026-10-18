#include "runtime/engine.hpp"
#include "runtime/function/context/engine_context.hpp"
#include "runtime/function/window/glfw_window.hpp"

// ─────────────────────────────────────────────────────────────────────
// 最小宿主接入示例
//
// 【它现在是什么】一个**样例**，不是验收工具。它证明"宿主 + 游戏内容"
// 这条路能跑起来：开窗、进主循环、按帧率节流、退出。
//
// 【它的验证方式变了，说清楚】这个程序过去（以及现在）都不在
// `run_m2_acceptance.ps1` 的检查范围里 —— 脚本只检查 `rhi_probe`。
// 所以"它能编译并跑起来"是它唯一的保证，而这是**有意的**：
// 真正需要被验证的是渲染路径，那由探针负责。
//
// 【为什么它不接渲染器】
// 因为渲染需要一个设备、一个交换链、一套管线与网格 —— 那些在
// `EngineRenderContext` + 一个场景里。想看不渲染的宿主循环长什么样，
// 看这里；想看渲染怎么接，看 `probe/scene.cpp` 与
// `scene/scene_context.cpp`。两者刻意分开，好让"宿主本身有没有问题"
// 与"渲染有没有问题"能各自定位。
// ─────────────────────────────────────────────────────────────────────
class MinimalContext : public Daedalus::EngineRuntimeContext
{
public:
    void StartSystems() override
    {
        Daedalus::EngineRuntimeContext::StartSystems();

        window_system = std::make_unique<Daedalus::GlfwWindow>();

        Daedalus::WindowCreateInfo info;
        info.width = 1280;
        info.height = 720;
        info.title = "Daedalus - host loop";
        window_system->Initialize(info);
    }

    void ShutdownSystems() override
    {
        window_system->ShutdownSystem();
    }
};

int main(int /*argc*/, char* /*argv*/[])
{
    // 上下文必须活过 Engine —— Engine 不接管它的所有权。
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
