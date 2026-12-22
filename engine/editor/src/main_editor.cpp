/**
 * @file main_editor.cpp
 * @brief VIPTERRA 独立 3D 编辑器入口
 * @details
 *  支持 4 种启动模式：
 *   1. 默认 GUI 编辑器：vipterra_editor [--project game.vipproj] [--scene xxx.vscene]
 *   2. AI Batch 模式：vipterra_editor --headless --ai-batch cmds.json [--ai-out report.json]
 *   3. AI Stdio 模式：vipterra_editor --headless --ai-stdio
 *   4. AI HTTP 服务模式：vipterra_editor --ai-port 18080
 */

#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/editor/EditorLayer.h"
#include "vipterra/runtime/EngineApp.h"
#include "vipterra/runtime/ProjectConfig.h"

#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    using namespace vipterra;

    EngineConfig cfg;
    cfg.project.name = "VIPTERRA Editor";
    cfg.startPlaying = false;

    std::string aiBatchIn;
    std::string aiBatchOut;
    bool aiStdio = false;
    int aiPort = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--project" && i + 1 < argc) {
            cfg.projectPath = argv[++i];
        } else if (arg == "--scene" && i + 1 < argc) {
            cfg.sceneOverride = argv[++i];
        } else if (arg == "--headless") {
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--ai-batch" && i + 1 < argc) {
            aiBatchIn = argv[++i];
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--ai-out" && i + 1 < argc) {
            aiBatchOut = argv[++i];
        } else if (arg == "--ai-stdio") {
            aiStdio = true;
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--ai-port" && i + 1 < argc) {
            aiPort = std::atoi(argv[++i]);
        }
    }

    if (!cfg.projectPath.empty() && FileSystem::Exists(FileSystem::ResolveAssetPath(cfg.projectPath))) {
        const std::string resolvedProj = FileSystem::ResolveAssetPath(cfg.projectPath);
        const fs::path projParent = fs::u8path(resolvedProj).parent_path();
        if (!projParent.empty()) {
            FileSystem::SetProjectRoot(projParent.u8string());
        }
        ProjectConfig::LoadFromFile(resolvedProj, cfg.project);
    }

    EngineApp app;
    editor::EditorLayer editor;
    if (aiPort > 0) editor.EnableHttpBridge(aiPort);
    app.SetOverlay(&editor);

    if (!app.Initialize(cfg)) {
        return 1;
    }

    int exitCode = 0;
    if (!aiBatchIn.empty()) {
        const bool ok = editor::AiAutomationBridge::RunBatchFile(editor.GetCommandRegistry(), aiBatchIn, aiBatchOut);
        exitCode = ok ? 0 : 2;
    } else if (aiStdio) {
        editor::AiAutomationBridge::RunStdioLoop(editor.GetCommandRegistry());
    } else {
        exitCode = app.Run();
    }

    app.Shutdown();
    return exitCode;
}
