#include "runtime/engine.hpp"

#include <string>

namespace Daedalus
{

void Engine::SetContext(EngineRuntimeContext* context)
{
    m_context = context;
}

bool Engine::Initialize(const Config& config)
{
    m_config = config;

    // 【第一件事：把输出的缓冲模式定下来】
    //
    // 在**任何诊断输出之前**做，包括下面那两条错误。否则的形态是
    // "配置了缓冲，但配置之前的那几条消息已经进了缓冲区" ——
    // 一个只在出错路径上才出现的半失效状态。
    Log::ConfigureStdio();

    if (m_context == nullptr)
    {
        std::fprintf(stderr, "[engine] Initialize: no context set (call SetContext first)\n");
        return false;
    }

    m_context->StartSystems();

    if (m_context->window_system == nullptr)
    {
        // 宿主循环的前提是窗口系统存在（ShouldClose 与 ProcessMessage 都从它来）。
        // 内容侧忘了建它，这里立刻说清楚，而不是等到 Run() 里解引用空指针。
        std::fprintf(stderr, "[engine] Initialize: StartSystems did not create a window system\n");
        return false;
    }

    m_frame_start = std::chrono::steady_clock::now();
    m_next_frame_time = m_frame_start;
    m_initialized = true;

    // 【为什么把这两件事打出来】
    //
    // 一条诊断输出的价值取决于它能不能被看到，而"能不能被看到"
    // 又取决于缓冲模式 —— 那是个**看不见的设置**。把它打出来，
    // 于是"输出丢了"这类问题时，第一件可以排除的事就是它。
    //
    // 帧率也一样：`target_fps = 0` 是"不限帧"，而那与"限到 60 但
    // 恰好跑满"在观感上完全不同。写出来省一次猜测。
    //
    // 【这里不报窗口尺寸】`WindowSystem::GetWindowSize()` 返回的是
    // 初始化时存下的**请求值**，不是当前实际尺寸（它没有跟踪 resize）。
    // 把它当成"实际尺寸"打出来是一条会误导人的诊断。
    // 真实尺寸由持有渲染上下文的那一层报告 —— 只有它知道。
    std::fprintf(stderr,
                 "[engine] started: target_fps=%s, live=%s\n",
                 m_config.target_fps > 0.0 ? "limited" : "unlimited",
                 Log::DescribeStdio());
    if (m_config.target_fps > 0.0)
    {
        std::fprintf(stderr,
                     "[engine] target_fps = %.1f (frame budget %.2f ms)\n",
                     m_config.target_fps,
                     1000.0 / m_config.target_fps);
    }

    return true;
}

double Engine::Throttle()
{
    if (m_config.target_fps <= 0.0)
    {
        return 0.0;
    }

    const double frame_seconds = 1.0 / m_config.target_fps;
    const auto frame_budget = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(frame_seconds));

    m_next_frame_time += frame_budget;

    const auto now = std::chrono::steady_clock::now();
    if (now < m_next_frame_time)
    {
        const auto wait = m_next_frame_time - now;
        std::this_thread::sleep_for(wait);
        return std::chrono::duration<double, std::milli>(wait).count();
    }

    // 【落后了就把时间点拉回现在，而不是让它一直追】
    //
    // 如果某一帧超时很久（断点、加载、窗口被拖动），`m_next_frame_time`
    // 会累积出一大堆"欠帧"。此时若继续按预算自增，接下来会**连续不睡**
    // 地狂奔若干帧去追赶 —— 表现是短暂的 CPU 拉满。
    //
    // 丢掉欠帧是这里唯一合理的选择：目标是"每秒最多 N 帧"，
    // 不是"平均每秒 N 帧"。
    m_next_frame_time = now;
    return 0.0;
}

bool Engine::Run()
{
    if (!m_initialized)
    {
        std::fprintf(stderr, "[engine] Run before Initialize\n");
        return false;
    }

    WindowSystem* window = m_context->window_system.get();

    while (!window->ShouldClose())
    {
        window->ProcessMessage();

        const auto now = std::chrono::steady_clock::now();
        const double delta_seconds = std::chrono::duration<double>(now - m_frame_start).count();
        m_frame_start = now;

        m_context->Update(static_cast<float>(delta_seconds));
        m_context->Render();

        const double throttle_ms = Throttle();
        const auto frame_end = std::chrono::steady_clock::now();
        m_frame_ms = std::chrono::duration<double, std::milli>(frame_end - now).count();

        // 【不用滑动平均，直接用这一帧】
        // 原来是一个 0.8/0.2 的指数平均。它的作用是让标题栏的数字不抖，
        // 代价是**它滞后** —— 看到 60fps 时可能已经掉到 45 了。
        // 而标题栏每 N 帧才更新一次，抖动已经被那个间隔压住了，
        // 不需要再引入一层会让读数失真的滤波。
        if (m_frame_ms > 0.0)
        {
            m_fps = 1000.0 / m_frame_ms;
        }

        ++m_frame_index;

        if (m_config.show_stats_in_title && m_config.title_update_interval > 0 &&
            (m_frame_index % m_config.title_update_interval) == 0)
        {
            char title[128];
            std::snprintf(title,
                          sizeof(title),
                          "Daedalus  %.1f fps  %.2f ms  (throttle %.2f ms)",
                          m_fps,
                          m_frame_ms,
                          throttle_ms);
            window->SetTitle(title);
        }
    }

    return true;
}

void Engine::Shutdown()
{
    if (!m_initialized)
    {
        return;
    }

    // 【顺序：先内容，后窗口】
    // 内容（游戏/场景）持有渲染器与 RHI 资源，它们必须在**窗口还活着**
    // 的时候释放 —— 交换链依赖窗口句柄，窗口先销毁会让交换链的释放
    // 去碰一个已经失效的原生句柄。
    m_context->ShutdownSystems();

    // 窗口系统由上下文持有（unique_ptr），它的析构发生在 context 销毁时。
    // 宿主不替它决定何时销毁，只保证"内容先收尾"这个顺序。

    m_initialized = false;
}

}  // namespace Daedalus
