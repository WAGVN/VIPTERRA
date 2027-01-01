#pragma once
/**
 * @file Window.h
 * @brief GLFW 跨平台窗口与 Vulkan Surface 抽象
 * @details 支持常规窗口模式与 Headless 无窗口模式（供无显示器 CI 与 AI 批量离线渲染使用）
 */

#include "vipterra/platform/Input.h"

#include <functional>
#include <string>
#include <vector>

struct GLFWwindow;

namespace vipterra {

struct WindowConfig {
    std::string title = "VIPTERRA 3D Engine";
    int width = 1280;
    int height = 720;
    bool resizable = true;
    bool headless = false;
    bool vsync = true;
};

class Window {
public:
    Window() = default;
    ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    bool Initialize(const WindowConfig& config);
    void Shutdown();

    void PollEvents();
    bool ShouldClose() const;
    void RequestClose();

    bool IsHeadless() const noexcept { return m_headless; }
    bool IsMinimized() const noexcept { return m_minimized || m_width <= 0 || m_height <= 0; }
    int GetWidth() const noexcept { return m_width; }
    int GetHeight() const noexcept { return m_height; }
    int GetWindowWidth() const noexcept { return m_windowWidth; }
    int GetWindowHeight() const noexcept { return m_windowHeight; }
    bool WasResized() const noexcept { return m_resized; }
    void ClearResizedFlag() noexcept { m_resized = false; }

    void SetTitle(const std::string& title);

    /// FPS / TPS 鼠标锁定（启用时隐藏指针并使用原始鼠标增量）
    void SetCursorLocked(bool locked);
    bool IsCursorLocked() const noexcept { return m_cursorLocked; }

    Input& GetInput() noexcept { return m_input; }
    const Input& GetInput() const noexcept { return m_input; }

    GLFWwindow* GetNativeHandle() const noexcept { return m_window; }

    /// 查询 GLFW 创建 Vulkan Surface 所需的实例扩展列表（返回拷贝，避免 glfwTerminate 后悬空）
    static std::vector<std::string> GetRequiredVulkanInstanceExtensions();

private:
    GLFWwindow* m_window = nullptr;
    Input m_input;
    int m_width = 1280;
    int m_height = 720;
    int m_windowWidth = 1280;
    int m_windowHeight = 720;
    bool m_headless = false;
    bool m_headlessShouldClose = false;
    bool m_resized = false;
    bool m_minimized = false;
    bool m_cursorLocked = false;
};

} // namespace vipterra
