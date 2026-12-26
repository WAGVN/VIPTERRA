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
    cfg.projectPath = "game.vipproj";
    cfg.startPlaying = true;
    int validationOverride = -1;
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
        } else if (arg == "--null-audio") {
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--validation") {
            validationOverride = 1;
        } else if (arg == "--no-validation") {
            validationOverride = 0;
        } else if (arg == "--smoke-test-frames" && i + 1 < argc) {
            cfg.maxFrames = std::atoi(argv[++i]);
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--max-fps" && i + 1 < argc) {
            cfg.maxFps = std::atoi(argv[++i]);
        } else if (arg == "--quality" && i + 1 < argc) {
            qualityOverride = argv[++i];
        } else if (arg == "--render-scale" && i + 1 < argc) {
            renderScaleOverride = static_cast<float>(std::atof(argv[++i]));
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

#if VIPTERRA_SHIPPING
    cfg.enableValidation = (validationOverride == 1);
    VIPTERRA_LOG_INFO("Runtime", "Starting in Shipping mode (no editor): ", cfg.project.name);
#else
    if (validationOverride >= 0) cfg.enableValidation = (validationOverride == 1);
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
