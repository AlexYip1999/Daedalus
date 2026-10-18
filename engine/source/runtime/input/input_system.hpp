#pragma once
//
// input/input_system.hpp —— 把 OS 事件变成**每帧一份不可变快照**（P5 / D16 甲）
//
// 【职责边界】它只做状态机：PushEvent(OS 事件) → AdvanceFrame(帧号) →
// InputSnapshot。它不创建窗口、不 include GLFW/Win32、不做游戏逻辑。
// OS 事件的来源（窗口回调）由宿主在 P5b 接上；本文件因此可以 headless 测。
//
// 【线程模型（写在这里，因为它是接口的一部分）】
//   * PushEvent：OS 线程调用（窗口回调里），可任意时刻；
//   * AdvanceFrame / Current：帧线程调用，每帧一次；
//   * 事件队列有锁；快照只由帧线程读写，因此 Current() 无锁。
// 如果将来改成"输入在线程 A 消费、游戏在线程 B 读"，必须重新审这一条 ——
// 现在不允许跨线程读 Current()。
//
// 【状态机的不变式（每条都有探针判据）】
//   I1 帧号严格 +1：重复帧号 / 回退帧号必须被**拒绝并计数**，不能静默接受；
//   I2 `pressed/released` 只在**发生边沿的那一帧**为 true；
//   I3 帧中途进队的事件**只影响下一帧**的快照（快照不可变）；
//   I4 失焦清空所有 held（否则 Alt-Tab 回来角色还在走）；
//   I5 鼠标位移在帧边界结算，下一帧归零。
//
// 【明确不做】输入映射/动作绑定、死区、录制回放、多设备枚举、文本输入。
// 这些都要先有"稳定的帧快照"，否则做了也会返工。
// ─────────────────────────────────────────────────────────────────────

#include "runtime/frame/input_snapshot.hpp"

#include <cstdint>
#include <mutex>

namespace Daedalus::Input
{

// 一个 OS 输入事件。**纯数据**：没有平台类型、没有时间戳（帧号已经足够）。
struct Event
{
    enum class Type : uint8_t
    {
        KeyDown = 0,
        KeyUp,
        MouseButtonDown,
        MouseButtonUp,
        MouseMove,   // x, y = 新的窗口坐标
        MouseWheel,  // wheel = 本帧滚轮增量
        FocusLost,
        FocusGained,
        Count,
    };

    Type type{Type::KeyDown};
    Frame::InputKey key{Frame::InputKey::W};
    Frame::InputMouseButton button{Frame::InputMouseButton::Left};
    float x{0.0f};
    float y{0.0f};
    float wheel{0.0f};
};

class InputSystem
{
public:
    static constexpr uint32_t kMaxQueuedEvents = 256;

    InputSystem() = default;
    InputSystem(const InputSystem&) = delete;
    InputSystem& operator=(const InputSystem&) = delete;

    // OS 线程调用。队列满时**丢最旧**并计数（丢事件比阻塞窗口回调好：
    // 阻塞会把输入延迟传播到整个 OS 消息泵）。
    void PushEvent(const Event& event);

    // 帧线程每帧一次。要求 frame_index 严格等于上一帧 +1；
    // 否则拒绝（返回 false）并计数 —— 静默接受会让"快照过期"变成无感 bug。
    bool AdvanceFrame(uint64_t frame_index);

    bool HasSnapshot() const
    {
        return m_has_snapshot;
    }
    const Frame::InputSnapshot& Current() const
    {
        return m_snapshot;
    }

    // ── 可断言的计数（`--input-probe` 直接检查这些）───────────────
    uint64_t SnapshotCount() const
    {
        return m_snapshot_count;
    }
    uint64_t RejectedAdvanceCount() const
    {
        return m_rejected_advance_count;
    }
    uint64_t DroppedEventCount() const
    {
        return m_dropped_event_count;
    }
    uint64_t FocusLostCount() const
    {
        return m_focus_lost_count;
    }
    bool IsFocused() const
    {
        return m_focused;
    }

private:
    void DrainEvents(Frame::InputSnapshot& next, bool& mouse_moved);

    mutable std::mutex m_event_mutex;
    Event m_events[kMaxQueuedEvents];
    uint32_t m_event_head{0};
    uint32_t m_event_count{0};

    bool m_has_snapshot{false};
    Frame::InputSnapshot m_snapshot{};
    uint64_t m_snapshot_count{0};
    uint64_t m_rejected_advance_count{0};
    uint64_t m_dropped_event_count{0};
    uint64_t m_focus_lost_count{0};

    // 当前"物理按住"状态。快照的 down[] 是它的投影；失焦会清空它。
    bool m_held_keys[Frame::InputSnapshot::kKeyCount]{};
    bool m_held_buttons[Frame::InputSnapshot::kButtonCount]{};
    float m_mouse_x{0.0f};
    float m_mouse_y{0.0f};
    bool m_focused{true};
};

}  // namespace Daedalus::Input
