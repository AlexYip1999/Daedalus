#include "runtime/input/input_system.hpp"

namespace Daedalus::Input
{
namespace
{
// ── 【P5a 的可证伪注入】───────────────────────────────────────────
// 默认关闭。两条各自对应一条不变式；打开后 `--input-probe` 必须红，
// 恢复后必须绿。与仓库其它注入同一纪律：编译期常量、不做环境变量门控。
//
// kInjectStaleSnapshot：快照的 frame_index 不前进（模拟"读到了上一帧的
// 快照"）→ I1 的 "snapshot.frame_index == 请求帧号" 判据必红。
constexpr bool kInjectStaleSnapshot = false;
// kInjectFocusLostKeepsKeys：失焦时不清 held（真实回归：Alt-Tab 回来
// 角色还在走）→ I4 判据必红。
constexpr bool kInjectFocusLostKeepsKeys = false;
}  // namespace

void InputSystem::PushEvent(const Event& event)
{
    const std::lock_guard<std::mutex> lock(m_event_mutex);
    if (m_event_count >= kMaxQueuedEvents)
    {
        // 丢最旧：窗口回调不能阻塞，否则延迟会传播到整个 OS 消息泵。
        m_event_head = (m_event_head + 1) % kMaxQueuedEvents;
        --m_event_count;
        ++m_dropped_event_count;
    }
    const uint32_t tail = (m_event_head + m_event_count) % kMaxQueuedEvents;
    m_events[tail] = event;
    ++m_event_count;
}

void InputSystem::DrainEvents(Frame::InputSnapshot& next, bool& mouse_moved)
{
    const std::lock_guard<std::mutex> lock(m_event_mutex);
    while (m_event_count > 0)
    {
        const Event event = m_events[m_event_head];
        m_event_head = (m_event_head + 1) % kMaxQueuedEvents;
        --m_event_count;

        switch (event.type)
        {
            case Event::Type::KeyDown:
            {
                const uint32_t key = static_cast<uint32_t>(event.key);
                if (key >= Frame::InputSnapshot::kKeyCount)
                {
                    break;
                }
                if (!m_held_keys[key])
                {
                    m_held_keys[key] = true;
                    next.pressed[key] = true;
                }
                break;
            }
            case Event::Type::KeyUp:
            {
                const uint32_t key = static_cast<uint32_t>(event.key);
                if (key >= Frame::InputSnapshot::kKeyCount)
                {
                    break;
                }
                if (m_held_keys[key])
                {
                    m_held_keys[key] = false;
                    next.released[key] = true;
                }
                break;
            }
            case Event::Type::MouseButtonDown:
            {
                const uint32_t button = static_cast<uint32_t>(event.button);
                if (button >= Frame::InputSnapshot::kButtonCount)
                {
                    break;
                }
                if (!m_held_buttons[button])
                {
                    m_held_buttons[button] = true;
                    next.button_pressed[button] = true;
                }
                break;
            }
            case Event::Type::MouseButtonUp:
            {
                const uint32_t button = static_cast<uint32_t>(event.button);
                if (button >= Frame::InputSnapshot::kButtonCount)
                {
                    break;
                }
                if (m_held_buttons[button])
                {
                    m_held_buttons[button] = false;
                    next.button_released[button] = true;
                }
                break;
            }
            case Event::Type::MouseMove:
                next.mouse_x = event.x;
                next.mouse_y = event.y;
                mouse_moved = true;
                break;
            case Event::Type::MouseWheel:
                next.wheel_delta += event.wheel;
                break;
            case Event::Type::FocusLost:
                m_focused = false;
                ++m_focus_lost_count;
                next.focus_lost = true;
                if (!kInjectFocusLostKeepsKeys)
                {
                    // 【失焦清 held，但不合成 released】合成 released 会让
                    // "松开触发跳跃"这类逻辑在 Alt-Tab 时误触发 —— 那不是
                    // 玩家的输入。清空 down 即可，边沿留给玩家回来后的新输入。
                    for (uint32_t k = 0; k < Frame::InputSnapshot::kKeyCount; ++k)
                    {
                        m_held_keys[k] = false;
                    }
                    for (uint32_t b = 0; b < Frame::InputSnapshot::kButtonCount; ++b)
                    {
                        m_held_buttons[b] = false;
                    }
                }
                break;
            case Event::Type::FocusGained:
                m_focused = true;
                break;
            case Event::Type::Count:
                break;
        }
    }
}

bool InputSystem::AdvanceFrame(uint64_t frame_index)
{
    if (m_has_snapshot && frame_index != m_snapshot.frame_index + 1)
    {
        // I1：静默接受过期帧号会让"这一帧读到上一帧输入"变成无感 bug。
        ++m_rejected_advance_count;
        return false;
    }

    Frame::InputSnapshot next;
    next.frame_index = frame_index;
    next.mouse_x = m_mouse_x;
    next.mouse_y = m_mouse_y;

    bool mouse_moved = false;
    DrainEvents(next, mouse_moved);

    // down[] 由最终的物理状态投影 —— 同一帧内按下又松开时
    // down=false，但 pressed/released 都为 true（I2 的边沿语义）。
    for (uint32_t key = 0; key < Frame::InputSnapshot::kKeyCount; ++key)
    {
        next.down[key] = m_held_keys[key];
    }
    for (uint32_t button = 0; button < Frame::InputSnapshot::kButtonCount; ++button)
    {
        next.button_down[button] = m_held_buttons[button];
    }

    // I5：位移在帧边界结算一次；没有移动就是 0（不是"沿用上次"）。
    if (mouse_moved)
    {
        next.mouse_dx = next.mouse_x - m_mouse_x;
        next.mouse_dy = next.mouse_y - m_mouse_y;
    }
    m_mouse_x = next.mouse_x;
    m_mouse_y = next.mouse_y;

    if (kInjectStaleSnapshot && m_has_snapshot)
    {
        next.frame_index = m_snapshot.frame_index;  // 注入：快照不前进
    }

    m_snapshot = next;
    m_has_snapshot = true;
    ++m_snapshot_count;
    return true;
}

}  // namespace Daedalus::Input
