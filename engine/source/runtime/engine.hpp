#pragma once
#include "runtime/core/log/log.hpp"
#include "runtime/function/context/engine_context.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

namespace Daedalus
{

// ─────────────────────────────────────────────────────────────────────
// 宿主：拥有帧循环，驱动游戏内容
//
// 【为什么不再是单例】
// 原来的写法是 `Engine::GetInstance()` + `StartEngine<RuntimeContext>()`。
// 单例在这里没有任何理由：一个进程只跑一个引擎循环，但那不等于它需要
// 全局可访问。代价是**测试与并行都做不了**，而收益是零 ——
// main() 里有一个 Engine 对象就够了。
//
// 它也是模板化的 `StartEngine<Context>()` 被换掉的原因：
// 模板把"用哪个 Context"变成了编译期的事，于是 main() 无法在运行时
// 决定（比如按命令行参数选场景）。现在 Context 由调用方构造后交进来。
// ─────────────────────────────────────────────────────────────────────
class Engine
{
public:
    struct Config
    {
        // 目标帧率。<= 0 表示不限帧（跑满）。
        double target_fps{60.0};
        // 窗口标题里是否显示 fps / 帧时间。
        // 【为什么是可关的】自动化运行时不希望每帧改标题 ——
        // SetTitle 会走一遍窗口系统，而它对被测的东西没有帮助。
        bool show_stats_in_title{true};
        // 连续多少帧更新一次标题。每帧更新是没必要的开销，
        // 而且人眼也读不过来。
        uint32_t title_update_interval{30};
    };

    Engine() = default;
    ~Engine() = default;

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // 绑定要驱动的游戏内容。不接管所有权 —— context 必须活过 Run()。
    void SetContext(EngineRuntimeContext* context);

    bool Initialize(const Config& config = {});

    // 跑主循环，直到窗口要求关闭。
    //
    // 【返回值】正常退出返回 true；上下文缺失或窗口系统没建起来返回 false。
    // 不用异常的形态，因为这个项目的验证方式是看退出码与输出。
    bool Run();

    void Shutdown();

    // ── 统计（标题栏与日志共用，避免两处各算一遍）────────────────
    double GetFps() const
    {
        return m_fps;
    }
    double GetFrameMilliseconds() const
    {
        return m_frame_ms;
    }
    uint64_t GetFrameIndex() const
    {
        return m_frame_index;
    }

private:
    // 睡到下一帧的时间点。返回本帧实际等了多久（毫秒），用于统计。
    double Throttle();

    EngineRuntimeContext* m_context{nullptr};
    Config m_config{};

    bool m_initialized{false};

    // 用 steady_clock 而不是 core/timer 里的 Timer：
    // Timer 的 ElapsedTime() 每次调用都去问一次 steady_clock::now()，
    // 于是"这一帧花了多久"这件事要调用两次才能算出来，而那两次之间
    // 还夹着别的工作 —— 量出来的不是它想量的东西。
    // 这里只在帧边界取一次时间。
    std::chrono::steady_clock::time_point m_frame_start{};
    std::chrono::steady_clock::time_point m_next_frame_time{};

    double m_fps{0.0};
    double m_frame_ms{0.0};
    uint64_t m_frame_index{0};
};

}  // namespace Daedalus
