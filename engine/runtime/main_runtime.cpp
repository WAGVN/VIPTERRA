/**
 * @file main_runtime.cpp
 * @brief VIPTERRA 运行时统一入口
 * @details
 *  - 编译为 vipterra_runtime（VIPTERRA_ENABLE_EDITOR=0, VIPTERRA_SHIPPING=1）：纯发布态，零编辑功能与零 ImGui 依赖
 *  - 编译为 vipterra_runtime_dev（VIPTERRA_ENABLE_EDITOR=1）：开发态，嵌入 EditorLayer，按 F1 切换显示
 */

#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/runtime/EngineApp.h"
#include "vipterra/runtime/ProjectConfig.h"

#if VIPTERRA_ENABLE_EDITOR
#include "vipterra/editor/EditorLayer.h"
#endif

#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    using namespace vipterra;

    EngineConfig cfg;
    cfg.projectPath = "game.vipproj";
    cfg.startPlaying = true;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--project" && i + 1 < argc) {
            cfg.projectPath = argv[++i];
        } else if (arg == "--scene" && i + 1 < argc) {
            cfg.sceneOverride = argv[++i];
        } else if (arg == "--headless") {
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--null-audio") {
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--smoke-test-frames" && i + 1 < argc) {
            cfg.maxFrames = std::atoi(argv[++i]);
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        }
    }

    if (FileSystem::Exists(FileSystem::ResolveAssetPath(cfg.projectPath))) {
        const std::string resolvedProj = FileSystem::ResolveAssetPath(cfg.projectPath);
        const fs::path projParent = fs::u8path(resolvedProj).parent_path();
        if (!projParent.empty()) {
            FileSystem::SetProjectRoot(projParent.u8string());
        }
        const Result r = ProjectConfig::LoadFromFile(resolvedProj, cfg.project);
        if (!r.ok) {
            VIPTERRA_LOG_WARN("Runtime", "Failed to load project manifest, using defaults: ", r.message);
        }
    }

#if VIPTERRA_SHIPPING
    cfg.enableValidation = false;
    VIPTERRA_LOG_INFO("Runtime", "Starting in Shipping mode (no editor): ", cfg.project.name);
#else
    VIPTERRA_LOG_INFO("Runtime", "Starting in Development mode (embedded editor, toggle with F1): ", cfg.project.name);
#endif

    EngineApp app;
#if VIPTERRA_ENABLE_EDITOR
    editor::EditorLayer embeddedEditor;
    embeddedEditor.SetEmbeddedMode(true);
    app.SetOverlay(&embeddedEditor);
#endif

    if (!app.Initialize(cfg)) {
        return 1;
    }
    const int exitCode = app.Run();
    app.Shutdown();
    return exitCode;
}
