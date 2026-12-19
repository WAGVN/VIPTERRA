#pragma once
/**
 * @file EditorLayer.h
 * @brief VIPTERRA 完整 3D 编辑器层（支持独立运行或以 F1 开关嵌入开发态运行时）
 */

#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/ImGuiNvrhiBackend.h"
#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#include "vipterra/runtime/EngineApp.h"

#include <string>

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
    bool ShouldSimulateGame() const override { return m_isPlaying && !m_isPaused; }
    bool ShouldRenderDirectlyToBackBuffer() const override { return m_embeddedMode && !m_visible; }

    EditorCommandRegistry& GetCommandRegistry() noexcept { return m_commands; }
    TransformGizmo& GetGizmo() noexcept { return m_gizmo; }
    UndoRedoStack& GetUndoStack() noexcept { return m_undoStack; }

private:
    void DrawMenuBar();
    void DrawToolbar();
    void DrawHierarchyPanel();
    void DrawViewportPanel();
    void DrawInspectorPanel();
    void DrawRenderSettingsPanel();
    void DrawConsoleAndAiPanel();
    void UpdateEditorCamera(float dt);
    void ApplyEditorTheme();

    EngineApp* m_app = nullptr;
    ImGuiNvrhiBackend m_imguiBackend;
    TransformGizmo m_gizmo;
    UndoRedoStack m_undoStack;
    EditorCommandRegistry m_commands;
    AiAutomationBridge m_aiBridge;

    bool m_embeddedMode = false;
    bool m_visible = true;
    bool m_imguiInitialized = false;
    int m_httpPortToStart = 0;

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
    Vec2 m_viewportMin{0.0f};
    bool m_viewportHovered = false;
    TransformComponent m_gizmoStartSnapshot;

    // UI 输入缓冲
    char m_scenePathBuf[256] = "assets/scenes/integration_showcase.vscene";
    char m_gltfPathBuf[256] = "assets/models/pbr_showcase_orb.glb";
    char m_hdriPathBuf[256] = "assets/hdri/studio_small_08_1k.hdr";
    char m_exportDirBuf[256] = "export_test";
    char m_aiRpcBuf[1024] = "{\"method\":\"scene.summary\",\"params\":{}}";
    std::string m_aiLastOutput;
    std::string m_exportStatus;
};

} // namespace vipterra::editor
