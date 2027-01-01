/**
 * @file EditorLayer.cpp
 * @brief VIPTERRA 专业 3D 编辑器 UI 层实现（中文字体 + 自动 DockSpace 布局 + 3D 视口/Gizmo + 全组件 Inspector + AI 控制台 + 导出）
 */

#include "vipterra/editor/EditorLayer.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/editor/GameExporter.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <vector>

namespace vipterra::editor {

EditorLayer::~EditorLayer() {
    OnDetach();
}

std::string EditorLayer::FindChineseFontPath(const std::string& customFontPath) {
    // 1. 优先尝试调用方显式指定或项目内置的自定义字体（确保跨平台分发风格统一）
    std::vector<std::string> candidates;
    if (!customFontPath.empty()) {
        candidates.push_back(FileSystem::ResolveAssetPath(customFontPath));
    }
    candidates.push_back(FileSystem::ResolveAssetPath("assets/fonts/NotoSansSC-Regular.ttf"));
    candidates.push_back(FileSystem::ResolveAssetPath("assets/fonts/NotoSansSC-Regular.otf"));
    candidates.push_back(FileSystem::ResolveAssetPath("assets/fonts/editor_ui.ttf"));
    candidates.push_back(FileSystem::ResolveAssetPath("assets/fonts/editor_ui.ttc"));

    // 2. 自动探测各操作系统自带的高质量无衬线中文字体
#if defined(_WIN32)
    candidates.push_back("C:/Windows/Fonts/msyh.ttc");    // 微软雅黑（Windows 10/11 默认）
    candidates.push_back("C:/Windows/Fonts/msyh.ttf");
    candidates.push_back("C:/Windows/Fonts/Deng.ttf");    // 等线
    candidates.push_back("C:/Windows/Fonts/simhei.ttf");  // 黑体
    candidates.push_back("C:/Windows/Fonts/simsun.ttc");  // 宋体
#elif defined(__APPLE__)
    candidates.push_back("/System/Library/Fonts/PingFang.ttc");
    candidates.push_back("/System/Library/Fonts/STHeiti Medium.ttc");
    candidates.push_back("/System/Library/Fonts/Hiragino Sans GB.ttc");
    candidates.push_back("/Library/Fonts/Arial Unicode.ttf");
#else
    candidates.push_back("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc");
    candidates.push_back("/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc");
    candidates.push_back("/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc");
    candidates.push_back("/usr/share/fonts/truetype/wqy/wqy-microhei.ttc");
    candidates.push_back("/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc");
    candidates.push_back("/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf");
#endif

    for (const auto& path : candidates) {
        if (!path.empty() && FileSystem::Exists(path)) {
            return FileSystem::NormalizePath(path);
        }
    }
    return {};
}

bool EditorLayer::LoadChineseFont(ImGuiIO& io, float fontSizePx, const std::string& customFontPath) {
    const std::string fontPath = FindChineseFontPath(customFontPath);
    if (fontPath.empty()) {
        VIPTERRA_LOG_WARN("EditorLayer", "No CJK font found in system or assets/fonts/, falling back to default ASCII font");
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }

    std::ifstream ifs(fs::u8path(fontPath), std::ios::in | std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        VIPTERRA_LOG_WARN("EditorLayer", "Failed to read CJK font file: ", fontPath);
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }
    const auto fileSizePos = ifs.tellg();
    if (fileSizePos <= 100) {
        VIPTERRA_LOG_WARN("EditorLayer", "Invalid/truncated CJK font file: ", fontPath);
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }
    const std::size_t fileSize = static_cast<std::size_t>(fileSizePos);
    ifs.seekg(0, std::ios::beg);

    // 直接读入 IM_ALLOC 缓冲区交由 ImGui 接管，消除中间 vector 二次内存拷贝
    void* ownedData = IM_ALLOC(fileSize);
    if (!ownedData || !ifs.read(static_cast<char*>(ownedData), static_cast<std::streamsize>(fileSize))) {
        if (ownedData) IM_FREE(ownedData);
        VIPTERRA_LOG_WARN("EditorLayer", "Failed to stream CJK font file: ", fontPath);
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }

    // 组合完整中文字符集并持久缓存，防止后续图集重建时引用悬空字形表
    static const std::vector<ImWchar> s_cjkRanges = [&]() {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
        builder.AddText("°±×÷•—…【】《》“”‘’（）、，。：；？！");
        ImVector<ImWchar> tmp;
        builder.BuildRanges(&tmp);
        return std::vector<ImWchar>(tmp.Data, tmp.Data + tmp.Size);
    }();

    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = true;
    cfg.OversampleH = 1; // 1x1 + PixelSnapH 对中文字体更锐利，同时大幅减小图集显存占用
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;
    cfg.FontNo = 0;

    ImFont* font = io.Fonts->AddFontFromMemoryTTF(ownedData, static_cast<int>(fileSize), fontSizePx, &cfg, s_cjkRanges.data());
    if (!font) {
        VIPTERRA_LOG_ERROR("EditorLayer", "ImGui failed to parse CJK font: ", fontPath);
        io.Fonts->Clear();
        io.FontDefault = nullptr;
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }

    io.FontDefault = font;
    if (!io.Fonts->Build()) {
        VIPTERRA_LOG_ERROR("EditorLayer", "Failed to build CJK font atlas");
        io.Fonts->Clear();
        io.FontDefault = nullptr;
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        return false;
    }

    VIPTERRA_LOG_INFO("EditorLayer", "Loaded editor CJK font: ", fontPath,
                      " (size=", fontSizePx, "px, atlas=", io.Fonts->TexWidth, "x", io.Fonts->TexHeight, ")");
    return true;
}

void EditorLayer::ApplyEditorTheme() {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 5.0f;
    style.FrameRounding = 3.0f;
    style.GrabRounding = 3.0f;
    style.TabRounding = 3.0f;
    style.WindowBorderSize = 1.0f;
    style.FramePadding = ImVec2(6.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 5.0f);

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
    c[ImGuiCol_Text]             = ImVec4(0.92f, 0.94f, 0.97f, 1.00f);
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
    refs.isPlaying = &m_isPlaying;
    refs.isPaused = &m_isPaused;
    m_commands.RegisterDefaults(refs);

    if (m_httpPortToStart > 0) {
        m_aiBridge.StartHttpServer(m_httpPortToStart);
    }

    // Headless 模式同样允许初始化 ImGui 离线图集，以便 --headless / 自动化测试可离屏渲染编辑器界面
    IMGUI_CHECKVERSION();
    m_imguiContext = ImGui::CreateContext();
    ImGui::SetCurrentContext(m_imguiContext);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (m_app->GetVulkan().IsHeadless()) {
        io.IniFilename = nullptr;
    } else {
        const std::string exeDir = FileSystem::GetExecutableDirectory();
        m_imguiIniPath = exeDir.empty() ? std::string("vipterra_imgui.ini") : (exeDir + "/vipterra_imgui.ini");
        io.IniFilename = m_imguiIniPath.c_str();
    }
    io.DisplaySize = ImVec2(
        static_cast<float>(std::max(1, m_app->GetWindow().GetWidth())),
        static_cast<float>(std::max(1, m_app->GetWindow().GetHeight()))
    );
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    // 根据系统 DPI 缩放系数自动调整中文字号与控件尺寸
    m_dpiScale = 1.0f;
    m_usingGlfw = !m_app->GetVulkan().IsHeadless() && (m_app->GetWindow().GetNativeHandle() != nullptr);
    if (m_usingGlfw) {
        float xscale = 1.0f, yscale = 1.0f;
        glfwGetWindowContentScale(m_app->GetWindow().GetNativeHandle(), &xscale, &yscale);
        m_dpiScale = std::clamp(std::max(xscale, yscale), 1.0f, 2.0f);
    }

    ApplyEditorTheme();
    if (m_dpiScale > 1.01f) {
        ImGui::GetStyle().ScaleAllSizes(m_dpiScale);
    }

    // 关键：必须在 ImGuiNvrhiBackend::Initialize 上传字体纹理之前加载中文字体
    const std::string foundFont = FindChineseFontPath();
    if (LoadChineseFont(io, std::round(17.0f * m_dpiScale), foundFont)) {
        m_loadedFontPath = foundFont;
    }

    if (m_usingGlfw) {
        ImGui_ImplGlfw_InitForOther(m_app->GetWindow().GetNativeHandle(), true);
    }
    if (!m_imguiBackend.Initialize(m_app->GetVulkan().GetDevice(), m_app->GetVulkan().GetSwapChainFormat())) {
        VIPTERRA_LOG_ERROR("EditorLayer", "ImGuiNvrhiBackend initialization failed");
        if (m_usingGlfw) {
            ImGui_ImplGlfw_Shutdown();
            m_usingGlfw = false;
        }
        if (m_imguiContext) {
            ImGui::DestroyContext(m_imguiContext);
            m_imguiContext = nullptr;
        }
        m_aiBridge.StopHttpServer();
        m_loadedFontPath.clear();
        m_app = nullptr;
        return false;
    }

    m_app->GetRenderer().GetSettings().drawGrid = true;
    m_dockLayoutInitialized = false;
    m_imguiInitialized = true;
    return true;
}

void EditorLayer::OnDetach() {
    m_aiBridge.StopHttpServer();
    if (m_imguiInitialized) {
        if (m_imguiContext) {
            ImGui::SetCurrentContext(m_imguiContext);
        }
        m_imguiBackend.Shutdown();
        if (m_usingGlfw) {
            ImGui_ImplGlfw_Shutdown();
        }
        if (m_imguiContext) {
            ImGui::DestroyContext(m_imguiContext);
            m_imguiContext = nullptr;
        }
        m_imguiInitialized = false;
        m_usingGlfw = false;
    }
    m_loadedFontPath.clear();
    m_app = nullptr;
}

void EditorLayer::UpdateEditorCamera(float dt) {
    if (!m_app || m_isPlaying || !m_visible) return;
    auto& input = m_app->GetWindow().GetInput();

    // 右键按住时自由旋转与 WASD/QE 漫游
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

    m_aiBridge.PumpPendingRequests(m_commands);

    auto& input = m_app->GetWindow().GetInput();
    if (m_embeddedMode && input.IsKeyPressed(KeyCode::F1)) {
        m_visible = !m_visible;
    }

    if (!m_isPlaying && m_visible) {
        if (m_imguiContext) {
            ImGui::SetCurrentContext(m_imguiContext);
        }
        const bool wantTextInput = (ImGui::GetCurrentContext() != nullptr) && ImGui::GetIO().WantTextInput;
        if (!wantTextInput) {
            if (input.IsKeyPressed(KeyCode::W) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Translate);
            if (input.IsKeyPressed(KeyCode::E) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Rotate);
            if (input.IsKeyPressed(KeyCode::R) && !input.IsMouseDown(MouseButton::Right)) m_gizmo.SetMode(GizmoMode::Scale);
            if (input.IsKeyDown(KeyCode::LeftCtrl) && input.IsKeyPressed(KeyCode::Z)) m_undoStack.Undo();
            if (input.IsKeyDown(KeyCode::LeftCtrl) && input.IsKeyPressed(KeyCode::Y)) m_undoStack.Redo();
        }
    }

    UpdateEditorCamera(deltaTime);
}

void EditorLayer::OnBeforeSceneRender(CameraViewOverride& outCameraOverride, DebugDraw& outDebugDraw) {
    if (!m_app) return;

    // 延迟到场景渲染前统一应用视口尺寸变更，避免拖拽面板边界时出现单帧黑屏闪烁
    if (m_pendingViewportSize.x >= 64.0f && m_pendingViewportSize.y >= 64.0f) {
        m_viewportSize = m_pendingViewportSize;
        nvrhi::ITexture* oldOutputTex = m_app->GetRenderer().GetOutputTexture().Get();
        m_app->GetRenderer().Resize(
            static_cast<std::uint32_t>(m_viewportSize.x),
            static_cast<std::uint32_t>(m_viewportSize.y)
        );
        nvrhi::ITexture* newOutputTex = m_app->GetRenderer().GetOutputTexture().Get();
        if (oldOutputTex && oldOutputTex != newOutputTex) {
            m_imguiBackend.UnregisterTexture(oldOutputTex);
        }
        m_pendingViewportSize = Vec2(0.0f);
    }

    if (!m_isPlaying && m_visible) {
        if (m_imguiContext) {
            ImGui::SetCurrentContext(m_imguiContext);
        }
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

        if (m_app->GetWorld().IsAlive(m_selectedEntity)) {
            auto* tf = m_app->GetWorld().GetComponent<TransformComponent>(m_selectedEntity);
            if (tf) {
                Mat4 parentWorld(1.0f);
                const Entity parentEnt = m_app->GetWorld().GetParent(m_selectedEntity);
                if (m_app->GetWorld().IsAlive(parentEnt)) {
                    if (const auto* pTf = m_app->GetWorld().GetComponent<TransformComponent>(parentEnt)) {
                        parentWorld = pTf->worldMatrix;
                    }
                }
                if ((m_viewportHovered || m_gizmo.IsDragging()) && m_viewportSize.x > 4.0f && m_viewportSize.y > 4.0f) {
                    const ImVec2 mp = ImGui::GetMousePos();
                    const Vec2 uv((mp.x - m_viewportMin.x) / m_viewportSize.x, (mp.y - m_viewportMin.y) / m_viewportSize.y);
                    const Ray ray = TransformGizmo::BuildPickingRay(uv, outCameraOverride.view, outCameraOverride.proj);
                    const bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
                    const bool pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                    const bool released = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
                    const bool finished = m_gizmo.UpdateInteraction(ray, down, pressed, released, *tf, outCameraOverride.position, &m_gizmoStartSnapshot, parentWorld);
                    if (m_gizmo.IsDragging() || finished) {
                        TransformSystem::UpdateSubtree(m_app->GetWorld(), m_selectedEntity);
                        tf = m_app->GetWorld().GetComponent<TransformComponent>(m_selectedEntity);
                    }
                    if (finished && tf) {
                        const Vec3 bPos = m_gizmoStartSnapshot.position;
                        const Quat bRot = m_gizmoStartSnapshot.rotation;
                        const Vec3 bScale = m_gizmoStartSnapshot.scale;
                        const Vec3 aPos = tf->position;
                        const Quat aRot = tf->rotation;
                        const Vec3 aScale = tf->scale;
                        const Entity target = m_selectedEntity;
                        const auto* tag = m_app->GetWorld().GetComponent<TagComponent>(target);
                        const Uuid targetUuid = tag ? tag->uuid : Uuid{};
                        auto applySnap = [this, target, targetUuid](const Vec3& p, const Quat& r, const Vec3& s) {
                            if (!m_app) return;
                            auto& w = m_app->GetWorld();
                            Entity e = targetUuid.IsValid() ? w.FindEntityByUuid(targetUuid) : target;
                            if (!w.IsAlive(e)) return;
                            if (auto* t = w.GetComponent<TransformComponent>(e)) {
                                t->position = p;
                                t->rotation = r;
                                t->scale = s;
                                t->InvalidateLocalCache();
                                TransformSystem::UpdateSubtree(w, e);
                            }
                        };
                        m_undoStack.Push({
                            "Gizmo 变换",
                            [applySnap, bPos, bRot, bScale]() { applySnap(bPos, bRot, bScale); },
                            [applySnap, aPos, aRot, aScale]() { applySnap(aPos, aRot, aScale); }
                        });
                    }
                }
                if (tf) {
                    m_gizmo.Draw(outDebugDraw, *tf, outCameraOverride.position, parentWorld);
                }
            }
        }
    } else {
        m_editorCameraOverride.enabled = false;
        outCameraOverride.enabled = false;
    }
}

void EditorLayer::BuildDefaultDockLayout(unsigned int dockId) {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::DockBuilderRemoveNode(dockId);
    ImGui::DockBuilderAddNode(dockId, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockId, vp->WorkSize);

    // 顶部工具栏 -> 下方主区（左侧层级 + 中间视口 + 右侧检视器/渲染 + 底部控制台）
    ImGuiID dockMain = dockId;
    ImGuiID dockTop = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Up, 0.065f, nullptr, &dockMain);
    ImGuiID dockLeft = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Left, 0.19f, nullptr, &dockMain);
    ImGuiID dockRight = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.26f, nullptr, &dockMain);
    ImGuiID dockBottom = ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Down, 0.26f, nullptr, &dockMain);

    ImGui::DockBuilderDockWindow("工具栏", dockTop);
    ImGui::DockBuilderDockWindow("场景层级", dockLeft);
    ImGui::DockBuilderDockWindow("3D 视口", dockMain);
    ImGui::DockBuilderDockWindow("检视器", dockRight);
    ImGui::DockBuilderDockWindow("渲染与资产", dockRight);
    ImGui::DockBuilderDockWindow("控制台与 AI 指令", dockBottom);

    if (ImGuiDockNode* topNode = ImGui::DockBuilderGetNode(dockTop)) {
        topNode->LocalFlags |= ImGuiDockNodeFlags_NoTabBar;
    }
    ImGui::DockBuilderFinish(dockId);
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
            if (ImGui::MenuItem("平面")) {
                m_commands.Execute("entity.create", { {"name", "Plane"}, {"components", { {"MeshRenderer", { {"primitive", 3} }} }} });
            }
            if (ImGui::MenuItem("方向光")) {
                m_commands.Execute("entity.create", { {"name", "DirectionalLight"}, {"components", { {"Light", { {"type", 0}, {"castShadows", true} }} }} });
            }
            if (ImGui::MenuItem("点光源")) {
                m_commands.Execute("entity.create", { {"name", "PointLight"}, {"components", { {"Light", { {"type", 1}, {"intensity", 5.0} }} }} });
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("视图")) {
            ImGui::MenuItem("场景层级", nullptr, &m_showHierarchy);
            ImGui::MenuItem("检视器", nullptr, &m_showInspector);
            ImGui::MenuItem("渲染与资产", nullptr, &m_showRenderPanel);
            ImGui::MenuItem("控制台与 AI 指令", nullptr, &m_showConsole);
            ImGui::Separator();
            if (ImGui::MenuItem("重置默认布局")) m_dockLayoutInitialized = false;
            ImGui::EndMenu();
        }
        ImGui::EndMenuBar();
    }
}

void EditorLayer::DrawToolbar() {
    ImGui::Begin("工具栏", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoTitleBar);
    if (!m_isPlaying) {
        if (ImGui::Button("运行")) {
            m_app->CapturePlayModeSnapshot();
            m_isPlaying = true;
            m_isPaused = false;
        }
    } else {
        if (ImGui::Button(m_isPaused ? "继续" : "暂停")) m_isPaused = !m_isPaused;
        ImGui::SameLine();
        if (ImGui::Button("停止")) {
            m_isPlaying = false;
            m_isPaused = false;
            m_app->RestorePlayModeSnapshot();
            m_undoStack.Clear();
            if (!m_app->GetWorld().IsAlive(m_selectedEntity)) {
                m_selectedEntity = Entity::Null();
            }
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("单步")) m_commands.Execute("sim.step", { {"frames", 1} });

    ImGui::SameLine();
    ImGui::TextUnformatted("|  变换工具:");
    ImGui::SameLine();
    if (ImGui::RadioButton("平移(W)", m_gizmo.GetMode() == GizmoMode::Translate)) m_gizmo.SetMode(GizmoMode::Translate);
    ImGui::SameLine();
    if (ImGui::RadioButton("旋转(E)", m_gizmo.GetMode() == GizmoMode::Rotate)) m_gizmo.SetMode(GizmoMode::Rotate);
    ImGui::SameLine();
    if (ImGui::RadioButton("缩放(R)", m_gizmo.GetMode() == GizmoMode::Scale)) m_gizmo.SetMode(GizmoMode::Scale);

    ImGui::SameLine();
    bool localSpace = (m_gizmo.GetSpace() == GizmoSpace::Local);
    if (ImGui::Checkbox("局部坐标", &localSpace)) {
        m_gizmo.SetSpace(localSpace ? GizmoSpace::Local : GizmoSpace::World);
    }

    ImGui::SameLine();
    bool snap = m_gizmo.IsSnapEnabled();
    if (ImGui::Checkbox("网格吸附", &snap)) m_gizmo.SetSnapEnabled(snap);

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
    if (!m_showHierarchy) return;
    ImGui::Begin("场景层级");
    auto& world = m_app->GetWorld();

    // 仅在场景结构版本变更或展开折叠状态变更时重建扁平显示表
    if (m_hierarchyForceRebuild || m_hierarchyWorldVersion != world.GetVersion()) {
        m_hierarchyRows.clear();
        std::function<void(Entity, int)> appendNode = [&](Entity node, int depth) {
            if (!world.IsAlive(node)) return;
            const auto& children = world.GetChildrenRaw(node);
            bool hasAliveChild = false;
            for (Entity c : children) {
                if (world.IsAlive(c)) {
                    hasAliveChild = true;
                    break;
                }
            }
            const bool expanded = hasAliveChild && (m_expandedEntities.count(node.Pack()) > 0);
            m_hierarchyRows.push_back(HierarchyRow{node, depth, hasAliveChild, expanded});
            if (expanded) {
                for (Entity c : children) {
                    appendNode(c, depth + 1);
                }
            }
        };

        for (Entity e : world.GetAliveEntities()) {
            if (world.GetParent(e).IsNull()) {
                appendNode(e, 0);
            }
        }
        m_hierarchyWorldVersion = world.GetVersion();
        m_hierarchyForceRebuild = false;
    }

    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(m_hierarchyRows.size()));
    while (clipper.Step()) {
        for (int rowIdx = clipper.DisplayStart; rowIdx < clipper.DisplayEnd; ++rowIdx) {
            const HierarchyRow& row = m_hierarchyRows[static_cast<std::size_t>(rowIdx)];
            const auto* tag = world.GetComponent<TagComponent>(row.entity);
            const char* name = tag ? tag->name.c_str() : "Entity";

            ImGui::PushID(static_cast<int>(row.entity.index));
            if (row.depth > 0) {
                ImGui::Indent(static_cast<float>(row.depth) * 14.0f);
            }

            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                                       ImGuiTreeNodeFlags_SpanAvailWidth |
                                       ImGuiTreeNodeFlags_NoTreePushOnOpen;
            if (!row.hasChildren) flags |= ImGuiTreeNodeFlags_Leaf;
            if (row.entity == m_selectedEntity) flags |= ImGuiTreeNodeFlags_Selected;
            ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
            ImGui::TreeNodeEx("##node", flags, "%s", name);

            if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
                m_selectedEntity = row.entity;
            }
            if (row.hasChildren && ImGui::IsItemToggledOpen()) {
                const std::uint64_t key = row.entity.Pack();
                if (row.expanded) {
                    m_expandedEntities.erase(key);
                } else {
                    m_expandedEntities.insert(key);
                }
                m_hierarchyForceRebuild = true;
            }

            if (row.depth > 0) {
                ImGui::Unindent(static_cast<float>(row.depth) * 14.0f);
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

void EditorLayer::DrawViewportPanel() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("3D 视口");
    m_viewportHovered = ImGui::IsWindowHovered();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x >= 64.0f && avail.y >= 64.0f &&
        (std::fabs(avail.x - m_viewportSize.x) >= 1.0f || std::fabs(avail.y - m_viewportSize.y) >= 1.0f)) {
        m_pendingViewportSize = Vec2(avail.x, avail.y);
    }
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    m_viewportMin = Vec2(cursor.x, cursor.y);
    if (m_imguiInitialized && avail.x > 1.0f && avail.y > 1.0f) {
        ImTextureID texId = m_imguiBackend.RegisterTexture(m_app->GetRenderer().GetOutputTexture().Get());
        ImGui::Image(texId, avail);
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void EditorLayer::DrawInspectorPanel() {
    if (!m_showInspector) return;
    ImGui::Begin("检视器");
    auto& world = m_app->GetWorld();
    if (!world.IsAlive(m_selectedEntity)) {
        ImGui::TextDisabled("请在左侧“场景层级”中选择一个实体");
        ImGui::End();
        return;
    }

    if (auto* tag = world.GetComponent<TagComponent>(m_selectedEntity)) {
        char nameBuf[128]{};
        std::strncpy(nameBuf, tag->name.c_str(), sizeof(nameBuf) - 1);
        if (ImGui::InputText("实体名称", nameBuf, sizeof(nameBuf))) tag->name = nameBuf;
        ImGui::Checkbox("启用状态", &tag->active);
    }

    if (auto* tf = world.GetComponent<TransformComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("空间变换 (Transform)", ImGuiTreeNodeFlags_DefaultOpen)) {
            bool tfChanged = false;
            if (ImGui::DragFloat3("位置", &tf->position.x, 0.05f)) tfChanged = true;
            Vec3 euler = tf->GetEulerDegrees();
            if (ImGui::DragFloat3("旋转(°)", &euler.x, 0.5f)) {
                tf->SetEulerDegrees(euler);
                tfChanged = true;
            }
            if (ImGui::DragFloat3("缩放", &tf->scale.x, 0.05f, 0.01f, 100.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) tfChanged = true;
            if (tfChanged) {
                tf->InvalidateLocalCache();
                TransformSystem::UpdateSubtree(world, m_selectedEntity);
            }
        }
    }

    if (auto* cam = world.GetComponent<CameraComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("相机 (Camera)", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Checkbox("主相机", &cam->isPrimary);
            ImGui::SliderFloat("视野角 (FOV)", &cam->fovDegrees, 15.0f, 120.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("近裁剪面", &cam->nearPlane, 0.01f, 0.01f, 10.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("远裁剪面", &cam->farPlane, 1.0f, 10.0f, 5000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        }
    }

    if (auto* mr = world.GetComponent<MeshRendererComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("网格与 PBR 材质 (MeshRenderer)", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Checkbox("可见", &mr->visible);
            ImGui::Checkbox("投射阴影", &mr->castShadows);
            ImGui::Checkbox("接收阴影", &mr->receiveShadows);
            ImGui::ColorEdit4("基础色", &mr->material.baseColorFactor.x);
            ImGui::SliderFloat("金属度", &mr->material.metallicFactor, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("粗糙度", &mr->material.roughnessFactor, 0.04f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::ColorEdit3("自发光", &mr->material.emissiveFactor.x);
        }
    }

    if (auto* lt = world.GetComponent<LightComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("光源 (Light)", ImGuiTreeNodeFlags_DefaultOpen)) {
            int ltype = static_cast<int>(lt->type);
            const char* types[] = { "方向光", "点光源", "聚光灯" };
            if (ImGui::Combo("类型", &ltype, types, 3)) lt->type = static_cast<LightType>(ltype);
            ImGui::ColorEdit3("颜色", &lt->color.x);
            ImGui::DragFloat("强度", &lt->intensity, 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("范围", &lt->range, 0.5f, 0.5f, 200.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Checkbox("软阴影", &lt->castShadows);
        }
    }

    if (auto* env = world.GetComponent<EnvironmentComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("环境与 IBL (Environment)")) {
            ImGui::Text("HDRI: %s", env->hdriPath.c_str());
            ImGui::SliderFloat("环境光强度", &env->intensity, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("天空盒曝光", &env->skyboxExposure, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("环境旋转(°)", &env->rotationYawDeg, -180.0f, 180.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Checkbox("显示天空盒", &env->drawSkybox);
        }
    }

    if (auto* rb = world.GetComponent<RigidBodyComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("刚体 (RigidBody)")) {
            int mt = static_cast<int>(rb->motionType);
            const char* items[] = { "静态 (Static)", "动态 (Dynamic)", "运动学 (Kinematic)" };
            if (ImGui::Combo("运动类型", &mt, items, 3)) rb->motionType = static_cast<BodyMotionType>(mt);
            ImGui::DragFloat("质量", &rb->mass, 0.1f, 0.01f, 1000.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("摩擦系数", &rb->friction, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("恢复弹性", &rb->restitution, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Checkbox("启用重力", &rb->useGravity);
            ImGui::Checkbox("连续碰撞检测 (CCD)", &rb->enableCCD);
        }
    }

    if (auto* col = world.GetComponent<ColliderComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("碰撞体 (Collider)")) {
            int st = static_cast<int>(col->shapeType);
            const char* shapes[] = { "盒体 (Box)", "球体 (Sphere)", "胶囊体 (Capsule)", "圆柱 (Cylinder)", "网格 (Mesh)", "高度场 (HeightField)" };
            if (ImGui::Combo("形状", &st, shapes, 6)) col->shapeType = static_cast<ColliderShapeType>(st);
            if (col->shapeType == ColliderShapeType::Box) {
                ImGui::DragFloat3("半尺寸", &col->boxHalfExtents.x, 0.05f, 0.01f, 100.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            } else if (col->shapeType == ColliderShapeType::Sphere) {
                ImGui::DragFloat("半径", &col->sphereRadius, 0.05f, 0.01f, 100.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            } else if (col->shapeType == ColliderShapeType::Capsule) {
                ImGui::DragFloat("胶囊半径", &col->capsuleRadius, 0.05f, 0.01f, 50.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::DragFloat("胶囊半高", &col->capsuleHalfHeight, 0.05f, 0.01f, 50.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            } else if (col->shapeType == ColliderShapeType::Cylinder) {
                ImGui::DragFloat("圆柱半径", &col->cylinderRadius, 0.05f, 0.01f, 50.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
                ImGui::DragFloat("圆柱半高", &col->cylinderHalfHeight, 0.05f, 0.01f, 50.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::Checkbox("触发器区域", &col->isTrigger);
            char hbBuf[64]{};
            std::strncpy(hbBuf, col->hitboxTag.c_str(), sizeof(hbBuf) - 1);
            if (ImGui::InputText("命中部位标签", hbBuf, sizeof(hbBuf))) col->hitboxTag = hbBuf;
            int layer = col->collisionLayer;
            if (ImGui::InputInt("碰撞层 (Layer)", &layer)) col->collisionLayer = static_cast<std::uint16_t>(std::clamp(layer, 0, 65535));
            int mask = col->collisionMask;
            if (ImGui::InputInt("碰撞掩码 (Mask)", &mask)) col->collisionMask = static_cast<std::uint16_t>(std::clamp(mask, 0, 65535));
        }
    }

    if (auto* anim = world.GetComponent<AnimatorComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("骨骼动画 (Animator)")) {
            char clipBuf[128]{};
            std::strncpy(clipBuf, anim->currentClip.c_str(), sizeof(clipBuf) - 1);
            if (ImGui::InputText("当前动画片段", clipBuf, sizeof(clipBuf))) anim->currentClip = clipBuf;
            ImGui::Checkbox("播放动画", &anim->playing);
            ImGui::Checkbox("循环播放", &anim->loop);
            ImGui::SliderFloat("播放倍速", &anim->playbackSpeed, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("上半身混合权重", &anim->upperBodyWeight, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Text("骨骼数: %zu", anim->boneNames.size());
        }
    }

    if (auto* ba = world.GetComponent<BoneAttachmentComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("骨骼挂点 (BoneAttachment)")) {
            char bBuf[128]{};
            std::strncpy(bBuf, ba->boneName.c_str(), sizeof(bBuf) - 1);
            if (ImGui::InputText("目标骨骼名", bBuf, sizeof(bBuf))) ba->boneName = bBuf;
            ImGui::DragFloat3("局部偏移", &ba->localPosition.x, 0.01f);
            ImGui::DragFloat3("局部旋转(°)", &ba->localEulerDeg.x, 1.0f);
        }
    }

    if (auto* cc = world.GetComponent<CharacterControllerComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("虚拟角色控制器 (CharacterController)")) {
            int st = static_cast<int>(cc->stance);
            const char* stances[] = { "站姿", "蹲姿", "趴姿" };
            if (ImGui::Combo("当前姿态", &st, stances, 3)) {
                m_app->GetPhysics().SetCharacterStance(world, m_selectedEntity, static_cast<CharacterStance>(st));
            }
            ImGui::SliderFloat("爬台阶上限", &cc->maxStepHeight, 0.05f, 0.8f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("最大爬坡角(°)", &cc->maxSlopeAngleDeg, 15.0f, 75.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Text("着地状态: %s", cc->isGrounded ? "是" : "否");
        }
    }

    if (auto* vc = world.GetComponent<VehicleComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("四轮载具 (Vehicle)")) {
            ImGui::DragFloat("车重 (kg)", &vc->chassisMass, 10.0f, 200.0f, 8000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("最大扭矩 (Nm)", &vc->maxEngineTorque, 10.0f, 50.0f, 3000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("转向角(°)", &vc->maxSteerAngleDeg, 10.0f, 50.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Text("车速: %.1f km/h | 转速: %.0f RPM | 挡位: %d", vc->speedKmh, vc->engineRpm, vc->currentGear);
        }
    }

    if (auto* tc = world.GetComponent<TerrainComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("高度图地形 (Terrain)")) {
            ImGui::DragFloat("横向尺寸 X", &tc->sizeX, 1.0f, 16.0f, 4096.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("纵向尺寸 Z", &tc->sizeZ, 1.0f, 16.0f, 4096.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::DragFloat("最大海拔", &tc->maxHeight, 0.5f, 1.0f, 512.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::Button("重建地形网格")) tc->dirty = true;
        }
    }

    if (auto* pe = world.GetComponent<ParticleEmitterComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("粒子发射器 (ParticleEmitter)")) {
            ImGui::Checkbox("发射中", &pe->playing);
            ImGui::Checkbox("加法混合发光", &pe->additive);
            ImGui::DragFloat("发射速率(/s)", &pe->spawnRate, 1.0f, 0.0f, 500.0f);
            ImGui::ColorEdit4("起始颜色", &pe->startColor.x);
            ImGui::ColorEdit4("消亡颜色", &pe->endColor.x);
            if (ImGui::Button("爆发 20 粒")) m_app->GetParticles().EmitBurst(world, m_selectedEntity, 20);
        }
    }

    if (auto* as = world.GetComponent<AudioSourceComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("音频源 (AudioSource)")) {
            ImGui::Text("音频文件: %s", as->clipPath.c_str());
            ImGui::SliderFloat("音量", &as->volume, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat("音调", &as->pitch, 0.25f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::Checkbox("循环播放", &as->loop);
            ImGui::Checkbox("3D 空间化", &as->spatial3D);
        }
    }

    if (auto* sc = world.GetComponent<ScriptComponent>(m_selectedEntity)) {
        if (ImGui::CollapsingHeader("Lua 脚本 (Script)")) {
            ImGui::Text("脚本路径: %s", sc->scriptPath.c_str());
            ImGui::Checkbox("启用脚本", &sc->enabled);
            if (ImGui::Button("热重载脚本")) m_commands.Execute("script.reload");
        }
    }

    ImGui::Separator();
    if (ImGui::Button("+ 添加组件")) {
        ImGui::OpenPopup("AddComponentPopup");
    }
    if (ImGui::BeginPopup("AddComponentPopup")) {
        if (!world.HasComponent<MeshRendererComponent>(m_selectedEntity) && ImGui::MenuItem("网格渲染器 (MeshRenderer)")) {
            world.AddComponent<MeshRendererComponent>(m_selectedEntity).primitive = PrimitiveMeshType::Cube;
        }
        if (!world.HasComponent<LightComponent>(m_selectedEntity) && ImGui::MenuItem("光源 (Light)")) {
            world.AddComponent<LightComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<CameraComponent>(m_selectedEntity) && ImGui::MenuItem("相机 (Camera)")) {
            world.AddComponent<CameraComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<RigidBodyComponent>(m_selectedEntity) && ImGui::MenuItem("刚体 (RigidBody)")) {
            world.AddComponent<RigidBodyComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<ColliderComponent>(m_selectedEntity) && ImGui::MenuItem("碰撞体 (Collider)")) {
            world.AddComponent<ColliderComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<AudioSourceComponent>(m_selectedEntity) && ImGui::MenuItem("音频源 (AudioSource)")) {
            world.AddComponent<AudioSourceComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<ScriptComponent>(m_selectedEntity) && ImGui::MenuItem("Lua 脚本 (Script)")) {
            world.AddComponent<ScriptComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<AnimatorComponent>(m_selectedEntity) && ImGui::MenuItem("骨骼动画 (Animator)")) {
            world.AddComponent<AnimatorComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<BoneAttachmentComponent>(m_selectedEntity) && ImGui::MenuItem("骨骼挂点 (BoneAttachment)")) {
            world.AddComponent<BoneAttachmentComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<CharacterControllerComponent>(m_selectedEntity) && ImGui::MenuItem("虚拟角色控制器 (CharacterController)")) {
            world.AddComponent<CharacterControllerComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<VehicleComponent>(m_selectedEntity) && ImGui::MenuItem("四轮载具 (Vehicle)")) {
            world.AddComponent<VehicleComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<TerrainComponent>(m_selectedEntity) && ImGui::MenuItem("高度图地形 (Terrain)")) {
            world.AddComponent<TerrainComponent>(m_selectedEntity);
        }
        if (!world.HasComponent<ParticleEmitterComponent>(m_selectedEntity) && ImGui::MenuItem("粒子发射器 (ParticleEmitter)")) {
            world.AddComponent<ParticleEmitterComponent>(m_selectedEntity);
        }
        ImGui::EndPopup();
    }

    ImGui::End();
}

void EditorLayer::DrawRenderSettingsPanel() {
    if (!m_showRenderPanel) return;
    ImGui::Begin("渲染与资产");
    auto& s = m_app->GetRenderer().GetSettings();
    const auto& st = m_app->GetRenderer().GetStats();
    ImGui::Text("绘制调用: %u | 三角形数: %u", st.drawCalls, st.triangleCount);
    ImGui::TextDisabled("字体: %s", m_loadedFontPath.empty() ? "默认 ASCII" : m_loadedFontPath.c_str());
    ImGui::Separator();
    int qIdx = static_cast<int>(s.qualityPreset);
    const char* qNames[] = { "低 (Low)", "中 (Medium)", "高 (High)", "超高 (Ultra)", "自定义 (Custom)" };
    if (ImGui::Combo("画质预设", &qIdx, qNames, 5)) {
        ApplyQualityPreset(s, static_cast<RenderQualityPreset>(qIdx));
    }
    if (ImGui::SliderFloat("3D 渲染缩放", &s.renderScale, 0.5f, 1.0f, "%.2f")) {
        s.qualityPreset = RenderQualityPreset::Custom;
    }
    ImGui::SliderFloat("CAS 锐化强度", &s.sharpenStrength, 0.0f, 1.0f, "%.2f");
    ImGui::Checkbox("软阴影贴图", &s.enableShadows);
    ImGui::Checkbox("SSAO 环境光遮蔽", &s.enableSSAO);
    ImGui::SliderFloat("SSAO 强度", &s.ssaoStrength, 0.0f, 1.5f);
    ImGui::Checkbox("IBL 图像照明", &s.enableIBL);
    ImGui::SliderFloat("IBL 强度", &s.iblIntensity, 0.0f, 3.0f);
    ImGui::Checkbox("环境天空盒", &s.drawSkybox);
    ImGui::Checkbox("显示世界网格", &s.drawGrid);
    ImGui::Checkbox("显示碰撞体线框", &s.drawColliders);
    ImGui::SliderFloat("HDR 曝光", &s.exposure, 0.1f, 4.0f);
    ImGui::Checkbox("HDR Bloom 辉光", &s.enableBloom);
    ImGui::SliderFloat("Bloom 强度", &s.bloomIntensity, 0.0f, 1.5f);
    ImGui::Checkbox("大气距离/高度雾", &s.enableFog);
    ImGui::ColorEdit3("雾效颜色", &s.fogColor.x);
    ImGui::SliderFloat("雾效密度", &s.fogDensity, 0.0f, 0.1f);
    ImGui::SliderFloat("镜头暗角渐晕", &s.vignetteIntensity, 0.0f, 1.0f);
    int mode = static_cast<int>(s.tonemapMode);
    const char* modes[] = { "ACES Filmic", "Reinhard", "Neutral" };
    if (ImGui::Combo("色调映射", &mode, modes, 3)) s.tonemapMode = static_cast<TonemapMode>(mode);

    ImGui::Separator();
    ImGui::InputText("glTF 路径", m_gltfPathBuf, sizeof(m_gltfPathBuf));
    if (ImGui::Button("导入 glTF 模型")) m_commands.Execute("asset.import_gltf", { {"path", m_gltfPathBuf} });
    ImGui::InputText("HDRI 路径", m_hdriPathBuf, sizeof(m_hdriPathBuf));
    if (ImGui::Button("加载 Poly Haven HDRI")) m_commands.Execute("asset.load_hdri", { {"path", m_hdriPathBuf} });
    ImGui::InputText("导出目录", m_exportDirBuf, sizeof(m_exportDirBuf));
    ImGui::End();
}

void EditorLayer::DrawConsoleAndAiPanel() {
    if (!m_showConsole) return;
    ImGui::Begin("控制台与 AI 指令");
    ImGui::InputTextMultiline("##JSON-RPC", m_aiRpcBuf, sizeof(m_aiRpcBuf), ImVec2(-1, 56));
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
    // 增量同步新日志并按级别过滤，使用 ImGuiListClipper 虚拟滚动
    std::vector<LogEntry> delta;
    m_lastLogSeq = Logger::Instance().CopyHistoryDelta(m_lastLogSeq, delta);
    for (auto& d : delta) {
        if (m_consoleLogs.size() >= 2000) m_consoleLogs.pop_front();
        m_consoleLogs.push_back(std::move(d));
    }
    if (ImGui::RadioButton("全部", m_consoleLevelFilter == 0)) m_consoleLevelFilter = 0;
    ImGui::SameLine();
    if (ImGui::RadioButton("警告+", m_consoleLevelFilter == 2)) m_consoleLevelFilter = 2;
    ImGui::SameLine();
    if (ImGui::RadioButton("错误", m_consoleLevelFilter == 3)) m_consoleLevelFilter = 3;
    ImGui::SameLine();
    if (ImGui::Button("清空视图")) {
        m_consoleLogs.clear();
    }

    ImGui::BeginChild("LogScroll");
    std::vector<const LogEntry*> filtered;
    filtered.reserve(m_consoleLogs.size());
    for (const auto& entry : m_consoleLogs) {
        if (static_cast<int>(entry.level) >= m_consoleLevelFilter) {
            filtered.push_back(&entry);
        }
    }
    ImGuiListClipper logClipper;
    logClipper.Begin(static_cast<int>(filtered.size()));
    while (logClipper.Step()) {
        for (int i = logClipper.DisplayStart; i < logClipper.DisplayEnd; ++i) {
            const auto& entry = *filtered[static_cast<std::size_t>(i)];
            ImVec4 col(0.82f, 0.84f, 0.88f, 1.0f);
            if (entry.level == LogLevel::Warn) col = ImVec4(0.95f, 0.78f, 0.25f, 1.0f);
            else if (entry.level == LogLevel::Error) col = ImVec4(0.95f, 0.35f, 0.35f, 1.0f);
            ImGui::TextColored(col, "[%s][%s] %s", Logger::LevelToString(entry.level), entry.category.c_str(), entry.message.c_str());
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

void EditorLayer::BuildEditorUi() {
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

    const ImGuiID dockId = ImGui::GetID("VIPTERRA_MainDock");
    if (!m_dockLayoutInitialized) {
        BuildDefaultDockLayout(dockId);
        m_dockLayoutInitialized = true;
    }
    ImGui::DockSpace(dockId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_None);
    DrawMenuBar();
    ImGui::End();

    DrawToolbar();
    DrawHierarchyPanel();
    DrawViewportPanel();
    DrawInspectorPanel();
    DrawRenderSettingsPanel();
    DrawConsoleAndAiPanel();
}

void EditorLayer::OnRenderUI(nvrhi::ITexture* backBuffer) {
    if (!m_imguiInitialized || !backBuffer || !m_visible) return;

    if (m_imguiContext) {
        ImGui::SetCurrentContext(m_imguiContext);
    }
    if (m_usingGlfw) {
        ImGui_ImplGlfw_NewFrame();
    } else {
        ImGuiIO& io = ImGui::GetIO();
        const auto& desc = backBuffer->getDesc();
        io.DisplaySize = ImVec2(static_cast<float>(desc.width), static_cast<float>(desc.height));
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        io.DeltaTime = 1.0f / 60.0f;
    }
    ImGui::NewFrame();
    BuildEditorUi();
    ImGui::Render();
    m_imguiBackend.RenderDrawData(ImGui::GetDrawData(), backBuffer);
}

} // namespace vipterra::editor
