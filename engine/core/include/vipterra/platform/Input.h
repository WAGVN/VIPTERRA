#pragma once
/**
 * @file Input.h
 * @brief 跨平台输入状态机（键盘、鼠标按键、光标位移与滚轮）
 */

#include "vipterra/core/Types.h"

#include <array>
#include <cstdint>

namespace vipterra {

/// 常用按键码（数值与 GLFW 保持一致，避免引擎上层直接暴露 GLFW 头文件）
enum class KeyCode : int {
    Space      = 32,
    Num1       = 49,
    Num2       = 50,
    Num3       = 51,
    Num4       = 52,
    W          = 87,
    A          = 65,
    S          = 83,
    D          = 68,
    Q          = 81,
    E          = 69,
    R          = 82,
    T          = 84,
    G          = 71,
    F          = 70,
    Z          = 90,
    Y          = 89,
    Escape     = 256,
    Enter      = 257,
    Tab        = 258,
    Delete     = 261,
    Right      = 262,
    Left       = 263,
    Down       = 264,
    Up         = 265,
    F1         = 290,
    F5         = 294,
    LeftShift  = 340,
    LeftCtrl   = 341,
    LeftAlt    = 342
};

enum class MouseButton : int {
    Left   = 0,
    Right  = 1,
    Middle = 2
};

class Input {
public:
    static constexpr int kMaxKeys = 512;
    static constexpr int kMaxMouseButtons = 8;

    /// 每帧开始前将当前状态滚动为上一帧状态，并清零单帧增量
    void BeginFrame();

    void SetKeyState(int key, bool down);
    void SetMouseButtonState(int button, bool down);
    void SetMousePosition(float x, float y);
    void AddScrollDelta(float dx, float dy);

    bool IsKeyDown(int key) const;
    bool IsKeyDown(KeyCode key) const { return IsKeyDown(static_cast<int>(key)); }
    bool IsKeyPressed(int key) const;
    bool IsKeyPressed(KeyCode key) const { return IsKeyPressed(static_cast<int>(key)); }
    bool IsKeyReleased(int key) const;

    bool IsMouseDown(int button) const;
    bool IsMouseDown(MouseButton btn) const { return IsMouseDown(static_cast<int>(btn)); }
    bool IsMousePressed(int button) const;
    bool IsMousePressed(MouseButton btn) const { return IsMousePressed(static_cast<int>(btn)); }
    bool IsMouseReleased(int button) const;

    Vec2 GetMousePosition() const noexcept { return m_mousePos; }
    Vec2 GetMouseDelta() const noexcept { return m_mouseDelta; }
    Vec2 GetScrollDelta() const noexcept { return m_scrollDelta; }

private:
    std::array<bool, kMaxKeys> m_keys{};
    std::array<bool, kMaxKeys> m_prevKeys{};
    std::array<bool, kMaxMouseButtons> m_mouseButtons{};
    std::array<bool, kMaxMouseButtons> m_prevMouseButtons{};
    Vec2 m_mousePos{0.0f};
    Vec2 m_prevMousePos{0.0f};
    Vec2 m_mouseDelta{0.0f};
    Vec2 m_scrollDelta{0.0f};
    bool m_hasFirstMousePos = false;
};

} // namespace vipterra
