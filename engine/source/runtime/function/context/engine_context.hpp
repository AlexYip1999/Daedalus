#pragma once
#include "runtime/function/window/window_system.hpp"

#include <memory>

namespace Daedalus
{

// ─────────────────────────────────────────────────────────────────────
// 游戏侧提供的内容
//
// 【它是什么】宿主（Engine）与游戏之间的接缝。宿主负责设备、交换链、
// 渲染器、帧循环、节流、resize 检测；这个类负责"这一帧的世界是什么"。
//
// 【它为什么只有这几个钩子】
// 因为它只该回答宿主回答不了的问题：初始化什么、每帧更新什么、
// 怎么画、怎么收尾。凡是宿主能自己做的事（开窗、算 delta、节流、
// 检测 resize、清屏、present）都不该出现在这里 —— 否则每个游戏
// 都要重写一遍，而那正是本层要消灭的东西。
//
// 【它为什么不把帧上下文传进来】
// `FrameContext` 是**渲染侧**的类型（见 renderer/engine_render_context.hpp）。
// 让这个基类依赖它，等于让"游戏内容"反过来依赖渲染细节 ——
// 而游戏完全可能是个纯逻辑程序（不画任何东西）。
//
// 需要帧上下文的游戏在自己的子类里持有 `EngineRenderContext`，
// 从那里拿。这样依赖方向是**游戏 → 渲染**，而不是反向。
//
// ─────────────────────────────────────────────────────────────────────
// 【这里原来有一次 never-worked 的 chdir，已删除 —— 值得记下来】
//
// `StartSystems()` 默认实现曾经是：
//     std::filesystem::current_path(ARG_TO_STR(ENGINE_ROOT_DIR), ec);
// 声称"把工作目录设成引擎根目录，好让着色器能被找到"。
//
// 它**从来没有生效过**，两次都是：
//
//   ① 最初写的是相对路径 `"engine/root/function/render"` 一类，
//      依赖的正是它想设置的那个工作目录 —— 循环依赖，永远找不到。
//   ② 改成 `ENGINE_ROOT_DIR` 宏之后打印出的是**字面宏名**：
//        could not set the working directory to the engine root (ENGINE_ROOT_DIR)
//      因为那个宏只在 `engine/test/CMakeLists.txt` 里定义，
//      **DaedalusRuntime 自己根本没有它**。宏未定义时 `ARG_TO_STR`
//      把标识符原样字符串化，于是路径变成 "ENGINE_ROOT_DIR"。
//
// 【为什么直到现在才暴露】旧版走的是 `std::error_code` 重载并**静默忽略**，
// 而且用的是相对路径、失败也无声。是我把它改成宏 + 打印错误之后，
// 那条一直走不到的失败路径才第一次被执行。
//
// 【为什么修法是删掉而不是修好它】
// 因为查下来**没有任何东西依赖它**：`--scene` 与所有探针都用绝对路径
// （CMake 传进来的 `Daedalus_SHADER_OUTPUT_DIR` / `Daedalus_SPIRV_OUTPUT_DIR`）。
// 唯一依赖 cwd 的是 `rhi_clear` 的着色器加载，而那个程序当前的验收
// 并不跑着色器。
//
// 更根本的是：**"资产在哪"是应用的知识，不是引擎的。** 一个游戏完全
// 可能把资产放在用户目录、或者从压缩包里读。引擎替它设工作目录，
// 是在替一个它不该回答的问题作答。
//
// 真需要控制 cwd 的程序，在 main 里自己设 —— 那里它知道自己的资产模型。
// ─────────────────────────────────────────────────────────────────────
class EngineRuntimeContext
{
public:
    virtual ~EngineRuntimeContext() = default;

    // 引擎初始化之后调用一次。默认什么都不做。
    virtual void StartSystems() {}

    // 每帧一次，在渲染之前。delta_time 由宿主按真实时间算好。
    virtual void Update(float /*delta_time*/) {}

    // 每帧一次，在 Update 之后、Present 之前。
    // 需要帧状态（设备、命令列表、渲染器）的游戏从自己持有的
    // EngineRenderContext 取。
    virtual void Render() {}

    // 收尾。宿主会先保证渲染侧已收尾，再调这里。
    virtual void ShutdownSystems() = 0;

    std::unique_ptr<WindowSystem> window_system;
};

}  // namespace Daedalus
