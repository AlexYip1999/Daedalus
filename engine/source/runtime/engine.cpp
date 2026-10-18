#include "runtime/engine.hpp"

#include "runtime/input/input_system.hpp"
#include "runtime/window/glfw_window.hpp"

#include <string>

namespace Daedalus
{
namespace
{
// ── 【P5b 的可证伪注入】───────────────────────────────────────────
// 默认 false。打开后宿主**丢弃 resize 意图**（检测到了但不调用
// `OnResizeIntent`）。后果：窗口改了尺寸，但内容仍按旧尺寸生产/回读。
// 证据：`--scene --scene-resize-width 800 --scene-resize-height 450`
// 的结果行 geometry 仍为 43688（应为 17065）。默认路径不经过这里。
constexpr bool kInjectDropResizeIntent = false;
}  // namespace

Engine::Engine() = default;
Engine::~Engine() = default;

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

    // ── 【P5b / D16 甲：窗口由宿主创建并拥有】────────────────────
    //
    // 旧写法是内容在 `StartSystems()` 里 `make_unique<GlfwWindow>()`，
    // 宿主只检查"内容有没有建"。那是职责倒置：窗口属于平台/宿主，
    // 内容只该拿到 native handle。现在顺序反过来：
    //   宿主建窗口 → 把 handle + **实际尺寸**交给内容 → 内容只建渲染上下文。
    m_window = std::make_unique<GlfwWindow>();
    WindowCreateInfo window_info;
    window_info.width = m_config.window_width;
    window_info.height = m_config.window_height;
    window_info.title = m_config.window_title;
    m_window->Initialize(window_info);

    if (m_window->GetNativeWindowHandle() == nullptr)
    {
        std::fprintf(stderr, "[engine] Initialize: window system failed to create a window\n");
        return false;
    }

    // 实际尺寸（可能是平台给的值，不是请求值）—— 内容必须拿到实际值，
    // 因为交换链/深度/回读缓冲都按它分配。
    const std::array<uint16_t, 2> actual = m_window->GetWindowSize();
    m_last_width = actual[0] != 0 ? actual[0] : m_config.window_width;
    m_last_height = actual[1] != 0 ? actual[1] : m_config.window_height;

    m_input = std::make_unique<Input::InputSystem>();

    m_context->StartSystems(m_window->GetNativeWindowHandle(), m_last_width, m_last_height);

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
    std::fprintf(stderr,
                 "[engine] started: %ux%u, target_fps=%s, live=%s\n",
                 static_cast<unsigned>(m_last_width),
                 static_cast<unsigned>(m_last_height),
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

bool Engine::Tick()
{
    if (!m_initialized)
    {
        std::fprintf(stderr, "[engine] Tick before Initialize\n");
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    const double delta_seconds = std::chrono::duration<double>(now - m_frame_start).count();
    m_frame_start = now;

    m_window->ProcessMessage();

    // ── resize：单一意图通道 ────────────────────────────────────
    //
    // 宿主是唯一问"窗口实际多大"的一层；变化时只调用一次
    // `OnResizeIntent`。内容不再自己问窗口（旧 SceneContext 每帧问一次，
    // 那是第二条通道）。
    // 0x0（最小化时 framebuffer 为 0）不是 resize 请求 —— 忽略它，
    // 否则会把一次无意义的意图传到生产侧。
    {
        const std::array<uint16_t, 2> actual = m_window->GetWindowSize();
        const uint16_t width = actual[0];
        const uint16_t height = actual[1];
        if (width != 0 && height != 0 && (width != m_last_width || height != m_last_height))
        {
            m_last_width = width;
            m_last_height = height;
            ++m_resize_intent_count;
            if constexpr (!kInjectDropResizeIntent)
            {
                m_context->OnResizeIntent(width, height);
            }
        }
    }

    // ── 输入：每帧一份不可变快照 ────────────────────────────────
    //
    // 帧号用宿主自己的 `m_frame_index`：它从 0 开始、每 Tick 一次，
    // 与内容侧的帧号是**同一节奏**但各自记账（内容侧从 0 数自己的
    // 更新次数）。AdvanceFrame 的不变式要求严格 +1，所以这里不允许
    // 重复调用 Tick 之外的推进。
    if (m_input->AdvanceFrame(m_frame_index))
    {
        m_input_snapshot = m_input->Current();
        m_context->OnInputFrame(m_input_snapshot);
    }

    m_context->Update(static_cast<float>(delta_seconds));
    m_context->Render();

    const double throttle_ms = Throttle();
    const auto frame_end = std::chrono::steady_clock::now();
    m_frame_ms = std::chrono::duration<double, std::milli>(frame_end - now).count();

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
        m_window->SetTitle(title);
    }

    return true;
}

bool Engine::ShouldClose() const
{
    if (m_window == nullptr)
    {
        return true;
    }
    return m_window->ShouldClose();
}

void Engine::RequestWindowResize(uint16_t width, uint16_t height)
{
    if (m_window == nullptr)
    {
        return;
    }
    // 【它不是第二条 resize 通道】这里只改窗口的请求尺寸；真正的意图
    // 由下一帧 Tick 的"实际尺寸比较"统一发出 —— 与被用户拖动窗口
    // 完全同一条路。注入/测试因此验证的是生产者的真实路径。
    m_window->SetWindowSize(width, height);
}

const Frame::InputSnapshot& Engine::GetInputSnapshot() const
{
    return m_input_snapshot;
}

bool Engine::Run()
{
    if (!m_initialized)
    {
        std::fprintf(stderr, "[engine] Run before Initialize\n");
        return false;
    }

    while (!ShouldClose())
    {
        if (!Tick())
        {
            return false;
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

    // P5b：窗口归宿主所有，所以由宿主负责销毁。内容在 ShutdownSystems
    // 里不再碰窗口（旧写法里它调 window->ShutdownSystem()）。
    if (m_window != nullptr)
    {
        m_window->ShutdownSystem();
        m_window.reset();
    }
    m_input.reset();

    m_initialized = false;
}

}  // namespace Daedalus
