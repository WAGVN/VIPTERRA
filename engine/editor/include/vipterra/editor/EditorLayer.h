#pragma once
/**
 * @file EditorLayer.h
 * @brief VIPTERRA 完整 3D 编辑器层（支持独立运行或以 F1 开关嵌入开发态运行时）
 */

#include "vipterra/core/Log.h"
#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/ImGuiNvrhiBackend.h"
#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#include "vipterra/runtime/EngineApp.h"

#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

struct ImGuiContext;

namespace vipterra::editor {

class EditorLayer final : public IEngineOverlay {
public:
    EditorLayer() = default;
    ~EditorLayer() override;

    void SetEmbeddedMode(bool embedded) noexcept { m_embeddedMode = embedded; }
    void SetVisible(bool visible) noexcept { m_visible = visible; }
    bool IsVisible() const noexcept { return m_visible; }

    void EnableHttpBridge(int port) { m_httpPortToStart = port; }

    // ---------------- IEngineOverlay 接口实现 ----------------
    bool OnAttach(EngineApp& app) override;
    void OnDetach() override;
    void OnUpdate(float deltaTime) override;
    void OnBeforeSceneRender(CameraViewOverride& outCameraOverride, DebugDraw& outDebugDraw) override;
    void OnRenderUI(nvrhi::ITexture* backBuffer) override;
    void OnBeforeSwapChainResize() override {
        m_imguiBackend.ClearFramebufferCache();
        m_imguiBackend.ClearTextureBindingCache();
    }
    bool ShouldSimulateGame() const override { return m_isPlaying && !m_isPaused; }
    bool ShouldRenderDirectlyToBackBuffer() const override { return m_embeddedMode && !m_visible; }

    EditorCommandRegistry& GetCommandRegistry() noexcept { return m_commands; }
    TransformGizmo& GetGizmo() noexcept { return m_gizmo; }
    UndoRedoStack& GetUndoStack() noexcept { return m_undoStack; }
    const ImGuiNvrhiBackend& GetImGuiBackend() const noexcept { return m_imguiBackend; }

    /// 跨平台查找可用中文字体（优先项目自定义 assets/fonts/，其次探测系统自带无衬线中文字体）
    static std::string FindChineseFontPath(const std::string& customFontPath = {});

    /// 为指定 ImGuiIO 加载中文字体并构建包含完整中文与常用符号的字形图集
    static bool LoadChineseFont(ImGuiIO& io, float fontSizePx = 18.0f, const std::string& customFontPath = {});

    /// 获取当前已加载的中文字体路径（若回退默认 ASCII 字体则为空）
    const std::string& GetLoadedFontPath() const noexcept { return m_loadedFontPath; }
    bool IsChineseFontLoaded() const noexcept { return !m_loadedFontPath.empty(); }

    /// 将完整编辑器界面绘制到当前 ImGui 帧（同时供窗口模式与离屏 UI 视觉验证复用）
    void BuildEditorUi();

    /// 应用 VIPTERRA 暗色工业风编辑器主题
    static void ApplyEditorTheme();

private:
    void BuildDefaultDockLayout(unsigned int dockId);
    void DrawMenuBar();
    void DrawToolbar();
    void DrawHierarchyPanel();
    void DrawViewportPanel();
    void DrawInspectorPanel();
    void DrawRenderSettingsPanel();
    void DrawConsoleAndAiPanel();
    void UpdateEditorCamera(float dt);

    EngineApp* m_app = nullptr;
    ImGuiNvrhiBackend m_imguiBackend;
    TransformGizmo m_gizmo;
    UndoRedoStack m_undoStack;
    EditorCommandRegistry m_commands;
    AiAutomationBridge m_aiBridge;

    bool m_embeddedMode = false;
    bool m_visible = true;
    bool m_imguiInitialized = false;
    bool m_usingGlfw = false;
    bool m_dockLayoutInitialized = false;
    ImGuiContext* m_imguiContext = nullptr;
    int m_httpPortToStart = 0;
    float m_dpiScale = 1.0f;
    std::string m_loadedFontPath;

    // 各面板显示开关（可通过菜单栏“视图”控制）
    bool m_showHierarchy = true;
    bool m_showInspector = true;
    bool m_showRenderPanel = true;
    bool m_showConsole = true;

    bool m_isPlaying = false;
    bool m_isPaused = false;
    Entity m_selectedEntity = Entity::Null();

    // 编辑器自由漫游相机状态
    CameraViewOverride m_editorCameraOverride;
    Vec3 m_editorCamPos{3.2f, 2.8f, 6.2f};
    float m_editorCamYaw = -115.0f;
    float m_editorCamPitch = -18.0f;
    float m_camMoveSpeed = 6.0f;

    // 视口交互状态
    Vec2 m_viewportSize{1280.0f, 720.0f};
    Vec2 m_pendingViewportSize{0.0f, 0.0f};
    Vec2 m_viewportMin{0.0f};
    bool m_viewportHovered = false;
    TransformComponent m_gizmoStartSnapshot;

    // UI 输入缓冲与面板增量缓存
    struct HierarchyRow {
        Entity entity = Entity::Null();
        int depth = 0;
        bool hasChildren = false;
        bool expanded = false;
    };
    std::vector<HierarchyRow> m_hierarchyRows;
    std::unordered_set<std::uint64_t> m_expandedEntities;
    std::uint64_t m_hierarchyWorldVersion = 0;
    bool m_hierarchyForceRebuild = true;

    std::deque<LogEntry> m_consoleLogs;
    std::uint64_t m_lastLogSeq = 0;
    int m_consoleLevelFilter = 0; // 0=全部, 1=Info+, 2=Warn+, 3=Error
    std::string m_imguiIniPath;

    char m_scenePathBuf[256] = "scenes/main.vscene";
    char m_gltfPathBuf[256] = "assets/models/character.glb";
    char m_hdriPathBuf[256] = "";
    char m_exportDirBuf[256] = "export_test";
    char m_aiRpcBuf[1024] = "{\"method\":\"scene.summary\",\"params\":{}}";
    std::string m_aiLastOutput;
    std::string m_exportStatus;
};

} // namespace vipterra::editor
