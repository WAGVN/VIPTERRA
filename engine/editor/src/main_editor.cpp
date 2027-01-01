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

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>

#if defined(_MSC_VER) && defined(__AVX2__)
#include <intrin.h>
namespace {
bool CpuSupportsAvx2() noexcept {
    int info[4]{};
    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
}
} // namespace
#endif

int main(int argc, char** argv) {
    using namespace vipterra;

#if defined(_MSC_VER) && defined(__AVX2__)
    if (!CpuSupportsAvx2()) {
        std::cerr << "[VIPTERRA] Fatal: CPU does not support AVX2 instructions required by this build.\n";
        return 1;
    }
#endif

    EngineConfig cfg;
    cfg.project.name = "VIPTERRA Editor";
    cfg.startPlaying = false;

    std::string aiBatchIn;
    std::string aiBatchOut;
    bool aiStdio = false;
    int aiPort = 0;
    std::string qualityOverride;
    float renderScaleOverride = -1.0f;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--project" && i + 1 < argc) {
            cfg.projectPath = argv[++i];
        } else if (arg == "--scene" && i + 1 < argc) {
            cfg.sceneOverride = argv[++i];
        } else if (arg == "--headless") {
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--validation") {
            cfg.enableValidation = true;
        } else if (arg == "--no-validation") {
            cfg.enableValidation = false;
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
            if (aiPort < 1 || aiPort > 65535) {
                std::cerr << "[VIPTERRA] Invalid --ai-port (expected 1..65535): " << argv[i] << "\n";
                return 1;
            }
        } else if (arg == "--max-fps" && i + 1 < argc) {
            cfg.maxFps = std::atoi(argv[++i]);
        } else if (arg == "--quality" && i + 1 < argc) {
            qualityOverride = argv[++i];
        } else if (arg == "--render-scale" && i + 1 < argc) {
            renderScaleOverride = static_cast<float>(std::atof(argv[++i]));
        }
    }

    if (!cfg.projectPath.empty()) {
        const std::string resolvedProj = FileSystem::ResolveAssetPath(cfg.projectPath);
        if (!FileSystem::Exists(resolvedProj)) {
            VIPTERRA_LOG_ERROR("Editor", "Explicit project file does not exist: ", cfg.projectPath);
            return 1;
        }
        const fs::path projParent = fs::u8path(resolvedProj).parent_path();
        if (!projParent.empty()) {
            FileSystem::SetProjectRoot(projParent.u8string());
        }
        const Result loadRes = ProjectConfig::LoadFromFile(resolvedProj, cfg.project);
        if (!loadRes.ok) {
            VIPTERRA_LOG_ERROR("Editor", "Failed to load project config: ", loadRes.message);
            return 1;
        }
    }

    if (!qualityOverride.empty()) {
        if (qualityOverride == "low") ApplyQualityPreset(cfg.project.renderDefaults, RenderQualityPreset::Low);
        else if (qualityOverride == "medium") ApplyQualityPreset(cfg.project.renderDefaults, RenderQualityPreset::Medium);
        else if (qualityOverride == "high") ApplyQualityPreset(cfg.project.renderDefaults, RenderQualityPreset::High);
        else if (qualityOverride == "ultra") ApplyQualityPreset(cfg.project.renderDefaults, RenderQualityPreset::Ultra);
    }
    if (renderScaleOverride > 0.0f) {
        cfg.project.renderDefaults.qualityPreset = RenderQualityPreset::Custom;
        cfg.project.renderDefaults.renderScale = std::clamp(renderScaleOverride, 0.5f, 1.0f);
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
