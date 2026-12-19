/**
 * @file test_full_integration.cpp
 * @brief VIPTERRA 全功能端到端集成测试
 * @details
 *  完整验证：
 *   1. 加载全功能集成场景 assets/scenes/integration_showcase.vscene
 *   2. 真实运行 NVRHI-Vulkan + JoltPhysics + miniaudio + Lua 90 帧
 *   3. 验证全部 Lua API 套件 100% 通过、物理落体与碰撞/触发器回调触发、零验证错误
 *   4. 导出 3 张关键截帧供人工视觉核验（完整 PBR+IBL+软阴影+SSAO+ACES / 关闭 SSAO / 编辑器 Gizmo 视角）
 *   5. 端到端 AI JSON-RPC 独立完成：建场景 -> 导入 glTF -> 加载 HDRI -> 物理步进 -> 截帧 -> 导出纯发布游戏 -> 冒烟运行通过
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "vipterra/core/FileSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/runtime/EngineApp.h"

#ifdef VIPTERRA_HAS_EDITOR_TESTS
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/GameExporter.h"
#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#endif

#include <cmath>

using namespace vipterra;

namespace {
double MeanAbsDiff(const ImageDataRGBA8& a, const ImageDataRGBA8& b) {
    if (!a.IsValid() || !b.IsValid() || a.width != b.width || a.height != b.height) return 0.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) {
        sum += std::abs(static_cast<int>(a.pixels[i]) - static_cast<int>(b.pixels[i]));
    }
    return sum / static_cast<double>(a.pixels.size());
}
} // namespace

TEST_CASE("Integration - 全功能场景 90 帧完整运行与多视角视觉截帧") {
    REQUIRE(FileSystem::Exists("assets/scenes/integration_showcase.vscene"));
    REQUIRE(FileSystem::Exists("assets/hdri/studio_small_08_1k.hdr"));
    REQUIRE(FileSystem::Exists("assets/models/pbr_showcase_orb.glb"));

    EngineConfig cfg;
    cfg.project.name = "VIPTERRA Integration";
    cfg.project.entryScene = "assets/scenes/integration_showcase.vscene";
    cfg.project.windowWidth = 960;
    cfg.project.windowHeight = 540;
    cfg.headless = true;
    cfg.enableValidation = true;
    cfg.enableAudioNullFallback = true;
    cfg.startPlaying = true;

    EngineApp app;
    REQUIRE(app.Initialize(cfg));

    // 导入 glTF PBR 模型到场景中心，验证完整纹理与法线贴图渲染效果
    const Entity orb = app.GetAssets().ImportGltfIntoWorld(app.GetWorld(), "assets/models/pbr_showcase_orb.glb", "ShowcaseOrb");
    REQUIRE(app.GetWorld().IsAlive(orb));
    app.GetWorld().GetComponent<TransformComponent>(orb)->position = Vec3(0.0f, 0.95f, 0.2f);
    TransformSystem::UpdateAll(app.GetWorld());

    // 监听物理碰撞与触发器事件
    int collisionCount = 0;
    int triggerCount = 0;
    app.GetEventBus().Subscribe<PhysicsContactEvent>([&](const PhysicsContactEvent& ev) {
        if (ev.type == PhysicsEventType::CollisionEnter) ++collisionCount;
        if (ev.type == PhysicsEventType::TriggerEnter) ++triggerCount;
    });

    const Entity fallingBall = app.GetWorld().FindEntityByName("FallingPhysicsBall");
    REQUIRE(app.GetWorld().IsAlive(fallingBall));
    const float startY = app.GetWorld().GetComponent<TransformComponent>(fallingBall)->position.y;

    for (int i = 0; i < 90; ++i) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }

    // 1. 校验 Lua 全 API 集成测试套件 100% 通过
    CHECK(app.GetScripts().GetGlobalBool("g_suite_created"));
    CHECK(app.GetScripts().GetGlobalBool("g_suite_started"));
    CHECK(app.GetScripts().GetGlobalBool("g_suite_api_checked"));
    CHECK(app.GetScripts().GetGlobalNumber("g_suite_passed") >= 18.0);
    CHECK(app.GetScripts().GetGlobalNumber("g_suite_failed") == 0.0);
    CHECK(app.GetScripts().GetErrorCount() == 0);

    // 2. 校验真实 Jolt 物理落体、碰撞与触发器回调
    const float endY = app.GetWorld().GetComponent<TransformComponent>(fallingBall)->position.y;
    CHECK(endY < startY - 2.0f);
    CHECK(collisionCount >= 1);
    CHECK(triggerCount >= 1);

    // 3. 导出完整 PBR + Poly Haven IBL + 软阴影 + SSAO + ACES 截帧
    app.GetRenderer().GetSettings().enableShadows = true;
    app.GetRenderer().GetSettings().enableSSAO = true;
    app.GetRenderer().GetSettings().tonemapMode = TonemapMode::ACES;
    app.GetRenderer().RenderScene(app.GetWorld());
    ImageDataRGBA8 imgFull;
    REQUIRE(app.GetRenderer().ReadbackOutputRGBA8(imgFull));
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/integration_pbr_full.png"));

    // 4. 关闭 SSAO 对比截帧
    app.GetRenderer().GetSettings().enableSSAO = false;
    app.GetRenderer().RenderScene(app.GetWorld());
    ImageDataRGBA8 imgNoSsao;
    REQUIRE(app.GetRenderer().ReadbackOutputRGBA8(imgNoSsao));
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/integration_no_ssao.png"));
    CHECK(MeanAbsDiff(imgFull, imgNoSsao) > 0.2);

    // 5. 导出带编辑器网格与 3D 变换 Gizmo 的视图截帧
#ifdef VIPTERRA_HAS_EDITOR_TESTS
    app.GetRenderer().GetSettings().enableSSAO = true;
    app.GetRenderer().GetSettings().drawGrid = true;
    editor::TransformGizmo gizmo;
    gizmo.SetMode(editor::GizmoMode::Translate);
    DebugDraw dbg;
    gizmo.Draw(dbg, *app.GetWorld().GetComponent<TransformComponent>(orb), Vec3(0.0f, 2.8f, 7.6f));
    app.GetRenderer().RenderScene(app.GetWorld(), nullptr, &dbg);
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/integration_editor_gizmo.png"));
#endif

    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);
    app.Shutdown();
}

#ifdef VIPTERRA_HAS_EDITOR_TESTS
TEST_CASE("Integration - AI 代理全自动工作流与独立发布游戏导出运行验证") {
    EngineConfig cfg;
    cfg.headless = true;
    cfg.enableAudioNullFallback = true;
    cfg.enableValidation = true;
    cfg.project.windowWidth = 640;
    cfg.project.windowHeight = 360;
    cfg.startPlaying = false;

    EngineApp app;
    REQUIRE(app.Initialize(cfg));

    editor::TransformGizmo gizmo;
    editor::UndoRedoStack undo;
    Entity selected = Entity::Null();
    CameraViewOverride editorCam;
    editor::EditorCommandRegistry reg;
    reg.RegisterDefaults({ &app, &gizmo, &undo, &selected, &editorCam, nullptr, nullptr, nullptr });

    auto rpc = [&](const std::string& method, const editor::Json& params) {
        const auto res = reg.HandleJsonRpc({ {"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params} });
        INFO("RPC Method: " << method << " Resp: " << res.dump());
        REQUIRE_FALSE(res.contains("error"));
        return res["result"];
    };

    rpc("scene.new", {});
    rpc("entity.create", { {"name", "MainCam"}, {"position", {0, 2.5, 6.5}}, {"components", { {"Camera", { {"isPrimary", true} }} }} });
    rpc("entity.create", { {"name", "Sun"}, {"components", { {"Transform", { {"eulerDegrees", {-45, 30, 0}} }}, {"Light", { {"type", 0}, {"intensity", 3.2}, {"castShadows", true} }} }} });
    rpc("entity.create", { {"name", "Env"}, {"components", { {"Environment", { {"hdriPath", "assets/hdri/studio_small_08_1k.hdr"} }} }} });
    rpc("asset.import_gltf", { {"path", "assets/models/pbr_crate.glb"}, {"name", "HeroCrate"}, {"position", {0, 1.5, 0}} });
    rpc("component.set", { {"name", "HeroCrate"}, {"component", "RigidBody"}, {"data", { {"motionType", 1}, {"mass", 2.0} }} });
    rpc("component.set", { {"name", "HeroCrate"}, {"component", "Collider"}, {"data", { {"shapeType", 0}, {"boxHalfExtents", {0.5, 0.5, 0.5}} }} });
    rpc("sim.step", { {"frames", 30} });
    rpc("scene.save", { {"path", "test_output/ai_generated.vscene"} });
    rpc("renderer.capture_screenshot", { {"path", "test_output/integration_ai_workflow.png"} });

    if (!editor::GameExporter::LocateShippingRuntimeBinary().empty()) {
        const auto exportRes = rpc("project.export_game", {
            {"gameName", "VipterraAiGame"},
            {"entryScene", "assets/scenes/integration_showcase.vscene"},
            {"outputDir", "export_test"},
            {"smokeTest", true},
            {"smokeTestFrames", 6}
        });
        CHECK(exportRes["exported"].get<bool>());
        CHECK(exportRes["smokeTestPassed"].get<bool>());
        std::error_code ec;
        fs::remove_all("export_test", ec);
    }

    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);
    app.Shutdown();
}
#endif
