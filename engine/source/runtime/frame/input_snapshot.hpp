#pragma once
//
// frame/input_snapshot.hpp —— 一帧的**不可变输入快照**（P5 / D16 甲）
//
// 【它是什么】输入在帧边界被"拍平"成一份只读数据：这一刻哪些键按着、
// 哪些是这一帧刚按下/松开的、鼠标在哪、这一帧移动了多少。
//
// 【为什么放在 Frame 层，而不是 Host 层】
// 因为它是**帧数据**：内容（场景/游戏逻辑）读它，而内容不该依赖宿主。
// 宿主（input/）负责把 OS 事件变成这个结构，内容只消费它。依赖方向是
// 内容 → frame（被允许），而不是内容 → 宿主（D16 要消灭的倒置）。
//
// 【为什么快照必须不可变】游戏逻辑在一帧里可能读多次"当前输入"。
// 如果底层状态在帧中途被 OS 事件改掉，同一帧的两次读取会得到不同答案 ——
// 那种 bug 只在机器快/事件密集时出现，几乎无法复现。这里把"这一帧的
// 输入"做成值，帧内读取恒定。
//
// 【本文件没有任何 OS/平台头】键与按钮是**抽象枚举**，Windows 虚拟键码 /
// GLFW key 的映射在 host 层（input/input_system.cpp 的映射表）。
// ─────────────────────────────────────────────────────────────────────

#include <cstdint>

namespace Daedalus::Frame
{

// 最小可玩集合。**新增键要改这里 + host 映射表**，两处必须一致；
// 不一致的症状是"按了没反应"，而那是静默的。
enum class InputKey : uint8_t
{
    W = 0,
    A,
    S,
    D,
    Q,
    E,
    Space,
    LeftShift,
    Escape,
    Count,
};

enum class InputMouseButton : uint8_t
{
    Left = 0,
    Right,
    Middle,
    Count,
};

struct InputSnapshot
{
    static constexpr uint32_t kKeyCount = static_cast<uint32_t>(InputKey::Count);
    static constexpr uint32_t kButtonCount = static_cast<uint32_t>(InputMouseButton::Count);

    uint64_t frame_index{0};

    // 这一帧窗口是否刚失去焦点。失去焦点时**所有按住的键都被清空**
    // （见 host 的说明）：否则玩家 Alt-Tab 后回来，角色还在往前走。
    bool focus_lost{false};

    // 鼠标绝对位置（窗口坐标）与本帧位移。位移在帧边界算好，
    // 内容不需要自己保存上一帧位置。
    float mouse_x{0.0f};
    float mouse_y{0.0f};
    float mouse_dx{0.0f};
    float mouse_dy{0.0f};
    float wheel_delta{0.0f};

    bool down[kKeyCount]{};
    bool pressed[kKeyCount]{};
    bool released[kKeyCount]{};

    bool button_down[kButtonCount]{};
    bool button_pressed[kButtonCount]{};
    bool button_released[kButtonCount]{};

    bool IsDown(InputKey key) const
    {
        return down[static_cast<uint32_t>(key)];
    }
    bool WasPressed(InputKey key) const
    {
        return pressed[static_cast<uint32_t>(key)];
    }
    bool WasReleased(InputKey key) const
    {
        return released[static_cast<uint32_t>(key)];
    }
    bool IsButtonDown(InputMouseButton button) const
    {
        return button_down[static_cast<uint32_t>(button)];
    }
    bool WasButtonPressed(InputMouseButton button) const
    {
        return button_pressed[static_cast<uint32_t>(button)];
    }
    bool WasButtonReleased(InputMouseButton button) const
    {
        return button_released[static_cast<uint32_t>(button)];
    }
};

}  // namespace Daedalus::Frame
