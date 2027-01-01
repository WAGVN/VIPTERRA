/**
 * @file test_editor_gizmo_ai_export.cpp
 * @brief 编辑器内置 Gizmo、Undo/Redo、AI 原生 JSON-RPC 与纯发布游戏导出单元测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#ifdef VIPTERRA_HAS_EDITOR_TESTS

#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/EditorLayer.h"
#include "vipterra/editor/GameExporter.h"
#include "vipterra/editor/ImGuiNvrhiBackend.h"
#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#include "vipterra/runtime/EngineApp.h"

#include <nvrhi/utils.h>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace vipterra;
using namespace vipterra::editor;

TEST_CASE("Editor - TransformGizmo 射线拾取与三模式变换精度") {
    TransformComponent tf;
    tf.position = Vec3(0.0f);
    tf.worldMatrix = tf.GetLocalMatrix();

    TransformGizmo gizmo;
    gizmo.SetMode(GizmoMode::Translate);
    gizmo.SetSpace(GizmoSpace::World);

    // 从 +Z 方向发出瞄准 +X 轴中段的射线，应精准命中 X 轴
    const Ray rayX{ Vec3(0.6f, 0.0f, 3.0f), Vec3(0.0f, 0.0f, -1.0f) };
    CHECK(gizmo.PickAxis(rayX, tf, 1.0f) == GizmoAxis::X);

    // 瞄准 +Y 轴中段
    const Ray rayY{ Vec3(0.0f, 0.6f, 3.0f), Vec3(0.0f, 0.0f, -1.0f) };
    CHECK(gizmo.PickAxis(rayY, tf, 1.0f) == GizmoAxis::Y);

    // 应用平移/旋转/缩放增量
    TransformGizmo::ApplyDelta(tf, GizmoMode::Translate, GizmoSpace::World, Vec3(2.0f, 1.0f, -3.0f));
    CHECK(tf.position.x == doctest::Approx(2.0f));
    CHECK(tf.position.z == doctest::Approx(-3.0f));

    TransformGizmo::ApplyDelta(tf, GizmoMode::Scale, GizmoSpace::Local, Vec3(0.5f, 0.0f, 0.5f));
    CHECK(tf.scale.x == doctest::Approx(1.5f));

    TransformGizmo::ApplyDelta(tf, GizmoMode::Rotate, GizmoSpace::World, Vec3(0.0f, 90.0f, 0.0f));
    CHECK(std::abs(tf.GetEulerDegrees().y) == doctest::Approx(90.0f).epsilon(0.5));
}

TEST_CASE("Editor - UndoRedoStack 撤销与重做") {
    UndoRedoStack stack;
    int value = 10;
    stack.Push({
        "Add 5",
        [&]() { value = 10; },
        [&]() { value = 15; }
    }, true);
    CHECK(value == 15);
    CHECK(stack.Undo());
    CHECK(value == 10);
    CHECK(stack.Redo());
    CHECK(value == 15);
}

TEST_CASE("Editor - AI 原生 JSON-RPC 端到端建场景、模拟、截帧与自描述") {
    EngineConfig cfg;
    cfg.headless = true;
    cfg.enableAudioNullFallback = true;
    cfg.enableValidation = true;
    cfg.project.windowWidth = 320;
    cfg.project.windowHeight = 180;
    cfg.startPlaying = false;

    EngineApp app;
    VIPTERRA_REQUIRE_VULKAN(app.Initialize(cfg));

    TransformGizmo gizmo;
    UndoRedoStack undo;
    Entity selected = Entity::Null();
    CameraViewOverride editorCam;
    EditorCommandRegistry reg;
    reg.RegisterDefaults({ &app, &gizmo, &undo, &selected, &editorCam, nullptr, nullptr, nullptr });

    // 1. 查询能力 Schema
    const Json caps = reg.HandleJsonRpc({ {"jsonrpc", "2.0"}, {"id", 1}, {"method", "editor.describe_capabilities"} });
    REQUIRE(caps.contains("result"));
    CHECK(caps["result"]["commands"].size() >= 20);

    // 2. 清空 -> 建地面 -> 建动态球 -> Gizmo 平移 -> 撤销/重做 -> 步进物理 -> 截帧
    CHECK_FALSE(reg.HandleJsonRpc({ {"jsonrpc", "2.0"}, {"id", 2}, {"method", "scene.new"} }).contains("error"));
    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 3}, {"method", "entity.create"},
        {"params", {
            {"name", "Ground"},
            {"components", {
                {"MeshRenderer", { {"primitive", 3} }},
                {"RigidBody", { {"motionType", 0} }},
                {"Collider", { {"shapeType", 0}, {"boxHalfExtents", {10, 0.1, 10}} }}
            }}
        }}
    }).contains("error"));
    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 4}, {"method", "entity.create"},
        {"params", {
            {"name", "Ball"},
            {"position", {0, 4, 0}},
            {"components", {
                {"MeshRenderer", { {"primitive", 2} }},
                {"RigidBody", { {"motionType", 1}, {"mass", 1.0} }},
                {"Collider", { {"shapeType", 1}, {"sphereRadius", 0.5} }}
            }}
        }}
    }).contains("error"));

    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 5}, {"method", "gizmo.apply_delta"},
        {"params", { {"name", "Ball"}, {"mode", "translate"}, {"delta", {1, 0, 0}} }}
    }).contains("error"));
    CHECK(app.GetWorld().GetComponent<TransformComponent>(app.GetWorld().FindEntityByName("Ball"))->position.x == doctest::Approx(1.0f));
    CHECK(reg.Execute("undo.undo")["result"]["undone"].get<bool>());
    CHECK(app.GetWorld().GetComponent<TransformComponent>(app.GetWorld().FindEntityByName("Ball"))->position.x == doctest::Approx(0.0f));

    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 6}, {"method", "sim.step"}, {"params", { {"frames", 30} }}
    }).contains("error"));
    CHECK(app.GetWorld().GetComponent<TransformComponent>(app.GetWorld().FindEntityByName("Ball"))->position.y < 3.5f);

    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 7}, {"method", "camera.set_editor_view"},
        {"params", { {"position", {0, 2.5, 6}}, {"target", {0, 0.5, 0}} }}
    }).contains("error"));
    const std::string shot = "test_output/ai_rpc_shot.png";
    CHECK_FALSE(reg.HandleJsonRpc({
        {"jsonrpc", "2.0"}, {"id", 8}, {"method", "renderer.capture_screenshot"},
        {"params", { {"path", shot} }}
    }).contains("error"));
    CHECK(FileSystem::Exists(shot));

    app.Shutdown();
    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Editor - GameExporter 导出纯发布可执行游戏并独立启动冒烟校验") {
    const std::string runtimeBin = GameExporter::LocateShippingRuntimeBinary();
    if (runtimeBin.empty()) {
        MESSAGE("跳过导出冒烟测试：尚未构建 vipterra_runtime");
        return;
    }

    {
        World scene;
        Entity cam = scene.CreateEntity("MainCam");
        scene.AddComponent<CameraComponent>(cam).isPrimary = true;
        Entity sun = scene.CreateEntity("Sun");
        scene.AddComponent<LightComponent>(sun).type = LightType::Directional;
        REQUIRE(SceneSerializer::SaveScene(scene, "test_output/smoke_proj/scenes/main.vscene").ok);
    }

    ExportOptions opt;
    opt.gameName = "SmokeGame";
    opt.projectSourceDir = "test_output/smoke_proj";
    opt.entryScene = "scenes/main.vscene";
    opt.outputDir = "export_test";
    // 冒烟测试需要真实 Vulkan 设备（CI 无 GPU 时只校验导出产物，不启动运行时）
    opt.runSmokeTest = vipterra::test::HasVulkanDevice();
    opt.smokeTestFrames = 5;

    const ExportReport rep = GameExporter::Export(opt);
    CHECK(rep.ok);
    if (opt.runSmokeTest) {
        CHECK(rep.smokeTestPassed);
    }
    CHECK(FileSystem::Exists(rep.exportedExecutablePath));
    CHECK(FileSystem::Exists(rep.exportManifestPath));

    std::error_code ec;
    fs::remove_all("export_test", ec);
    fs::remove_all("test_output", ec);
}

TEST_CASE("Editor - 中文字体加载与 NVRHI 离屏编辑器 UI 渲染验证") {
    const std::string fontPath = EditorLayer::FindChineseFontPath();
    if (fontPath.empty()) {
        MESSAGE("跳过中文字体用例：当前系统未安装可用的中文字体（CI 可安装 fonts-noto-cjk）");
        return;
    }
    CHECK(FileSystem::Exists(fontPath));

    EngineConfig cfg;
    cfg.headless = true;
    cfg.enableAudioNullFallback = true;
    cfg.enableValidation = true;
    cfg.project.windowWidth = 1280;
    cfg.project.windowHeight = 720;
    cfg.project.entryScene.clear();
    cfg.startPlaying = false;

    EngineApp app;
    VIPTERRA_REQUIRE_VULKAN(app.Initialize(cfg));

    // 先渲染一帧 3D 场景，确保 3D 视口纹理内容就绪
    app.GetRenderer().GetSettings().drawGrid = true;
    app.GetRenderer().RenderScene(app.GetWorld());

    {
        IMGUI_CHECKVERSION();
        ImGuiContext* fontCtx = ImGui::CreateContext();
        ImGui::SetCurrentContext(fontCtx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr; // 单元测试不向工作区写入 imgui.ini
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.DeltaTime = 1.0f / 60.0f;
        EditorLayer::ApplyEditorTheme();

        REQUIRE(EditorLayer::LoadChineseFont(io, 18.0f, fontPath));
        REQUIRE(io.FontDefault != nullptr);
        // 校验关键汉字与符号字形均已真正载入，非回退占位符
        CHECK(io.FontDefault->FindGlyphNoFallback(0x6587) != nullptr); // 文
        CHECK(io.FontDefault->FindGlyphNoFallback(0x573A) != nullptr); // 场
        CHECK(io.FontDefault->FindGlyphNoFallback(0x68C0) != nullptr); // 检
        CHECK(io.FontDefault->FindGlyphNoFallback(0x89C6) != nullptr); // 视
        CHECK(io.FontDefault->FindGlyphNoFallback(0x00B0) != nullptr); // °
        ImGui::DestroyContext(fontCtx);
    }

    EditorLayer previewLayer;
    REQUIRE(previewLayer.OnAttach(app));
    previewLayer.GetCommandRegistry().Execute("gizmo.select_entity", { {"name", "FallingPhysicsBall"} });

    {
        nvrhi::TextureDesc td;
        td.width = 1280;
        td.height = 720;
        td.format = nvrhi::Format::RGBA8_UNORM;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::RenderTarget;
        td.keepInitialState = true;
        td.debugName = "EditorUiPreviewRT";
        nvrhi::TextureHandle uiRt = app.GetVulkan().GetDevice()->createTexture(td);
        nvrhi::FramebufferHandle uiFb = app.GetVulkan().GetDevice()->createFramebuffer(
            nvrhi::FramebufferDesc().addColorAttachment(uiRt)
        );

        // 连续渲染两帧使 DockBuilder 布局稳定，并在 3D 视口内真实呈现 PBR 场景与 3D Gizmo
        for (int f = 0; f < 2; ++f) {
            CameraViewOverride camOv;
            DebugDraw dbg;
            previewLayer.OnBeforeSceneRender(camOv, dbg);
            app.GetRenderer().RenderScene(app.GetWorld(), &camOv, &dbg);

            auto cmd = app.GetVulkan().GetDevice()->createCommandList();
            cmd->open();
            nvrhi::utils::ClearColorAttachment(cmd, uiFb, 0, nvrhi::Color(0.08f, 0.09f, 0.11f, 1.0f));
            cmd->close();
            app.GetVulkan().GetDevice()->executeCommandList(cmd);

            previewLayer.OnRenderUI(uiRt.Get());
        }

        // 回归校验（A-10）：连续 10 次视口 Resize 不应泄漏旧纹理与 BindingSet
        for (int r = 0; r < 10; ++r) {
            nvrhi::ITexture* prevTex = app.GetRenderer().GetOutputTexture().Get();
            const std::uint32_t rw = static_cast<std::uint32_t>(640 + r * 32);
            const std::uint32_t rh = static_cast<std::uint32_t>(360 + r * 16);
            REQUIRE(app.GetRenderer().Resize(rw, rh));
            if (prevTex && prevTex != app.GetRenderer().GetOutputTexture().Get()) {
                const_cast<editor::ImGuiNvrhiBackend&>(previewLayer.GetImGuiBackend()).UnregisterTexture(prevTex);
            }
            CameraViewOverride camOv;
            DebugDraw dbg;
            previewLayer.OnBeforeSceneRender(camOv, dbg);
            app.GetRenderer().RenderScene(app.GetWorld(), &camOv, &dbg);
            previewLayer.OnRenderUI(uiRt.Get());
        }
        CHECK(previewLayer.GetImGuiBackend().GetCachedTextureBindingCount() <= 2u);

        app.GetVulkan().WaitIdle();
        REQUIRE(app.GetVulkan().SaveTextureToPng(uiRt, "test_output/editor_chinese_ui.png"));
        CHECK(FileSystem::Exists("test_output/editor_chinese_ui.png"));
    }

    previewLayer.OnDetach();
    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);
    app.Shutdown();

    if (std::getenv("VIPTERRA_KEEP_TEST_OUTPUT") == nullptr) {
        std::error_code ec;
        fs::remove_all("test_output", ec);
    }
}

TEST_CASE("Editor Regression: TransformGizmo NaN-safe rotation & cache invalidation + GameExporter filename sanitization") {
    // 1. Rotate 在射线命中平面正心零向量时不产生 NaN 四元数，且正确刷新缓存局部矩阵
    TransformComponent tf;
    tf.position = Vec3(0.0f);
    tf.rotation = Quat(1.0f, 0.0f, 0.0f, 0.0f);
    (void)tf.GetLocalMatrix();

    TransformGizmo gizmo;
    gizmo.SetMode(GizmoMode::Rotate);
    gizmo.SetSpace(GizmoSpace::World);

    const Ray hitRing{Vec3(0.9f, 5.0f, 0.0f), Vec3(0.0f, -1.0f, 0.0f)};
    const Ray hitCenter{Vec3(0.0f, 5.0f, 0.0f), Vec3(0.0f, -1.0f, 0.0f)};
    (void)gizmo.UpdateInteraction(hitRing, true, true, false, tf, Vec3(0.0f, 0.0f, 5.0f));
    (void)gizmo.UpdateInteraction(hitCenter, true, false, false, tf, Vec3(0.0f, 0.0f, 5.0f));
    (void)gizmo.UpdateInteraction(hitCenter, false, false, true, tf, Vec3(0.0f, 0.0f, 5.0f));
    CHECK(std::isfinite(tf.rotation.w));
    CHECK(std::isfinite(tf.rotation.x));
    CHECK(std::isfinite(tf.rotation.y));
    CHECK(std::isfinite(tf.rotation.z));

    TransformGizmo::ApplyDelta(tf, GizmoMode::Translate, GizmoSpace::World, Vec3(4.0f, 1.0f, -2.0f));
    const Mat4 localM = tf.GetLocalMatrix();
    CHECK(localM[3][0] == doctest::Approx(4.0f));
    CHECK(localM[3][1] == doctest::Approx(1.0f));
    CHECK(localM[3][2] == doctest::Approx(-2.0f));

    // 2. GameExporter 非法字符与目录穿越游戏名清理 + 非 Shell 直接子进程冒烟启动
    const std::string runtimeBin = GameExporter::LocateShippingRuntimeBinary();
    if (!runtimeBin.empty()) {
        std::error_code ec;
        fs::remove_all("export_reg_test", ec);
        fs::remove_all("test_output_reg", ec);
        {
            World scene;
            Entity cam = scene.CreateEntity("MainCam");
            scene.AddComponent<CameraComponent>(cam).isPrimary = true;
            REQUIRE(SceneSerializer::SaveScene(scene, "test_output_reg/scenes/main.vscene").ok);
        }

        ExportOptions opt;
        opt.gameName = "../Bad:Game*Name?";
        opt.projectSourceDir = "test_output_reg";
        opt.entryScene = "scenes/main.vscene";
        opt.outputDir = "export_reg_test";
        opt.runSmokeTest = vipterra::test::HasVulkanDevice();
        opt.smokeTestFrames = 2;

        const ExportReport rep = GameExporter::Export(opt);
        CHECK(rep.ok);
        if (opt.runSmokeTest) {
            CHECK(rep.smokeTestPassed);
        }
        const fs::path exportedPath = fs::u8path(rep.exportedExecutablePath);
        CHECK(exportedPath.parent_path().filename() == "export_reg_test");
        CHECK(exportedPath.filename().string().find("..") == std::string::npos);
        CHECK(FileSystem::Exists(rep.exportedExecutablePath));

        fs::remove_all("export_reg_test", ec);
        fs::remove_all("test_output_reg", ec);
    }
}

namespace {
std::string SendLocalhostHttpRequest(int port, const std::string& rawHttp) {
#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return {};
    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET) {
        WSACleanup();
        return {};
    }
#else
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return {};
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    std::string response;
    if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        send(sock, rawHttp.data(), static_cast<int>(rawHttp.size()), 0);
        char buf[4096];
        for (;;) {
            const int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            response.append(buf, static_cast<std::size_t>(n));
        }
    }
#if defined(_WIN32)
    closesocket(sock);
    WSACleanup();
#else
    close(sock);
#endif
    return response;
}
} // namespace

TEST_CASE("Editor Regression: UndoRedo exception safety, parented Gizmo, JSON-RPC validation, Exporter guards & AiBridge HTTP") {
    // 1. UndoRedoStack 异常安全（undo 抛异常时命令仍保留在 undo 栈且不推入 redo 栈）
    {
        UndoRedoStack stack;
        int val = 10;
        stack.Push({
            "ThrowOnce",
            [&]() {
                if (val == 20) {
                    val = 15;
                    throw std::runtime_error("simulated undo error");
                }
                val = 10;
            },
            [&]() { val = 20; }
        }, true);
        CHECK(val == 20);
        CHECK_THROWS_AS(stack.Undo(), std::runtime_error);
        CHECK(stack.CanUndo());
        CHECK_FALSE(stack.CanRedo());
        CHECK(stack.Undo());
        CHECK(val == 10);
        CHECK(stack.CanRedo());
    }

    // 2. TransformGizmo 父子节点世界轴 Delta 变换 + 近平行射线防 NaN
    {
        TransformComponent childTf;
        childTf.position = Vec3(0.0f);
        // 父节点位于 (10, 0, 0) 并绕 Y 轴旋转 90°
        const Mat4 parentWorld = glm::translate(Mat4(1.0f), Vec3(10.0f, 0.0f, 0.0f)) *
                                 glm::rotate(Mat4(1.0f), glm::radians(90.0f), Vec3(0.0f, 1.0f, 0.0f));
        TransformGizmo::ApplyDelta(childTf, GizmoMode::Translate, GizmoSpace::World, Vec3(1.0f, 0.0f, 0.0f), parentWorld);
        const Vec3 worldPos = Vec3(parentWorld * Vec4(childTf.position, 1.0f));
        CHECK(worldPos.x == doctest::Approx(11.0f).epsilon(0.01));
        CHECK(worldPos.z == doctest::Approx(0.0f).epsilon(0.01));

        TransformGizmo gizmo;
        gizmo.SetMode(GizmoMode::Translate);
        // 近平行射线（沿着 +X 方向发射）应有限无 NaN 返回
        const Ray parallelRay{Vec3(-5.0f, 0.0f, 0.0f), Vec3(1.0f, 0.0f, 0.0f)};
        const GizmoAxis picked = gizmo.PickAxis(parallelRay, childTf, 1.0f, parentWorld);
        CHECK((picked == GizmoAxis::X || picked == GizmoAxis::None));
    }

    // 3. EditorCommandRegistry JSON-RPC 2.0 校验 + 路径穿越保护 + AiAutomationBridge HTTP 鉴权/CSRF 防护
    if (vipterra::test::HasVulkanDevice()) {
        EngineConfig cfg;
        cfg.headless = true;
        cfg.enableAudioNullFallback = true;
        cfg.enableValidation = false;
        cfg.project.windowWidth = 320;
        cfg.project.windowHeight = 180;
        cfg.startPlaying = false;

        EngineApp app;
        REQUIRE(app.Initialize(cfg));

        TransformGizmo gizmo;
        UndoRedoStack undo;
        Entity selected = Entity::Null();
        CameraViewOverride editorCam;
        EditorCommandRegistry reg;
        reg.RegisterDefaults({ &app, &gizmo, &undo, &selected, &editorCam, nullptr, nullptr, nullptr });

        const Json emptyBatch = reg.HandleJsonRpc(Json::array());
        REQUIRE(emptyBatch.contains("error"));
        CHECK(emptyBatch["error"]["code"].get<int>() == -32600);

        const Json badParams = reg.HandleJsonRpc({ {"jsonrpc", "2.0"}, {"id", 10}, {"method", "scene.summary"}, {"params", 123} });
        REQUIRE(badParams.contains("error"));
        CHECK(badParams["error"]["code"].get<int>() == -32602);

        CHECK(reg.Execute("project.create_game", { {"name", "../Escape"}, {"baseDir", "test_output_reg_cmd"} }).value("ok", true) == false);
        CHECK(reg.Execute("project.create_game", { {"name", "CON"}, {"baseDir", "test_output_reg_cmd"} }).value("ok", true) == false);
        CHECK(reg.Execute("camera.set_editor_view", { {"position", {1, 2, 3}}, {"target", {1, 2, 3}} }).value("ok", true) == false);

        AiAutomationBridge bridge;
        int boundPort = 0;
        for (int p = 48210; p <= 48260; ++p) {
            if (bridge.StartHttpServer(p)) {
                boundPort = p;
                break;
            }
        }
        REQUIRE(boundPort > 0);
        // 同端口二次启动必须同步失败返回 false
        AiAutomationBridge duplicate;
        CHECK_FALSE(duplicate.StartHttpServer(boundPort));

        // 含 Origin 请求头的跨站请求必须被 403 拒绝
        const std::string csrfResp = SendLocalhostHttpRequest(
            boundPort,
            "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(boundPort) +
            "\r\nOrigin: http://evil.example\r\nContent-Length: 2\r\n\r\n{}"
        );
        CHECK(csrfResp.find("403 Forbidden") != std::string::npos);

        // 合法本地 POST /rpc 请求在主线程 PumpPendingRequests 下返回 200 OK
        const std::string payload = R"({"jsonrpc":"2.0","id":77,"method":"scene.summary","params":{}})";
        const std::string rawReq =
            "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(boundPort) +
            "\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload;
        std::string rpcResp;
        std::thread clientThread([&]() { rpcResp = SendLocalhostHttpRequest(boundPort, rawReq); });
        for (int iter = 0; iter < 100; ++iter) {
            bridge.PumpPendingRequests(reg);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        clientThread.join();
        CHECK(rpcResp.find("200 OK") != std::string::npos);
        CHECK(rpcResp.find("\"id\":77") != std::string::npos);

        bridge.StopHttpServer();
        app.Shutdown();
        std::error_code ec;
        fs::remove_all("test_output_reg_cmd", ec);
    }

    // 4. GameExporter 校验：复制着色器文件数 > 0、禁止导出到源码目录内部、Windows 保留名 CON 安全转义
    const std::string runtimeBin = GameExporter::LocateShippingRuntimeBinary();
    if (!runtimeBin.empty()) {
        std::error_code ec;
        fs::remove_all("test_output_exp_guard", ec);
        fs::remove_all("test_output_exp_src", ec);
        {
            World scene;
            Entity cam = scene.CreateEntity("MainCam");
            scene.AddComponent<CameraComponent>(cam).isPrimary = true;
            REQUIRE(SceneSerializer::SaveScene(scene, "test_output_exp_src/scenes/main.vscene").ok);
        }

        ExportOptions insideSrc;
        insideSrc.gameName = "BadSelf";
        insideSrc.projectSourceDir = "test_output_exp_src";
        insideSrc.outputDir = "test_output_exp_src/scenes/nested_out";
        CHECK_FALSE(GameExporter::Export(insideSrc).ok);

        ExportOptions reserved;
        reserved.gameName = "CON";
        reserved.projectSourceDir = "test_output_exp_src";
        reserved.entryScene = "scenes/main.vscene";
        reserved.outputDir = "test_output_exp_guard";
        reserved.runSmokeTest = false;
        const ExportReport rep = GameExporter::Export(reserved);
        CHECK(rep.ok);
        CHECK(rep.copiedAssetFiles > 0u);
        const std::string exeBase = fs::u8path(rep.exportedExecutablePath).filename().string();
        CHECK(exeBase.rfind("_CON", 0) == 0);

        fs::remove_all("test_output_exp_guard", ec);
        fs::remove_all("test_output_exp_src", ec);
    }
}

#endif // VIPTERRA_HAS_EDITOR_TESTS
