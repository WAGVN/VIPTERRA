/**
 * @file Input.cpp
 * @brief 跨平台输入状态机实现（全键盘、鼠标、UTF-8 文本、手柄与动作映射）
 */

#include "vipterra/platform/Input.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

void Input::BeginFrame() {
    m_prevKeys = m_keys;
    m_prevMouseButtons = m_mouseButtons;
    m_gamepad.prevButtons = m_gamepad.buttons;
    m_mouseDelta = m_mousePos - m_prevMousePos;
    m_prevMousePos = m_mousePos;
    m_scrollDelta = Vec2(0.0f);
    m_textInputUtf8.clear();
}

void Input::SetKeyState(int key, bool down) {
    if (key >= 0 && key < kMaxKeys) {
        m_keys[static_cast<std::size_t>(key)] = down;
    }
}

void Input::SetMouseButtonState(int button, bool down) {
    if (button >= 0 && button < kMaxMouseButtons) {
        m_mouseButtons[static_cast<std::size_t>(button)] = down;
    }
}

void Input::SetMousePosition(float x, float y) {
    m_mousePos = Vec2(x, y);
    if (!m_hasFirstMousePos) {
        m_prevMousePos = m_mousePos;
        m_hasFirstMousePos = true;
    }
}

void Input::AddScrollDelta(float dx, float dy) {
    m_scrollDelta += Vec2(dx, dy);
}

void Input::PushCharCodepoint(std::uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu) return;
    if (cp <= 0x7Fu) {
        m_textInputUtf8.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        m_textInputUtf8.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        m_textInputUtf8.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        m_textInputUtf8.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        m_textInputUtf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void Input::SetGamepadState(
    bool connected,
    const std::array<bool, GamepadState::kMaxButtons>& buttons,
    const std::array<float, GamepadState::kMaxAxes>& axes
) {
    m_gamepad.connected = connected;
    if (connected) {
        m_gamepad.buttons = buttons;
        m_gamepad.axes = axes;
    } else {
        m_gamepad.buttons.fill(false);
        m_gamepad.axes.fill(0.0f);
    }
}

bool Input::IsGamepadButtonDown(int button) const {
    return m_gamepad.connected && button >= 0 && button < GamepadState::kMaxButtons
        && m_gamepad.buttons[static_cast<std::size_t>(button)];
}

bool Input::IsGamepadButtonPressed(int button) const {
    return m_gamepad.connected && button >= 0 && button < GamepadState::kMaxButtons
        && m_gamepad.buttons[static_cast<std::size_t>(button)]
        && !m_gamepad.prevButtons[static_cast<std::size_t>(button)];
}

bool Input::IsGamepadButtonReleased(int button) const {
    return m_gamepad.connected && button >= 0 && button < GamepadState::kMaxButtons
        && !m_gamepad.buttons[static_cast<std::size_t>(button)]
        && m_gamepad.prevButtons[static_cast<std::size_t>(button)];
}

float Input::GetGamepadAxis(int axis, float deadzone) const {
    if (!m_gamepad.connected || axis < 0 || axis >= GamepadState::kMaxAxes) return 0.0f;
    const float raw = m_gamepad.axes[static_cast<std::size_t>(axis)];
    return (std::fabs(raw) < deadzone) ? 0.0f : raw;
}

bool Input::IsKeyDown(int key) const {
    return (key >= 0 && key < kMaxKeys) && m_keys[static_cast<std::size_t>(key)];
}

bool Input::IsKeyPressed(int key) const {
    return (key >= 0 && key < kMaxKeys) && m_keys[static_cast<std::size_t>(key)] && !m_prevKeys[static_cast<std::size_t>(key)];
}

bool Input::IsKeyReleased(int key) const {
    return (key >= 0 && key < kMaxKeys) && !m_keys[static_cast<std::size_t>(key)] && m_prevKeys[static_cast<std::size_t>(key)];
}

bool Input::IsMouseDown(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && m_mouseButtons[static_cast<std::size_t>(button)];
}

bool Input::IsMousePressed(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && m_mouseButtons[static_cast<std::size_t>(button)] && !m_prevMouseButtons[static_cast<std::size_t>(button)];
}

bool Input::IsMouseReleased(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && !m_mouseButtons[static_cast<std::size_t>(button)] && m_prevMouseButtons[static_cast<std::size_t>(button)];
}

void Input::BindActionKey(const std::string& action, int key) {
    if (action.empty()) return;
    auto& vec = m_actionBindings[action].keys;
    if (std::find(vec.begin(), vec.end(), key) == vec.end()) {
        vec.push_back(key);
    }
}

void Input::BindActionMouse(const std::string& action, int button) {
    if (action.empty()) return;
    auto& vec = m_actionBindings[action].mouseButtons;
    if (std::find(vec.begin(), vec.end(), button) == vec.end()) {
        vec.push_back(button);
    }
}

void Input::ClearActionBindings(const std::string& action) {
    m_actionBindings.erase(action);
}

bool Input::IsActionDown(const std::string& action) const {
    auto it = m_actionBindings.find(action);
    if (it == m_actionBindings.end()) return false;
    for (int k : it->second.keys) {
        if (IsKeyDown(k)) return true;
    }
    for (int b : it->second.mouseButtons) {
        if (IsMouseDown(b)) return true;
    }
    return false;
}

bool Input::IsActionPressed(const std::string& action) const {
    auto it = m_actionBindings.find(action);
    if (it == m_actionBindings.end()) return false;
    for (int k : it->second.keys) {
        if (IsKeyPressed(k)) return true;
    }
    for (int b : it->second.mouseButtons) {
        if (IsMousePressed(b)) return true;
    }
    return false;
}

bool Input::IsActionReleased(const std::string& action) const {
    auto it = m_actionBindings.find(action);
    if (it == m_actionBindings.end()) return false;
    for (int k : it->second.keys) {
        if (IsKeyReleased(k)) return true;
    }
    for (int b : it->second.mouseButtons) {
        if (IsMouseReleased(b)) return true;
    }
    return false;
}

} // namespace vipterra
