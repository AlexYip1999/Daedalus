#include "runtime/engine.hpp"
#include "runtime/function/window/glfw_window.hpp"
#include "runtime/function/context/engine_context.hpp"

class TestContext : public Daedalus::EngineRuntimeContext
{
public:
    virtual void StartSystems() override
    {
        EngineRuntimeContext::StartSystems();

        window_system = std::make_unique<Daedalus::GlfwWindow>();

        Daedalus::WindowCreateInfo info;
        window_system->Initialize(info);

        // 原来是这里构造 RenderPipeline("shader/glsl/simple_shader.vert.spv", ...)。
        // 渲染层已按 rendering-pipeline-design.md 重构，旧管线被删除；
        // 新管线的接入点在 M3（出三角形）之后确定。
    }

    virtual void ShutdownSystems() override
    {
        window_system->ShutdownSystem();
    }

};

int main(int argc, char* argv[])
{
    Daedalus::Engine& engine = Daedalus::Engine::GetInstance();

    engine.Initialize();
    engine.StartEngine<TestContext>();

    engine.Run();

    engine.ShutdownEngine();
    engine.Clear();
}