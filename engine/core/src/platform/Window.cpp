/**
 * @file Window.cpp
 * @brief GLFW 窗口与输入回调封装实现
 */

#include "vipterra/platform/Window.h"
#include "vipterra/core/Log.h"

#include <algorithm>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vipterra {

namespace {
int s_glfwRefCount = 0;
bool s_joystick1Present = false;
bool s_joystick1Checked = false;
bool s_joystick1IsGamepad = false;

bool EnsureGlfwInit() {
    if (s_glfwRefCount == 0) {
        glfwSetErrorCallback([](int code, const char* desc) {
            VIPTERRA_LOG_ERROR("GLFW", "Error (", code, "): ", desc ? desc : "unknown");
        });
        if (glfwInit() != GLFW_TRUE) {
            VIPTERRA_LOG_ERROR("GLFW", "glfwInit failed");
            return false;
        }
    }
    ++s_glfwRefCount;
    return true;
}

void ReleaseGlfw() {
    if (s_glfwRefCount > 0 && --s_glfwRefCount == 0) {
        glfwTerminate();
    }
}
} // namespace

Window::~Window() {
    Shutdown();
}

bool Window::Initialize(const WindowConfig& config) {
    if (m_window || m_headless) {
        Shutdown();
    }
    m_width = config.width > 0 ? config.width : 1280;
    m_height = config.height > 0 ? config.height : 720;
    m_windowWidth = m_width;
    m_windowHeight = m_height;
    m_headless = config.headless;
    m_headlessShouldClose = false;
    m_resized = false;
    m_minimized = false;

    if (m_headless) {
        VIPTERRA_LOG_INFO("Window", "Initialized in Headless mode (", m_width, "x", m_height, ")");
        return true;
    }

    if (!EnsureGlfwInit()) {
        return false;
    }
    if (!glfwVulkanSupported()) {
        VIPTERRA_LOG_ERROR("Window", "Vulkan is not supported on this system/GLFW environment!");
        ReleaseGlfw();
        return false;
    }

    // 关键：告知 GLFW 不创建 OpenGL 上下文，由 NVRHI Vulkan 后端接管渲染表面
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_RESIZABLE, config.resizable ? GLFW_TRUE : GLFW_FALSE);

    m_window = glfwCreateWindow(m_width, m_height, config.title.c_str(), nullptr, nullptr);
    if (!m_window) {
        VIPTERRA_LOG_ERROR("Window", "Failed to create GLFW window");
        ReleaseGlfw();
        return false;
    }

#if defined(_WIN32)
    // 若宿主 exe 内嵌了 ID=1 的图标资源（发布游戏通常如此），同时用作标题栏大/小图标
    if (HWND hwnd = glfwGetWin32Window(m_window)) {
        HINSTANCE instance = GetModuleHandleW(nullptr);
        HICON largeIcon = static_cast<HICON>(LoadImageW(
            instance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED
        ));
        HICON smallIcon = static_cast<HICON>(LoadImageW(
            instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED
        ));
        if (largeIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(largeIcon));
        if (smallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
    }
#endif

    glfwSetWindowUserPointer(m_window, this);

    glfwSetFramebufferSizeCallback(m_window, [](GLFWwindow* w, int width, int height) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (!self) return;
        if (width <= 0 || height <= 0) {
            self->m_minimized = true;
            return;
        }
        self->m_minimized = false;
        self->m_width = width;
        self->m_height = height;
        self->m_resized = true;
    });

    glfwSetWindowSizeCallback(m_window, [](GLFWwindow* w, int width, int height) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (self && width > 0 && height > 0) {
            self->m_windowWidth = width;
            self->m_windowHeight = height;
        }
    });

    glfwSetKeyCallback(m_window, [](GLFWwindow* w, int key, int /*scancode*/, int action, int /*mods*/) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (!self) return;
        if (action == GLFW_PRESS) self->m_input.SetKeyState(key, true);
        else if (action == GLFW_RELEASE) self->m_input.SetKeyState(key, false);
    });

    glfwSetMouseButtonCallback(m_window, [](GLFWwindow* w, int button, int action, int /*mods*/) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (!self) return;
        if (action == GLFW_PRESS) self->m_input.SetMouseButtonState(button, true);
        else if (action == GLFW_RELEASE) self->m_input.SetMouseButtonState(button, false);
    });

    glfwSetCursorPosCallback(m_window, [](GLFWwindow* w, double xpos, double ypos) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (!self) return;
        // 将 GLFW 逻辑窗口坐标按 DPI 缩放映射至物理帧缓冲像素坐标，确保高分屏下射线拾取 100% 精准
        const float sx = static_cast<float>(self->m_width) / static_cast<float>(std::max(1, self->m_windowWidth));
        const float sy = static_cast<float>(self->m_height) / static_cast<float>(std::max(1, self->m_windowHeight));
        self->m_input.SetMousePosition(static_cast<float>(xpos) * sx, static_cast<float>(ypos) * sy);
    });

    glfwSetScrollCallback(m_window, [](GLFWwindow* w, double dx, double dy) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (self) self->m_input.AddScrollDelta(static_cast<float>(dx), static_cast<float>(dy));
    });

    glfwSetCharCallback(m_window, [](GLFWwindow* w, unsigned int codepoint) {
        auto* self = static_cast<Window*>(glfwGetWindowUserPointer(w));
        if (self) self->m_input.PushCharCodepoint(static_cast<std::uint32_t>(codepoint));
    });

    // 事件驱动跟踪手柄插拔，无手柄连接时避免每帧轮询 glfwJoystickIsGamepad
    s_joystick1Present = (glfwJoystickPresent(GLFW_JOYSTICK_1) == GLFW_TRUE);
    s_joystick1Checked = false;
    s_joystick1IsGamepad = false;
    glfwSetJoystickCallback([](int jid, int event) {
        if (jid == GLFW_JOYSTICK_1) {
            s_joystick1Present = (event == GLFW_CONNECTED);
            s_joystick1Checked = false;
            if (!s_joystick1Present) s_joystick1IsGamepad = false;
        }
    });

    int winW = 0, winH = 0;
    glfwGetWindowSize(m_window, &winW, &winH);
    if (winW > 0 && winH > 0) {
        m_windowWidth = winW;
        m_windowHeight = winH;
    }
    int fbW = 0, fbH = 0;
    glfwGetFramebufferSize(m_window, &fbW, &fbH);
    if (fbW > 0 && fbH > 0) {
        m_width = fbW;
        m_height = fbH;
    }
    double curX = 0.0, curY = 0.0;
    glfwGetCursorPos(m_window, &curX, &curY);
    const float sx = static_cast<float>(m_width) / static_cast<float>(std::max(1, m_windowWidth));
    const float sy = static_cast<float>(m_height) / static_cast<float>(std::max(1, m_windowHeight));
    m_input.SetMousePosition(static_cast<float>(curX) * sx, static_cast<float>(curY) * sy);

    VIPTERRA_LOG_INFO("Window", "Created GLFW window: ", config.title, " (", m_width, "x", m_height, ")");
    return true;
}

void Window::Shutdown() {
    if (m_window) {
        glfwDestroyWindow(m_window);
        m_window = nullptr;
        ReleaseGlfw();
    }
    m_headless = false;
    m_headlessShouldClose = false;
    m_minimized = false;
    m_resized = false;
}

void Window::PollEvents() {
    m_input.BeginFrame();
    if (!m_headless && m_window) {
        glfwPollEvents();
        if (s_joystick1Present) {
            if (!s_joystick1Checked) {
                s_joystick1IsGamepad = (glfwJoystickIsGamepad(GLFW_JOYSTICK_1) == GLFW_TRUE);
                s_joystick1Checked = true;
            }
            GLFWgamepadstate gpState{};
            if (s_joystick1IsGamepad && glfwGetGamepadState(GLFW_JOYSTICK_1, &gpState)) {
                std::array<bool, GamepadState::kMaxButtons> btns{};
                std::array<float, GamepadState::kMaxAxes> axes{};
                for (int i = 0; i < GamepadState::kMaxButtons; ++i) {
                    btns[static_cast<std::size_t>(i)] = (gpState.buttons[i] == GLFW_PRESS);
                }
                for (int i = 0; i < GamepadState::kMaxAxes; ++i) {
                    axes[static_cast<std::size_t>(i)] = gpState.axes[i];
                }
                m_input.SetGamepadState(true, btns, axes);
            } else {
                m_input.SetGamepadState(false, {}, {});
            }
        } else if (m_input.IsGamepadConnected()) {
            m_input.SetGamepadState(false, {}, {});
        }
    }
}

bool Window::ShouldClose() const {
    if (m_headless) return m_headlessShouldClose;
    if (!m_window) return false;
    return glfwWindowShouldClose(m_window) != 0;
}

void Window::RequestClose() {
    if (m_headless) {
        m_headlessShouldClose = true;
    } else if (m_window) {
        glfwSetWindowShouldClose(m_window, GLFW_TRUE);
    }
}

void Window::SetTitle(const std::string& title) {
    if (!m_headless && m_window) {
        glfwSetWindowTitle(m_window, title.c_str());
    }
}

void Window::SetCursorLocked(bool locked) {
    m_cursorLocked = locked;
    if (!m_headless && m_window) {
        glfwSetInputMode(m_window, GLFW_CURSOR, locked ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
        if (glfwRawMouseMotionSupported()) {
            glfwSetInputMode(m_window, GLFW_RAW_MOUSE_MOTION, locked ? GLFW_TRUE : GLFW_FALSE);
        }
        m_input.ResetMouseTracking();
    }
}

std::vector<std::string> Window::GetRequiredVulkanInstanceExtensions() {
    std::vector<std::string> result;
    if (!EnsureGlfwInit()) return result;
    std::uint32_t count = 0;
    const char** exts = glfwGetRequiredInstanceExtensions(&count);
    if (exts && count > 0) {
        result.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (exts[i]) result.emplace_back(exts[i]);
        }
    }
    ReleaseGlfw();
    return result;
}

} // namespace vipterra
