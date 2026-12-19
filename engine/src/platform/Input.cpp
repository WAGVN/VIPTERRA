/**
 * @file Input.cpp
 * @brief 跨平台输入状态机实现
 */

#include "vipterra/platform/Input.h"

namespace vipterra {

void Input::BeginFrame() {
    m_prevKeys = m_keys;
    m_prevMouseButtons = m_mouseButtons;
    m_mouseDelta = m_mousePos - m_prevMousePos;
    m_prevMousePos = m_mousePos;
    m_scrollDelta = Vec2(0.0f);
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

} // namespace vipterra
