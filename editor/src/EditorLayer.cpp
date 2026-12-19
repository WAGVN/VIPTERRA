/**
 * @file EditorLayer.cpp
 * @brief VIPTERRA 专业 3D 编辑器 UI 层实现（DockSpace + 视口 + 3D Gizmo + Inspector + AI 控制台 + 导出）
 */

#include "vipterra/editor/EditorLayer.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/editor/GameExporter.h"

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vipterra::editor {

EditorLayer::~EditorLayer() {
    OnDetach();
}

void EditorLayer::ApplyEditorTheme() {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 5.0f;
    style.FrameRounding = 3.0f;
    style.GrabRounding = 3.0f;
    style.TabRounding = 3.0f;
    style.WindowBorderSize = 1.0f;
    style.FramePadding = ImVec2(6.0f, 4.0f);

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.11f, 0.12f, 0.14f, 1.00f);
    c[ImGuiCol_TitleBg]          = ImVec4(0.08f, 0.09f, 0.11f, 1.00f);
    c[ImGuiCol_TitleBgActive]    = ImVec4(0.14f, 0.16f, 0.20f, 1.00f);
    c[ImGuiCol_MenuBarBg]        = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.20f, 0.34f, 0.56f, 0.80f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.26f, 0.44f, 0.72f, 0.90f);
    c[ImGuiCol_HeaderActive]     = ImVec4(0.24f, 0.40f, 0.66f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.19f, 0.22f, 0.27f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.26f, 0.38f, 0.58f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.22f, 0.48f, 0.78f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.16f, 0.17f, 0.20f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.22f, 0.24f, 0.29f, 1.00f);
    c[ImGuiCol_Tab]              = ImVec4(0.12f, 0.14f, 0.17f, 1.00f);
    c[ImGuiCol_TabSelected]      = ImVec4(0.22f, 0.36f, 0.58f, 1.00f);
    c[ImGuiCol_DockingPreview]   = ImVec4(0.28f, 0.52f, 0.88f, 0.70f);
}

bool EditorLayer::OnAttach(EngineApp& app) {
    m_app = &app;

    // 无论是否为 Headless，始终注册 AI 原生 JSON-RPC 命令总线
    EditorStateRefs refs;
    refs.app = m_app;
    refs.gizmo = &m_gizmo;
    refs.undoStack = &m_undoStack;
    refs.selectedEntity = &m_selectedEntity;
    refs.editorCamera = &m_editorCameraOverride;
    refs.editorCamPos = &m_editorCamPos;
    refs.editorCamYaw = &m_editorCamYaw;
    refs.editorCamPitch = &m_editorCamPitch;
    m_commands.RegisterDefaults(refs);

    if (m_httpPortToStart > 0) {
        m_aiBridge.StartHttpServer(m_httpPortToStart);
    }

    // Headless 模式不初始化 ImGui / GLFW 界面，仅保留逻辑与 AI 自动化控制
    if (m_app->GetVulkan().IsHeadless()) {
        return true;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ApplyEditorTheme();

    ImGui_ImplGlfw_InitForOther(m_app->GetWindow().GetNativeHandle(), true);
    if (!m_imguiBackend.Initialize(m_app->GetVulkan().GetDevice(), m_app->GetVulkan().GetSwapChainFormat())) {
        VIPTERRA_LOG_ERROR("EditorLayer", "ImGuiNvrhiBackend 初始化失败");
        return false;
    }

    m_app->GetRenderer().GetSettings().drawGrid = true;
    m_imguiInitialized = true;
    return true;
}

void EditorLayer::OnDetach() {
    m_aiBridge.StopHttpServer();
    if (m_imguiInitialized) {
        m_imguiBackend.Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        m_imguiInitialized = false;
    }
    m_app = nullptr;
}

void EditorLayer::UpdateEditorCamera(float dt) {
    if (!m_app || m_isPlaying || !m_visible) return;
    auto& input = m_app->GetWindow().GetInput();

    // 右键按住时自由旋转与 WASD 漫游
    if (m_viewportHovered && input.IsMouseDown(MouseButton::Right)) {
        const Vec2 delta = input.GetMouseDelta();
        m_editorCamYaw += delta.x * 0.18f;
        m_editorCamPitch = std::clamp(m_editorCamPitch - delta.y * 0.18f, -89.0f, 89.0f);

        const float yawRad = glm::radians(m_editorCamYaw);
        const float pitchRad = glm::radians(m_editorCamPitch);
        const Vec3 front = glm::normalize(Vec3(
            std::cos(yawRad) * std::cos(pitchRad),
            std::sin(pitchRad),
            std::sin(yawRad) * std::cos(pitchRad)
        ));
        const Vec3 right = glm::normalize(glm::cross(front, Vec3(0, 1, 0)));
        const float speed = m_camMoveSpeed * (input.IsKeyDown(KeyCode::LeftShift) ? 2.5f : 1.0f) * dt;
        if (input.IsKeyDown(KeyCode::W)) m_editorCamPos += front * speed;
        if (input.IsKeyDown(KeyCode::S)) m_editorCamPos -= front * speed;
        if (input.IsKeyDown(KeyCode::A)) m_editorCamPos -= right * speed;
        if (input.IsKeyDown(KeyCode::D)) m_editorCamPos += right * speed;
        if (input.IsKeyDown(KeyCode::E)) m_editorCamPos.y += speed;
        if (input.IsKeyDown(KeyCode::Q)) m_editorCamPos.y -= speed;
    }
}

void EditorLayer::OnUpdate(float deltaTime) {
    if (!m_app) return;

    // 排空来自 AI HTTP 服务的异步指令
    m_aiBridge.PumpPendingRequests(m_commands);

    auto& input = m_app->GetWindow().GetInput();
    if (m_embeddedMode && input.IsKeyPressed(KeyCode::F1)) {
        m_visible = !m_visible;
    }

    if (!m_isPlaying && m_visible) {
        if (input.IsKeyPressed(KeyCode::W) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Translate);
        if (input.IsKeyPressed(KeyCode::E) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Rotate);
        if (input.IsKeyPressed(KeyCode::R) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Scale);
        if (input.IsKeyDown(KeyCode::LeftCtrl) && input.IsKeyPressed(KeyCode::Z)) m_undoStack.Undo();
        if (input.IsKeyDown(KeyCode::LeftCtrl) && input.IsKeyPressed(KeyCode::Y)) m_undoStack.Redo();
    }

    UpdateEditorCamera(deltaTime);
}

void EditorLayer::OnBeforeSceneRender(CameraViewOverride& outCameraOverride, DebugDraw& outDebugDraw) {
    if (!m_app) return;

    if (!m_isPlaying && m_visible) {
        const float yawRad = glm::radians(m_editorCamYaw);
        const float pitchRad = glm::radians(m_editorCamPitch);
        const Vec3 front = glm::normalize(Vec3(
            std::cos(yawRad) * std::cos(pitchRad),
            std::sin(pitchRad),
            std::sin(yawRad) * std::cos(pitchRad)
        ));
        const float aspect = std::max(0.01f, m_viewportSize.x / std::max(1.0f, m_viewportSize.y));
        m_editorCameraOverride.enabled = true;
        m_editorCameraOverride.position = m_editorCamPos;
        m_editorCameraOverride.view = glm::lookAtRH(m_editorCamPos, m_editorCamPos + front, Vec3(0, 1, 0));
        m_editorCameraOverride.proj = SceneRenderer::BuildVulkanPerspective(60.0f, aspect, 0.1f, 500.0f);
        outCameraOverride = m_editorCameraOverride;

        // 为选中实体绘制 3D 变换 Gizmo
        if (m_app->GetWorld().IsAlive(m_selectedEntity)) {
            auto* tf = m_app->GetWorld().GetComponent<TransformComponent>(m_selectedEntity);
            if (tf) {
                if (m_viewportHovered && m_viewportSize.x > 4.0f && m_viewportSize.y > 4.0f) {
                    const ImVec2 mp = ImGui::GetMousePos();
                    const Vec2 uv((mp.x - m_viewportMin.x) / m_viewportSize.x, (mp.y - m_viewportMin.y) / m_viewportSize.y);
                    const Ray ray = TransformGizmo::BuildPickingRay(uv, outCameraOverride.view, outCameraOverride.proj);
                    const bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
                    const bool pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                    const bool released = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
                    const bool finished = m_gizmo.UpdateInteraction(ray, down, pressed, released, *tf, outCameraOverride.position, &m_gizmoStartSnapshot);
                    if (finished) {
                        const TransformComponent before = m_gizmoStartSnapshot;
                        const TransformComponent after = *tf;
                        const Entity target = m_selectedEntity;
                        m_undoStack.Push({
                            "Gizmo Transform",
                            [this, target, before]() { if (m_app && m_app->GetWorld().IsAlive(target)) *m_app->GetWorld().GetComponent<TransformComponent>(target) = before; },
                            [this, target, after]()  { if (m_app && m_app->GetWorld().IsAlive(target)) *m_app->GetWorld().GetComponent<TransformComponent>(target) = after; }
                        });
                    }
                }
                m_gizmo.Draw(outDebugDraw, *tf, outCameraOverride.position);
            }
        }
    } else {
        m_editorCameraOverride.enabled = false;
        outCameraOverride.enabled = false;
    }
}

void EditorLayer::DrawMenuBar() {
    if (ImGui::BeginMenuBar()) {
        if (ImGui::BeginMenu("文件")) {
            if (ImGui::MenuItem("新建空白场景")) m_commands.Execute("scene.new");
            if (ImGui::MenuItem("保存当前场景")) m_commands.Execute("scene.save", { {"path", m_scenePathBuf} });
            if (ImGui::MenuItem("加载场景")) m_commands.Execute("scene.load", { {"path", m_scenePathBuf} });
            ImGui::Separator();
            if (ImGui::MenuItem("退出")) m_app->RequestQuit();
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("编辑")) {
            if (ImGui::MenuItem("撤销", "Ctrl+Z", false, m_undoStack.CanUndo())) m_undoStack.Undo();
            if (ImGui::MenuItem("重做", "Ctrl+Y", false, m_undoStack.CanRedo())) m_undoStack.Redo();
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("创建")) {
            if (ImGui::MenuItem("空实体")) m_commands.Execute("entity.create", { {"name", "EmptyEntity"} });
            if (ImGui::MenuItem("立方体")) {
                m_commands.Execute("entity.create", { {"name", "Cube"}, {"components", { {"MeshRenderer", { {"primitive", 1} }} }} });
            }
            if (ImGui::MenuItem("球体")) {
                m_commands.Execute("entity.create", { {"name", "Sphere"}, {"components", { {"MeshRenderer", { {"primitive", 2} }} }} });
            }
            if (ImGui::MenuItem("方向光")) {
                m_commands.Execute("entity.create", { {"name", "DirectionalLight"}, {"components", { {"Light", { {"type", 0}, {"castShadows", true} }} }} });
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenuBar();
    }
}

void EditorLayer::DrawToolbar() {
    ImGui::Begin("工具栏", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoTitleBar);
    if (!m_isPlaying) {
        if (ImGui::Button("▶ 运行")) {
            m_app->CapturePlayModeSnapshot();
            m_isPlaying = true;
            m_isPaused = false;
        }
    } else {
        if (ImGui::Button(m_isPaused ? "▶ 继续" : "⏸ 暂停")) m_isPaused = !m_isPaused;
        ImGui::SameLine();
        if (ImGui::Button("■ 停止")) {
            m_isPlaying = false;
            m_isPaused = false;
            m_app->RestorePlayModeSnapshot();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("单步")) m_commands.Execute("sim.step", { {"frames", 1} });

    ImGui::SameLine();
    ImGui::TextUnformatted("|  Gizmo:");
    ImGui::SameLine();
    if (ImGui::RadioButton("平移(W)", m_gizmo.GetMode() == GizmoMode::Translate)) m_gizmo.SetMode(GizmoMode::Translate);
    ImGui::SameLine();
    if (ImGui::RadioButton("旋转(E)", m_gizmo.GetMode() == GizmoMode::Rotate)) m_gizmo.SetMode(GizmoMode::Rotate);
    ImGui::SameLine();
    if (ImGui::RadioButton("缩放(R)", m_gizmo.GetMode() == GizmoMode::Scale)) m_gizmo.SetMode(GizmoMode::Scale);

    ImGui::SameLine();
    bool snap = m_gizmo.IsSnapEnabled();
    if (ImGui::Checkbox("吸附", &snap)) m_gizmo.SetSnapEnabled(snap);

    ImGui::SameLine();
    if (ImGui::Button("导出发布游戏")) {
        ExportOptions opt;
        opt.gameName = m_app->GetConfig().project.name;
        opt.entryScene = m_app->GetActiveScenePath().empty() ? m_scenePathBuf : m_app->GetActiveScenePath();
        opt.outputDir = m_exportDirBuf;
        const auto rep = GameExporter::Export(opt);
        m_exportStatus = rep.message;
    }
    if (!m_exportStatus.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", m_exportStatus.c_str());
    }
    ImGui::End();
}

void EditorLayer::DrawHierarchyPanel() {
    ImGui::Begin("场景层级");
    auto& world = m_app->GetWorld();
    for (Entity e : world.GetAliveEntities()) {
        if (!world.GetParent(e).IsNull()) continue;
        std::function<void(Entity)> drawNode = [&](Entity node) {
            const auto* tag = world.GetComponent<TagComponent>(node);
            const std::string label = (tag ? tag->name : "Entity") + "##" + std::to_string(node.Pack());
            const auto children = world.GetChildren(node);
            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
            if (children.empty()) flags |= ImGuiTreeNodeFlags_Leaf;
            if (node == m_selectedEntity) flags |= ImGuiTreeNodeFlags_Selected;
            const bool opened = ImGui::TreeNodeEx(label.c_str(), flags);
            if (ImGui::IsItemClicked()) m_selectedEntity = node;
            if (opened) {
                for (Entity c : children) drawNode(c);
                ImGui::TreePop();
            }
        };
        drawNode(e);
    }
    ImGui::End();
}

void EditorLayer::DrawViewportPanel() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("3D 视口");
    m_viewportHovered = ImGui::IsWindowHovered();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x >= 64.0f && avail.y >= 64.0f) {
        m_viewportSize = Vec2(avail.x, avail.y);
        m_app->GetRenderer().Resize(static_cast<std::uint32_t>(avail.x), static_cast<std::uint32_t>(avail.y));
    }
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    m_viewportMin = Vec2(cursor.x, cursor.y);
    ImTextureID texId = m_imguiBackend.RegisterTexture(m_app->GetRenderer().GetOutputTexture().Get());
    ImGui::Image(texId, ImVec2(m_viewportSize.x, m_viewportSize.y));
    ImGui::End();
    ImGui::PopStyleVar();
}

void EditorLayer::DrawInspectorPanel() {
    ImGui::Begin("检视器");
    auto& world = m_app->GetWorld();
    if (!world.IsAlive(m_selectedEntity)) {
        ImGui::TextDisabled("请选择场景中的实体");
        ImGui::End();
        return;
    }

    if (auto* tag = world.GetComponent<TagComponent>(m_selectedEntity)) {
        char nameBuf[128]{};
        std::strncpy(nameBuf, tag->name.c_str(), sizeof(nameBuf) - 1);
        if (ImGui::InputText("名称", nameBuf, sizeof(nameBuf))) tag->name = nameBuf;
        ImGui::Checkbox("启用", &tag->active);
    }

    if (auto* tf = world.GetComponent<TransformComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::DragFloat3("位置", &tf->position.x, 0.05f)) tf->dirty = true;
            Vec3 euler = tf->GetEulerDegrees();
            if (ImGui::DragFloat3("旋转(°)", &euler.x, 0.5f)) tf->SetEulerDegrees(euler);
            if (ImGui::DragFloat3("缩放", &tf->scale.x, 0.05f, 0.01f, 100.0f)) tf->dirty = true;
        }
    }

    if (auto* mr = world.GetComponent<MeshRendererComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("MeshRenderer (PBR)", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Checkbox("可见", &mr->visible);
            ImGui::Checkbox("投射阴影", &mr->castShadows);
            ImGui::Checkbox("接收阴影", &mr->receiveShadows);
            ImGui::ColorEdit4("BaseColor", &mr->material.baseColorFactor.x);
            ImGui::SliderFloat("金属度", &mr->material.metallicFactor, 0.0f, 1.0f);
            ImGui::SliderFloat("粗糙度", &mr->material.roughnessFactor, 0.04f, 1.0f);
            ImGui::ColorEdit3("自发光", &mr->material.emissiveFactor.x);
        }
    }

    if (auto* lt = world.GetComponent<LightComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("Light", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::ColorEdit3("颜色", &lt->color.x);
            ImGui::DragFloat("强度", &lt->intensity, 0.1f, 0.0f, 100.0f);
            ImGui::DragFloat("范围", &lt->range, 0.5f, 0.5f, 200.0f);
            ImGui::Checkbox("软阴影", &lt->castShadows);
        }
    }

    if (auto* rb = world.GetComponent<RigidBodyComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("RigidBody")) {
            int mt = static_cast<int>(rb->motionType);
            const char* items[] = { "Static", "Dynamic", "Kinematic" };
            if (ImGui::Combo("运动类型", &mt, items, 3)) rb->motionType = static_cast<BodyMotionType>(mt);
            ImGui::DragFloat("质量", &rb->mass, 0.1f, 0.01f, 1000.0f);
            ImGui::SliderFloat("摩擦", &rb->friction, 0.0f, 2.0f);
            ImGui::SliderFloat("弹性", &rb->restitution, 0.0f, 1.0f);
            ImGui::Checkbox("重力", &rb->useGravity);
        }
    }
    ImGui::End();
}

void EditorLayer::DrawRenderSettingsPanel() {
    ImGui::Begin("渲染与资产");
    auto& s = m_app->GetRenderer().GetSettings();
    const auto& st = m_app->GetRenderer().GetStats();
    ImGui::Text("DrawCalls: %u | 三角形: %u", st.drawCalls, st.triangleCount);
    ImGui::Separator();
    ImGui::Checkbox("软阴影贴图", &s.enableShadows);
    ImGui::Checkbox("SSAO 环境遮蔽", &s.enableSSAO);
    ImGui::SliderFloat("SSAO 强度", &s.ssaoStrength, 0.0f, 1.5f);
    ImGui::Checkbox("IBL 图像照明", &s.enableIBL);
    ImGui::SliderFloat("IBL 强度", &s.iblIntensity, 0.0f, 3.0f);
    ImGui::Checkbox("天空盒", &s.drawSkybox);
    ImGui::Checkbox("显示网格", &s.drawGrid);
    ImGui::Checkbox("显示碰撞体", &s.drawColliders);
    ImGui::SliderFloat("曝光", &s.exposure, 0.1f, 4.0f);
    int mode = static_cast<int>(s.tonemapMode);
    const char* modes[] = { "ACES Filmic", "Reinhard", "Neutral" };
    if (ImGui::Combo("色调映射", &mode, modes, 3)) s.tonemapMode = static_cast<TonemapMode>(mode);

    ImGui::Separator();
    ImGui::InputText("glTF 路径", m_gltfPathBuf, sizeof(m_gltfPathBuf));
    if (ImGui::Button("导入 glTF")) m_commands.Execute("asset.import_gltf", { {"path", m_gltfPathBuf} });
    ImGui::InputText("HDRI 路径", m_hdriPathBuf, sizeof(m_hdriPathBuf));
    if (ImGui::Button("加载 HDRI")) m_commands.Execute("asset.load_hdri", { {"path", m_hdriPathBuf} });
    ImGui::InputText("导出目录", m_exportDirBuf, sizeof(m_exportDirBuf));
    ImGui::End();
}

void EditorLayer::DrawConsoleAndAiPanel() {
    ImGui::Begin("控制台与 AI 指令");
    ImGui::InputTextMultiline("JSON-RPC", m_aiRpcBuf, sizeof(m_aiRpcBuf), ImVec2(-1, 56));
    if (ImGui::Button("执行 AI 指令")) {
        try {
            const Json req = Json::parse(m_aiRpcBuf);
            m_aiLastOutput = m_commands.HandleJsonRpc(req).dump(2);
        } catch (const std::exception& ex) {
            m_aiLastOutput = std::string("JSON 解析失败: ") + ex.what();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("查看能力 Schema")) {
        m_aiLastOutput = m_commands.DescribeCapabilities().dump(2);
    }
    if (!m_aiLastOutput.empty()) {
        ImGui::TextWrapped("%s", m_aiLastOutput.c_str());
    }
    ImGui::Separator();
    ImGui::BeginChild("LogScroll");
    for (const auto& entry : Logger::Instance().GetHistory()) {
        ImVec4 col(0.82f, 0.84f, 0.88f, 1.0f);
        if (entry.level == LogLevel::Warn) col = ImVec4(0.95f, 0.78f, 0.25f, 1.0f);
        else if (entry.level == LogLevel::Error) col = ImVec4(0.95f, 0.35f, 0.35f, 1.0f);
        ImGui::TextColored(col, "[%s][%s] %s", Logger::LevelToString(entry.level), entry.category.c_str(), entry.message.c_str());
    }
    ImGui::EndChild();
    ImGui::End();
}

void EditorLayer::OnRenderUI(nvrhi::ITexture* backBuffer) {
    if (!m_imguiInitialized || !backBuffer || !m_visible) return;

    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGuiWindowFlags flags = ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking |
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
    ImGui::Begin("VIPTERRA_DockHost", nullptr, flags);
    ImGui::PopStyleVar(2);

    ImGuiID dockId = ImGui::GetID("VIPTERRA_MainDock");
    ImGui::DockSpace(dockId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_None);
    DrawMenuBar();
    ImGui::End();

    DrawToolbar();
    DrawHierarchyPanel();
    DrawViewportPanel();
    DrawInspectorPanel();
    DrawRenderSettingsPanel();
    DrawConsoleAndAiPanel();

    ImGui::Render();
    m_imguiBackend.RenderDrawData(ImGui::GetDrawData(), backBuffer);
}

} // namespace vipterra::editor
