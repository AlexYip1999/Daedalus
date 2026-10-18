//
// probe/input_probe.cpp —— 输入帧快照状态机的 headless 判据（P5a / D16 甲）
//
// 【为什么不需要 GPU / 窗口】`InputSystem` 只做"OS 事件 → 帧快照"的状态机。
// 它不 include GLFW/Win32，所以可以在没有设备、没有窗口、没有消息泵的
// 情况下把每一条不变式都跑一遍。窗口如何把回调接进来，是 P5b 的事。
//
// 【判据结构】每条不变式对应一个 `Step`，另加"注入必红"的两条：
//   I1 帧号严格 +1（重复/回退被拒绝并计数）
//   I2 pressed/released 只在边沿帧为 true（含同帧按下又松开）
//   I3 帧中途进队的事件只影响下一帧，快照不可变
//   I4 失焦清空 held
//   I5 鼠标位移在帧边界结算、下帧归零
//
#include "runtime/input/input_system.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::Render
{
namespace
{
int g_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_failures;
    }
    std::fprintf(stderr, "[input-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

Daedalus::Input::Event KeyEvent(Daedalus::Input::Event::Type type, Daedalus::Frame::InputKey key)
{
    Daedalus::Input::Event event;
    event.type = type;
    event.key = key;
    return event;
}

Daedalus::Input::Event MouseButtonEvent(Daedalus::Input::Event::Type type,
                                        Daedalus::Frame::InputMouseButton button)
{
    Daedalus::Input::Event event;
    event.type = type;
    event.button = button;
    return event;
}

Daedalus::Input::Event MouseMoveEvent(float x, float y)
{
    Daedalus::Input::Event event;
    event.type = Daedalus::Input::Event::Type::MouseMove;
    event.x = x;
    event.y = y;
    return event;
}

Daedalus::Input::Event PlainEvent(Daedalus::Input::Event::Type type)
{
    Daedalus::Input::Event event;
    event.type = type;
    return event;
}
}  // namespace

int RunInputProbe()
{
    g_failures = 0;
    std::fprintf(stderr, "\n=== input probe (P5a / D16) -- frame-snapshot state machine ===\n");
    using Daedalus::Frame::InputKey;
    using Daedalus::Frame::InputMouseButton;
    using Daedalus::Input::Event;
    using Daedalus::Input::InputSystem;

    InputSystem input;
    Step(!input.HasSnapshot(), "no snapshot exists before the first frame");
    Step(input.AdvanceFrame(100) && input.HasSnapshot(), "the first frame produces a snapshot");
    Step(input.Current().frame_index == 100, "snapshot carries the requested frame index");
    Step(input.Current().mouse_dx == 0.0f && input.Current().wheel_delta == 0.0f,
         "an empty first frame has zero mouse delta and wheel");

    // ── I2：边沿 ────────────────────────────────────────────────
    input.PushEvent(KeyEvent(Event::Type::KeyDown, InputKey::W));
    input.PushEvent(MouseMoveEvent(100.0f, 50.0f));
    {
        Event wheel;
        wheel.type = Event::Type::MouseWheel;
        wheel.wheel = 2.0f;
        input.PushEvent(wheel);
    }
    input.PushEvent(MouseButtonEvent(Event::Type::MouseButtonDown, InputMouseButton::Left));
    Step(input.AdvanceFrame(101), "frame 101 advances (strict +1)");
    Step(input.Current().IsDown(InputKey::W) && input.Current().WasPressed(InputKey::W),
         "a key-down produces down=true and pressed=true on the edge frame");
    Step(input.Current().mouse_x == 100.0f && input.Current().mouse_y == 50.0f,
         "mouse position is the absolute window position");
    Step(input.Current().mouse_dx == 100.0f && input.Current().mouse_dy == 50.0f,
         "mouse delta is settled at the frame boundary");
    Step(input.Current().wheel_delta == 2.0f, "wheel delta accumulates in the frame");
    Step(input.Current().IsButtonDown(InputMouseButton::Left) &&
             input.Current().WasButtonPressed(InputMouseButton::Left),
         "mouse button-down produces down and pressed");

    Step(input.AdvanceFrame(102), "frame 102 advances");
    Step(input.Current().IsDown(InputKey::W) && !input.Current().WasPressed(InputKey::W),
         "held key stays down but is no longer 'pressed' on the next frame");
    Step(input.Current().mouse_dx == 0.0f && input.Current().wheel_delta == 0.0f,
         "mouse delta and wheel reset when no events arrive");

    // ── I3：快照不可变 ──────────────────────────────────────────
    const Daedalus::Frame::InputSnapshot snapshot_before = input.Current();
    input.PushEvent(KeyEvent(Event::Type::KeyUp, InputKey::W));
    input.PushEvent(MouseMoveEvent(120.0f, 60.0f));
    Step(!input.Current().WasReleased(InputKey::W),
         "an event pushed mid-frame is not visible in the current snapshot");
    Step(input.AdvanceFrame(103), "frame 103 advances");
    Step(input.Current().WasReleased(InputKey::W) && !input.Current().IsDown(InputKey::W),
         "key-up produces released=true and down=false");
    Step(input.Current().mouse_dx == 20.0f && input.Current().mouse_dy == 10.0f,
         "mouse delta is relative to the previous frame position");
    Step(snapshot_before.frame_index == 102 && snapshot_before.IsDown(InputKey::W) &&
             !snapshot_before.WasReleased(InputKey::W),
         "the previous snapshot is immutable after advancing");

    // ── I2：同帧按下又松开 ──────────────────────────────────────
    input.PushEvent(KeyEvent(Event::Type::KeyDown, InputKey::W));
    input.PushEvent(KeyEvent(Event::Type::KeyUp, InputKey::W));
    Step(input.AdvanceFrame(104), "frame 104 advances");
    Step(input.Current().WasPressed(InputKey::W) && input.Current().WasReleased(InputKey::W) &&
             !input.Current().IsDown(InputKey::W),
         "press+release in the same frame reports both edges with down=false");

    input.PushEvent(MouseButtonEvent(Event::Type::MouseButtonUp, InputMouseButton::Left));
    Step(input.AdvanceFrame(105), "frame 105 advances");
    Step(input.Current().WasButtonReleased(InputMouseButton::Left) &&
             !input.Current().IsButtonDown(InputMouseButton::Left),
         "mouse button-up produces released and down=false");

    // ── I4：失焦清 held ────────────────────────────────────────
    input.PushEvent(KeyEvent(Event::Type::KeyDown, InputKey::A));
    input.PushEvent(PlainEvent(Event::Type::FocusLost));
    Step(input.AdvanceFrame(106), "frame 106 advances");
    Step(input.Current().focus_lost && !input.IsFocused(), "focus loss is reported once");
    Step(!input.Current().IsDown(InputKey::A) && !input.Current().WasReleased(InputKey::A),
         "focus loss clears held keys without synthesising released edges");
    Step(input.FocusLostCount() == 1, "focus loss is counted");
    input.PushEvent(PlainEvent(Event::Type::FocusGained));
    Step(input.AdvanceFrame(107) && input.IsFocused() && !input.Current().focus_lost,
         "focus can be regained on a later frame");

    // ── I1：帧号严格 +1 ────────────────────────────────────────
    Step(!input.AdvanceFrame(107), "a duplicate frame index is rejected");
    Step(!input.AdvanceFrame(99), "an out-of-order frame index is rejected");
    Step(input.RejectedAdvanceCount() == 2, "rejected advances are counted");
    Step(input.Current().frame_index == 107, "a rejected advance does not mutate the snapshot");

    // ── 队列溢出：丢最旧并计数 ─────────────────────────────────
    {
        const uint64_t dropped_before = input.DroppedEventCount();
        for (uint32_t i = 0; i < InputSystem::kMaxQueuedEvents + 44; ++i)
        {
            input.PushEvent(KeyEvent(Event::Type::KeyDown, InputKey::W));
        }
        Step(input.AdvanceFrame(108), "frame 108 advances after a queue overflow");
        Step(input.DroppedEventCount() - dropped_before == 44,
             "queue overflow drops the oldest events and counts them");
    }

    // ── I3：mid-frame 事件只影响下一帧 ──────────────────────────
    input.PushEvent(KeyEvent(Event::Type::KeyDown, InputKey::D));
    Step(!input.Current().IsDown(InputKey::D),
         "an event pushed after AdvanceFrame is invisible until the next frame");
    Step(input.AdvanceFrame(109) && input.Current().WasPressed(InputKey::D),
         "the event becomes visible exactly on the next frame");

    // ── 计数器/一致性 ──────────────────────────────────────────
    Step(input.SnapshotCount() == 10, "snapshot count matches the number of accepted frames");
    const bool ok = g_failures == 0;
    std::fprintf(stderr,
                 "DAEDALUS_RESULT schema=1 check=input ok=%d snapshots=%llu rejected=%llu "
                 "dropped=%llu focus_lost=%llu failures=%d\n",
                 ok ? 1 : 0,
                 static_cast<unsigned long long>(input.SnapshotCount()),
                 static_cast<unsigned long long>(input.RejectedAdvanceCount()),
                 static_cast<unsigned long long>(input.DroppedEventCount()),
                 static_cast<unsigned long long>(input.FocusLostCount()),
                 g_failures);
    return ok ? 0 : 1;
}

}  // namespace Daedalus::Render
