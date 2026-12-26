/**
 * @file Input.cpp
 * @brief 跨平台输入状态机实现（零延迟鼠标增量、边沿锁存按键、UTF-8 文本、手柄与动作映射）
 */

#include "vipterra/platform/Input.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

namespace {
std::uint64_t HashActionName(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<std::uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}
} // namespace

void Input::BeginFrame() {
    m_prevKeys = m_keys;
    m_prevMouseButtons = m_mouseButtons;
    m_keysPressed.fill(false);
    m_keysReleased.fill(false);
    m_mousePressed.fill(false);
    m_mouseReleased.fill(false);
    m_gamepad.prevButtons = m_gamepad.buttons;
    m_prevMousePos = m_mousePos;
    m_mouseDelta = Vec2(0.0f);
    m_scrollDelta = Vec2(0.0f);
    m_textInputUtf8.clear();
}

void Input::SetKeyState(int key, bool down) {
    if (key >= 0 && key < kMaxKeys) {
        const auto idx = static_cast<std::size_t>(key);
        if (down && !m_keys[idx]) m_keysPressed[idx] = true;
        else if (!down && m_keys[idx]) m_keysReleased[idx] = true;
        m_keys[idx] = down;
    }
}

void Input::SetMouseButtonState(int button, bool down) {
    if (button >= 0 && button < kMaxMouseButtons) {
        const auto idx = static_cast<std::size_t>(button);
        if (down && !m_mouseButtons[idx]) m_mousePressed[idx] = true;
        else if (!down && m_mouseButtons[idx]) m_mouseReleased[idx] = true;
        m_mouseButtons[idx] = down;
    }
}

void Input::SetMousePosition(float x, float y) {
    const Vec2 newPos(x, y);
    if (!m_hasFirstMousePos) {
        m_mousePos = newPos;
        m_prevMousePos = newPos;
        m_hasFirstMousePos = true;
        return;
    }
    m_mouseDelta += (newPos - m_mousePos);
    m_mousePos = newPos;
}

void Input::ResetMouseTracking() noexcept {
    m_hasFirstMousePos = false;
    m_mouseDelta = Vec2(0.0f);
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
    return (key >= 0 && key < kMaxKeys) && m_keysPressed[static_cast<std::size_t>(key)];
}

bool Input::IsKeyReleased(int key) const {
    return (key >= 0 && key < kMaxKeys) && m_keysReleased[static_cast<std::size_t>(key)];
}

bool Input::IsMouseDown(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && m_mouseButtons[static_cast<std::size_t>(button)];
}

bool Input::IsMousePressed(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && m_mousePressed[static_cast<std::size_t>(button)];
}

bool Input::IsMouseReleased(int button) const {
    return (button >= 0 && button < kMaxMouseButtons) && m_mouseReleased[static_cast<std::size_t>(button)];
}

Input::ActionId Input::FindActionId(std::string_view action) const noexcept {
    if (action.empty()) return kInvalidActionId;
    const std::uint64_t h = HashActionName(action);
    auto it = m_actionHashIndex.find(h);
    if (it == m_actionHashIndex.end()) return kInvalidActionId;
    for (ActionId id : it->second) {
        if (id < m_actionBindings.size() && m_actionBindings[id].name == action) {
            return id;
        }
    }
    return kInvalidActionId;
}

Input::ActionId Input::RegisterAction(std::string_view action) {
    if (action.empty()) return kInvalidActionId;
    const ActionId existing = FindActionId(action);
    if (existing != kInvalidActionId) return existing;
    const ActionId id = static_cast<ActionId>(m_actionBindings.size());
    ActionBinding ab;
    ab.name.assign(action);
    m_actionBindings.push_back(std::move(ab));
    m_actionHashIndex[HashActionName(action)].push_back(id);
    return id;
}

void Input::BindActionKey(std::string_view action, int key) {
    const ActionId id = RegisterAction(action);
    if (id == kInvalidActionId) return;
    auto& vec = m_actionBindings[id].keys;
    if (std::find(vec.begin(), vec.end(), key) == vec.end()) {
        vec.push_back(key);
    }
}

void Input::BindActionMouse(std::string_view action, int button) {
    const ActionId id = RegisterAction(action);
    if (id == kInvalidActionId) return;
    auto& vec = m_actionBindings[id].mouseButtons;
    if (std::find(vec.begin(), vec.end(), button) == vec.end()) {
        vec.push_back(button);
    }
}

void Input::ClearActionBindings(std::string_view action) {
    const ActionId id = FindActionId(action);
    if (id == kInvalidActionId) return;
    m_actionBindings[id].keys.clear();
    m_actionBindings[id].mouseButtons.clear();
}

bool Input::IsActionDown(ActionId actionId) const {
    if (actionId >= m_actionBindings.size()) return false;
    const auto& b = m_actionBindings[actionId];
    for (int k : b.keys) {
        if (IsKeyDown(k)) return true;
    }
    for (int btn : b.mouseButtons) {
        if (IsMouseDown(btn)) return true;
    }
    return false;
}

bool Input::IsActionPressed(ActionId actionId) const {
    if (actionId >= m_actionBindings.size()) return false;
    const auto& b = m_actionBindings[actionId];
    for (int k : b.keys) {
        if (IsKeyPressed(k)) return true;
    }
    for (int btn : b.mouseButtons) {
        if (IsMousePressed(btn)) return true;
    }
    return false;
}

bool Input::IsActionReleased(ActionId actionId) const {
    if (actionId >= m_actionBindings.size()) return false;
    const auto& b = m_actionBindings[actionId];
    for (int k : b.keys) {
        if (IsKeyReleased(k)) return true;
    }
    for (int btn : b.mouseButtons) {
        if (IsMouseReleased(btn)) return true;
    }
    return false;
}

bool Input::IsActionDown(std::string_view action) const {
    return IsActionDown(FindActionId(action));
}

bool Input::IsActionPressed(std::string_view action) const {
    return IsActionPressed(FindActionId(action));
}

bool Input::IsActionReleased(std::string_view action) const {
    return IsActionReleased(FindActionId(action));
}

} // namespace vipterra
