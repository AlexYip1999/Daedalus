#include "runtime/engine.hpp"
#include "runtime/function/window/win32_window.hpp"
#include "runtime/function/context/engine_context.hpp"

class TestContext : public Daedalus::EngineRuntimeContext{
public: 
    virtual void StartSystems() override{
        EngineRuntimeContext::StartSystems();

        window_system = std::make_unique<Daedalus::Win32Window>();

        Daedalus::WindowCreateInfo info;
        window_system->Initialize(info);

    }

    virtual void ShutdownSystems() override
    {
        window_system->ShutdownSystem();
    }

};

int WINAPI wWinMain(
    HINSTANCE hInstance, 
    HINSTANCE hPrevInstance, 
    PWSTR pCmdLine, int nCmdShow
){

    Daedalus::Engine& engine = Daedalus::Engine::GetInstance();

    engine.Initialize();
    engine.StartEngine<TestContext>();

    engine.Run();

    engine.ShutdownEngine();
    engine.Clear();
}