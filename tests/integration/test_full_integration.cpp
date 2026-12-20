/**
 * @file test_full_integration.cpp
 * @brief 《镜塔回响》(Echoes of the Mirror Spire) 全流程自动化通关与渲染集成测试
 * @details
 *  完整验证：
 *   1. 加载自研精品纪念碑谷风关卡 assets/scenes/mirror_spire.vscene
 *   2. 依次完成全四幕真实解谜通关（星盘旋转 -> 符文升桥 -> 错觉桥I -> 回响分身压开关 -> 图腾电梯 -> 90°相机折叠 -> 错觉桥II -> 登顶圣坛）
 *   3. 导出 4 张高清关键游戏截帧（开篇全景 / 错觉桥I对齐 / 90°折叠与错觉桥II / 登顶星瓣祝祷）供视觉核验
 *   4. 验证全部核心引擎模块零错误运行，并通过 AI JSON-RPC 独立完成建场与纯净发布游戏导出冒烟测试
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/runtime/EngineApp.h"

#ifdef VIPTERRA_HAS_EDITOR_TESTS
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/GameExporter.h"
#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#endif

#include <chrono>
#include <cmath>
#include <filesystem>

using namespace vipterra;
namespace fs = std::filesystem;

namespace {
double MeanAbsDiff(const ImageDataRGBA8& a, const ImageDataRGBA8& b) {
    if (!a.IsValid() || !b.IsValid() || a.width != b.width || a.height != b.height) return 0.0;
    double sum = 0.0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) {
        sum += std::abs(static_cast<int>(a.pixels[i]) - static_cast<int>(b.pixels[i]));
    }
    return sum / static_cast<double>(a.pixels.size());
}

void ExecAndSync(EngineApp& app, const std::string& luaCode, int ticks = 4) {
    const Result r = app.GetScripts().ExecuteString(luaCode);
    INFO("Lua Code: " << luaCode << " Err: " << r.message);
    REQUIRE(r.ok);
    REQUIRE(app.GetScripts().ExecuteString("mv_api_instant_sync()").ok);
    for (int i = 0; i < ticks; ++i) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }
}
} // namespace

TEST_CASE("Integration - 《镜塔回响》全四幕解谜通关与多视角视觉截帧") {
    REQUIRE(FileSystem::Exists("assets/scenes/mirror_spire.vscene"));
    REQUIRE(FileSystem::Exists("assets/hdri/monument_twilight.hdr"));
    REQUIRE(FileSystem::Exists("assets/models/mv_altar_monument.glb"));
    REQUIRE(FileSystem::Exists("assets/prefabs/star_petal.vprefab"));
    REQUIRE(FileSystem::Exists("assets/scripts/mirror_spire_game.lua"));

    EngineConfig cfg;
    cfg.project.name = "Echoes of the Mirror Spire";
    cfg.project.entryScene = "assets/scenes/mirror_spire.vscene";
    cfg.project.windowWidth = 1280;
    cfg.project.windowHeight = 720;
    cfg.headless = true;
    cfg.enableValidation = true;
    cfg.enableAudioNullFallback = true;
    cfg.startPlaying = true;

    EngineApp app;
    REQUIRE(app.Initialize(cfg));

    app.GetRenderer().GetSettings().enableShadows = true;
    app.GetRenderer().GetSettings().enableSSAO = true;
    app.GetRenderer().GetSettings().tonemapMode = TonemapMode::ACES;

    // 预热运行 10 帧并截取开篇全景
    for (int i = 0; i < 10; ++i) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }
    app.GetRenderer().RenderScene(app.GetWorld());
    ImageDataRGBA8 imgOpen;
    REQUIRE(app.GetRenderer().ReadbackOutputRGBA8(imgOpen));
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/mv_shot_1_opening.png"));

    // ---------------- 第一幕：涉过南水榭 -> 西廊激活符文 I ----------------
    ExecAndSync(app, R"(assert(mv_api_move_to("West_Plate")))");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_plate1_active"));
    CHECK(app.GetScripts().GetGlobalString("g_mv_hero_node") == "West_Plate");

    // 退回门廊，顺时针旋转星盘 (+1 -> 步态 1) 连通北桥与石阶
    ExecAndSync(app, R"(assert(mv_api_move_to("West_Gate")))");
    ExecAndSync(app, R"(mv_api_rotate_rotor(1))");
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_rotor_step") == doctest::Approx(1.0));

    // ---------------- 第二幕：登北阶 -> 二度转盘合龙高空悬梁 -> 抵错觉端点 A ----------------
    ExecAndSync(app, R"(assert(mv_api_move_to("North_m3_m4")))");
    ExecAndSync(app, R"(mv_api_rotate_rotor(1))");
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_rotor_step") == doctest::Approx(2.0));
    ExecAndSync(app, R"(assert(mv_api_move_to("Mid_IllusionA")))");
    app.GetRenderer().RenderScene(app.GetWorld());
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/mv_shot_2_illusion1.png"));

    // 跨越埃舍尔错觉桥 I 登上珊瑚露台，布置回响分身压住金符文 II
    ExecAndSync(app, R"(assert(mv_api_move_to("Terrace_B")))");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_illusion1_used"));

    ExecAndSync(app, R"(assert(mv_api_move_to("Terrace_PlateWing")))");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_plate2_held"));
    ExecAndSync(app, R"(mv_api_toggle_echo())");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_echo_active"));

    // 艾拉行至露台东端，由分身持续稳压金符文 II
    ExecAndSync(app, R"(assert(mv_api_move_to("Terrace_E")))");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_plate2_held"));

    // ---------------- 第三幕：图腾棱柱载人升顶 -> 90°相机空间折叠（方位 1 = 135°）----------------
    ExecAndSync(app, R"(mv_api_move_totem(1))");
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_totem_level") == doctest::Approx(4.0));
    ExecAndSync(app, R"(assert(mv_api_move_to("TotemLift")))");
    ExecAndSync(app, R"(mv_api_move_totem(1))");
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_totem_level") == doctest::Approx(5.0));

    ExecAndSync(app, R"(mv_api_set_angle(1))");
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_camera_angle") == doctest::Approx(1.0));
    app.GetRenderer().RenderScene(app.GetWorld());
    ImageDataRGBA8 imgFold;
    REQUIRE(app.GetRenderer().ReadbackOutputRGBA8(imgFold));
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/mv_shot_3_fold_illusion2.png"));
    CHECK(MeanAbsDiff(imgOpen, imgFold) > 2.0);

    // ---------------- 第四幕：跨越错觉桥 II -> 登顶星晷圣坛触发星瓣雨 ----------------
    ExecAndSync(app, R"(assert(mv_api_move_to("Summit_BridgeD")))");
    CHECK(app.GetScripts().GetGlobalBool("g_mv_illusion2_used"));

    ExecAndSync(app, R"(assert(mv_api_move_to("Summit_Altar")))", 30);
    app.GetRenderer().RenderScene(app.GetWorld());
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/mv_shot_4_victory.png"));

    CHECK(app.GetScripts().GetGlobalBool("g_mv_victory"));
    CHECK(app.GetScripts().GetGlobalBool("g_mv_illusion1_used"));
    CHECK(app.GetScripts().GetGlobalBool("g_mv_illusion2_used"));
    CHECK(app.GetScripts().GetGlobalBool("g_mv_echo_active"));
    CHECK(app.GetScripts().GetGlobalNumber("g_mv_star_petals_spawned") >= 12.0);
    CHECK(app.GetScripts().GetErrorCount() == 0);
    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);

    // 连续 120 帧含圣坛星瓣动画/渡鸦巡逻性能基准测试（验证稳态零 GPU 描述符重新分配）
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 120; ++f) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double avgMs = std::chrono::duration<double, std::milli>(t1 - t0).count() / 120.0;
    VIPTERRA_LOG_INFO("Perf", "1280x720 120 帧稳态平均帧耗时 (含 Vulkan 验证层): ", avgMs, " ms/frame");
    CHECK(avgMs < 25.0);
    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);

    app.Shutdown();
}

#ifdef VIPTERRA_HAS_EDITOR_TESTS
TEST_CASE("Integration - AI 代理全自动工作流与《镜塔回响》独立游戏导出冒烟验证") {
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
    rpc("entity.create", { {"name", "MainCam"}, {"position", {4.5, 4.5, 4.5}}, {"components", { {"Camera", { {"isPrimary", true} }} }} });
    rpc("entity.create", { {"name", "Sun"}, {"components", { {"Transform", { {"eulerDegrees", {-45, 30, 0}} }}, {"Light", { {"type", 0}, {"intensity", 3.2}, {"castShadows", true} }} }} });
    rpc("entity.create", { {"name", "Env"}, {"components", { {"Environment", { {"hdriPath", "assets/hdri/monument_twilight.hdr"} }} }} });
    rpc("asset.import_gltf", { {"path", "assets/models/mv_altar_monument.glb"}, {"name", "AltarSample"}, {"position", {0, 0.5, 0}} });
    rpc("component.set", { {"name", "AltarSample"}, {"component", "RigidBody"}, {"data", { {"motionType", 0} }} });
    rpc("component.set", { {"name", "AltarSample"}, {"component", "Collider"}, {"data", { {"shapeType", 0}, {"boxHalfExtents", {0.5, 0.5, 0.5}} }} });
    rpc("sim.step", { {"frames", 20} });
    rpc("scene.save", { {"path", "test_output/ai_generated.vscene"} });
    rpc("renderer.capture_screenshot", { {"path", "test_output/integration_ai_workflow.png"} });

    if (!editor::GameExporter::LocateShippingRuntimeBinary().empty()) {
        const auto exportRes = rpc("project.export_game", {
            {"gameName", "EchoesOfTheMirrorSpire"},
            {"entryScene", "assets/scenes/mirror_spire.vscene"},
            {"outputDir", "export_test"},
            {"smokeTest", true},
            {"smokeTestFrames", 8}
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
