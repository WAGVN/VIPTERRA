#pragma once
/**
 * @file Input.h
 * @brief 跨平台输入状态机（全键盘、鼠标、Unicode UTF-8 文本输入、手柄与语义动作映射）
 */

#include "vipterra/core/Types.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vipterra {

/// 常用按键码（数值与 GLFW 保持一致，避免引擎上层直接暴露 GLFW 头文件）
enum class KeyCode : int {
    Space        = 32,
    Comma        = 44,
    Minus        = 45,
    Period       = 46,
    Slash        = 47,
    Num0         = 48,
    Num1         = 49,
    Num2         = 50,
    Num3         = 51,
    Num4         = 52,
    Num5         = 53,
    Num6         = 54,
    Num7         = 55,
    Num8         = 56,
    Num9         = 57,
    Equal        = 61,
    A            = 65,
    B            = 66,
    C            = 67,
    D            = 68,
    E            = 69,
    F            = 70,
    G            = 71,
    H            = 72,
    I            = 73,
    J            = 74,
    K            = 75,
    L            = 76,
    M            = 77,
    N            = 78,
    O            = 79,
    P            = 80,
    Q            = 81,
    R            = 82,
    S            = 83,
    T            = 84,
    U            = 85,
    V            = 86,
    W            = 87,
    X            = 88,
    Y            = 89,
    Z            = 90,
    LeftBracket  = 91,
    RightBracket = 93,
    GraveAccent  = 96,
    Escape       = 256,
    Enter        = 257,
    Tab          = 258,
    Backspace    = 259,
    Delete       = 261,
    Right        = 262,
    Left         = 263,
    Down         = 264,
    Up           = 265,
    PageUp       = 266,
    PageDown     = 267,
    Home         = 268,
    End          = 269,
    F1           = 290,
    F2           = 291,
    F3           = 292,
    F4           = 293,
    F5           = 294,
    F6           = 295,
    F7           = 296,
    F8           = 297,
    F9           = 298,
    F10          = 299,
    F11          = 300,
    F12          = 301,
    LeftShift    = 340,
    LeftCtrl     = 341,
    LeftAlt      = 342,
    RightShift   = 344,
    RightCtrl    = 345,
    RightAlt     = 346
};

enum class MouseButton : int {
    Left   = 0,
    Right  = 1,
    Middle = 2
};

/// 标准游戏手柄按键索引（对齐 GLFW_GAMEPAD_BUTTON_*）
enum class GamepadButton : int {
    A           = 0,
    B           = 1,
    X           = 2,
    Y           = 3,
    LeftBumper  = 4,
    RightBumper = 5,
    Back        = 6,
    Start       = 7,
    Guide       = 8,
    LeftThumb   = 9,
    RightThumb  = 10,
    DpadUp      = 11,
    DpadRight   = 12,
    DpadDown    = 13,
    DpadLeft    = 14
};

/// 标准游戏手柄摇杆/扳机轴索引（对齐 GLFW_GAMEPAD_AXIS_*）
enum class GamepadAxis : int {
    LeftX        = 0,
    LeftY        = 1,
    RightX       = 2,
    RightY       = 3,
    LeftTrigger  = 4,
    RightTrigger = 5
};

struct GamepadState {
    static constexpr int kMaxButtons = 15;
    static constexpr int kMaxAxes = 6;
    bool connected = false;
    std::array<bool, kMaxButtons> buttons{};
    std::array<bool, kMaxButtons> prevButtons{};
    std::array<float, kMaxAxes> axes{};
};

class Input {
public:
    using ActionId = std::uint32_t;
    static constexpr ActionId kInvalidActionId = 0xFFFFFFFFu;
    static constexpr int kMaxKeys = 512;
    static constexpr int kMaxMouseButtons = 8;

    /// 每帧开始前将当前状态滚动为上一帧状态，并清零单帧增量、边沿锁存与文本缓冲
    void BeginFrame();

    void SetKeyState(int key, bool down);
    void SetMouseButtonState(int button, bool down);
    void SetMousePosition(float x, float y);
    void ResetMouseTracking() noexcept;
    void AddScrollDelta(float dx, float dy);

    /// 写入 Unicode 码点（UTF-8 编码追加至本帧文本输入缓冲）
    void PushCharCodepoint(std::uint32_t codepoint);
    const std::string& GetTextInputUtf8() const noexcept { return m_textInputUtf8; }

    /// 更新手柄状态（由 Window 轮询或测试手动注入）
    void SetGamepadState(bool connected, const std::array<bool, GamepadState::kMaxButtons>& buttons,
                         const std::array<float, GamepadState::kMaxAxes>& axes);
    const GamepadState& GetGamepad() const noexcept { return m_gamepad; }
    bool IsGamepadConnected() const noexcept { return m_gamepad.connected; }
    bool IsGamepadButtonDown(int button) const;
    bool IsGamepadButtonPressed(int button) const;
    bool IsGamepadButtonReleased(int button) const;
    float GetGamepadAxis(int axis, float deadzone = 0.08f) const;

    bool IsKeyDown(int key) const;
    bool IsKeyDown(KeyCode key) const { return IsKeyDown(static_cast<int>(key)); }
    bool IsKeyPressed(int key) const;
    bool IsKeyPressed(KeyCode key) const { return IsKeyPressed(static_cast<int>(key)); }
    bool IsKeyReleased(int key) const;
    bool IsKeyReleased(KeyCode key) const { return IsKeyReleased(static_cast<int>(key)); }

    bool IsMouseDown(int button) const;
    bool IsMouseDown(MouseButton btn) const { return IsMouseDown(static_cast<int>(btn)); }
    bool IsMousePressed(int button) const;
    bool IsMousePressed(MouseButton btn) const { return IsMousePressed(static_cast<int>(btn)); }
    bool IsMouseReleased(int button) const;
    bool IsMouseReleased(MouseButton btn) const { return IsMouseReleased(static_cast<int>(btn)); }

    /// 语义动作映射（支持同时绑定多个按键或鼠标键，提供零分配 string_view 与 ActionId 查询）
    ActionId RegisterAction(std::string_view action);
    void BindActionKey(std::string_view action, int key);
    void BindActionMouse(std::string_view action, int button);
    void ClearActionBindings(std::string_view action);
    bool IsActionDown(ActionId actionId) const;
    bool IsActionPressed(ActionId actionId) const;
    bool IsActionReleased(ActionId actionId) const;
    bool IsActionDown(std::string_view action) const;
    bool IsActionPressed(std::string_view action) const;
    bool IsActionReleased(std::string_view action) const;

    Vec2 GetMousePosition() const noexcept { return m_mousePos; }
    Vec2 GetMouseDelta() const noexcept { return m_mouseDelta; }
    Vec2 GetScrollDelta() const noexcept { return m_scrollDelta; }

private:
    struct ActionBinding {
        std::string name;
        std::vector<int> keys;
        std::vector<int> mouseButtons;
    };

    ActionId FindActionId(std::string_view action) const noexcept;

    std::array<bool, kMaxKeys> m_keys{};
    std::array<bool, kMaxKeys> m_prevKeys{};
    std::array<bool, kMaxKeys> m_keysPressed{};
    std::array<bool, kMaxKeys> m_keysReleased{};
    std::array<bool, kMaxMouseButtons> m_mouseButtons{};
    std::array<bool, kMaxMouseButtons> m_prevMouseButtons{};
    std::array<bool, kMaxMouseButtons> m_mousePressed{};
    std::array<bool, kMaxMouseButtons> m_mouseReleased{};
    Vec2 m_mousePos{0.0f};
    Vec2 m_prevMousePos{0.0f};
    Vec2 m_mouseDelta{0.0f};
    Vec2 m_scrollDelta{0.0f};
    bool m_hasFirstMousePos = false;
    std::string m_textInputUtf8;
    GamepadState m_gamepad;
    std::vector<ActionBinding> m_actionBindings;
    std::unordered_map<std::uint64_t, std::vector<ActionId>> m_actionHashIndex;
};

} // namespace vipterra
