#pragma once

#include "runtime/function/window/window_system.hpp"

#include <memory>
#include <iostream>
#include <filesystem>

// https://gcc.gnu.org/onlinedocs/cpp/Stringizing.html
#define ARG_TO_XSTR(s) #s
#define ARG_TO_STR(s) ARG_TO_XSTR(s)

namespace Daedalus
{
    class EngineRuntimeContext
    {
    public:
        virtual void StartSystems()
        {
            std::filesystem::current_path(ARG_TO_STR(ENGINE_ROOT_DIR));
            std::cout << "engine root folder : " << std::filesystem::current_path() << "\n";
        }

        virtual void ShutdownSystems() = 0;

        std::unique_ptr<WindowSystem> window_system;
        // 渲染管线原来放在这里（std::unique_ptr<RenderPipeline>）。
        // 已移除：渲染层的所有权归属在 M3 之后单独设计 —— 它比「挂在全局上下文上」
        // 需要更多信息（谁拥有 Device、谁拥有 SwapChain、窗口 resize 时谁负责重建）。
        // 现在只有窗口系统属于引擎运行时上下文。
    };

}
