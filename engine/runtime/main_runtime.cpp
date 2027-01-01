/**
 * @file main_runtime.cpp
 * @brief VIPTERRA 运行时统一入口
 * @details
 *  - 编译为 vipterra_runtime（VIPTERRA_ENABLE_EDITOR=0, VIPTERRA_SHIPPING=1）：纯发布态，零编辑功能与零 ImGui 依赖
 *  - 编译为 vipterra_runtime_dev（VIPTERRA_ENABLE_EDITOR=1）：开发态，嵌入 EditorLayer，按 F1 切换显示
 */

#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/runtime/EngineApp.h"
#include "vipterra/runtime/EmbeddedGameBundle.h"
#include "vipterra/runtime/ProjectConfig.h"
#include "vipterra/rhi/ShaderCompiler.h"

#if VIPTERRA_ENABLE_EDITOR
#include "vipterra/editor/EditorLayer.h"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#if defined(_MSC_VER) && defined(__AVX2__)
#include <intrin.h>
namespace {
bool CpuSupportsAvx2() noexcept {
    int info[4]{};
    __cpuid(info, 0);
    if (info[0] < 7) return false;
    int info1[4]{};
    __cpuid(info1, 1);
    const bool hasOsXsave = (info1[2] & (1 << 27)) != 0;
    if (!hasOsXsave) return false;
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ULL) != 0x6ULL) return false; // 需 OS 支持 XMM + YMM 状态保存
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
}
} // namespace
#endif

namespace {

#if defined(_WIN32) && VIPTERRA_SHIPPING
std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 1) return {};
    std::wstring result(static_cast<std::size_t>(length - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), length);
    return result;
}

void ShowStartupErrorDialog(const std::string& title, const std::string& message) {
    const std::wstring wideTitle = Utf8ToWide(title.empty() ? std::string("VIPTERRA") : title);
    const std::wstring wideMessage = Utf8ToWide(message);
    MessageBoxW(nullptr, wideMessage.c_str(), wideTitle.c_str(), MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}
#endif

#if defined(_WIN32)
std::vector<std::string> GetUtf8Args(int argc, char** argv) {
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        std::vector<std::string> out;
        out.reserve(static_cast<std::size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            out.push_back(vipterra::FileSystem::NormalizePath(vipterra::fs::path(wargv[i]).u8string()));
        }
        LocalFree(wargv);
        return out;
    }
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    return out;
}
#endif

} // namespace

int main(int argc, char** argv) {
    using namespace vipterra;

#if defined(_MSC_VER) && defined(__AVX2__)
    if (!CpuSupportsAvx2()) {
        std::cerr << "[VIPTERRA] Fatal: CPU does not support AVX2 instructions required by this build.\n";
        return 1;
    }
#endif

#if defined(_WIN32)
    const std::vector<std::string> args = GetUtf8Args(argc, argv);
#else
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
#endif

    EngineConfig cfg;
    cfg.projectPath = "game.vipproj";
    cfg.startPlaying = true;
    int validationOverride = -1;
    std::string qualityOverride;
    float renderScaleOverride = -1.0f;
    int widthOverride = 0;
    int heightOverride = 0;
    int vsyncOverride = -1;
    bool profileSummary = false;
    bool explicitProject = false;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--project" && i + 1 < args.size()) {
            cfg.projectPath = args[++i];
            explicitProject = true;
        } else if (arg == "--scene" && i + 1 < args.size()) {
            cfg.sceneOverride = args[++i];
        } else if (arg == "--headless") {
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--null-audio") {
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--validation") {
            validationOverride = 1;
        } else if (arg == "--no-validation") {
            validationOverride = 0;
        } else if (arg == "--smoke-test-frames" && i + 1 < args.size()) {
            cfg.maxFrames = std::atoi(args[++i].c_str());
            cfg.headless = true;
            cfg.enableAudioNullFallback = true;
        } else if (arg == "--max-frames" && i + 1 < args.size()) {
            cfg.maxFrames = std::atoi(args[++i].c_str());
        } else if (arg == "--width" && i + 1 < args.size()) {
            widthOverride = std::atoi(args[++i].c_str());
        } else if (arg == "--height" && i + 1 < args.size()) {
            heightOverride = std::atoi(args[++i].c_str());
        } else if (arg == "--no-vsync") {
            vsyncOverride = 0;
        } else if (arg == "--vsync") {
            vsyncOverride = 1;
        } else if (arg == "--profile-summary") {
            profileSummary = true;
        } else if (arg == "--max-fps" && i + 1 < args.size()) {
            cfg.maxFps = std::atoi(args[++i].c_str());
        } else if (arg == "--quality" && i + 1 < args.size()) {
            qualityOverride = args[++i];
        } else if (arg == "--render-scale" && i + 1 < args.size()) {
            renderScaleOverride = static_cast<float>(std::atof(args[++i].c_str()));
        }
    }

#if VIPTERRA_SHIPPING
    // 单文件发布包：无显式 --project 时释放到当前用户的持久化目录，并只允许从该目录解析资源
    bool embeddedRun = false;
    EmbeddedPackageInfo embeddedInfo;
    if (!explicitProject) {
        const std::string selfPath = EmbeddedGameBundle::GetSelfExecutablePath();
        if (EmbeddedGameBundle::HasEmbeddedFooter(selfPath)) {
            std::string embeddedProjectPath;
            const Result bundleResult = EmbeddedGameBundle::PrepareSelf(embeddedProjectPath, &embeddedInfo);
            if (!bundleResult.ok) {
                const std::string message = "游戏资源释放失败：\n" + bundleResult.message;
                VIPTERRA_LOG_ERROR("Bundle", message);
#if defined(_WIN32)
                ShowStartupErrorDialog(embeddedInfo.gameName.empty() ? "VIPTERRA" : embeddedInfo.gameName, message);
#endif
                std::cerr << message << "\n";
                return 1;
            }
            embeddedRun = true;
            cfg.projectPath = embeddedProjectPath;
            const fs::path cacheDir = fs::u8path(embeddedProjectPath).parent_path() / "cache" / "shader_cache";
            ShaderCompiler::SetCacheDirectory(FileSystem::NormalizePath(cacheDir.u8string()));
            VIPTERRA_LOG_INFO(
                "Bundle",
                "Running self-contained package: ", embeddedInfo.gameName, " v", embeddedInfo.gameVersion,
                " (packageId=", embeddedInfo.packageId, ")"
            );
        }
    }
#endif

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
    } else if (explicitProject) {
        VIPTERRA_LOG_ERROR("Runtime", "Explicit --project manifest not found: ", cfg.projectPath);
        std::cerr << "[VIPTERRA] Error: Project manifest not found: " << cfg.projectPath << "\n";
        return 1;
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
    if (widthOverride > 0) cfg.project.windowWidth = static_cast<std::uint32_t>(widthOverride);
    if (heightOverride > 0) cfg.project.windowHeight = static_cast<std::uint32_t>(heightOverride);
    if (vsyncOverride >= 0) cfg.project.vsync = (vsyncOverride == 1);

#if VIPTERRA_SHIPPING
    cfg.enableValidation = (validationOverride == 1);
    VIPTERRA_LOG_INFO("Runtime", "Starting in Shipping mode (no editor): ", cfg.project.name);
#else
    if (validationOverride >= 0) cfg.enableValidation = (validationOverride == 1);
    VIPTERRA_LOG_INFO("Runtime", "Starting in Development mode (embedded editor, toggle with F1): ", cfg.project.name);
#endif

#if VIPTERRA_ENABLE_EDITOR
    editor::EditorLayer embeddedEditor;
    embeddedEditor.SetEmbeddedMode(true);
#endif
    EngineApp app;
#if VIPTERRA_ENABLE_EDITOR
    app.SetOverlay(&embeddedEditor);
#endif

    if (!app.Initialize(cfg)) {
#if VIPTERRA_SHIPPING && defined(_WIN32)
        if (embeddedRun) {
            ShowStartupErrorDialog(
                embeddedInfo.gameName.empty() ? std::string("VIPTERRA") : embeddedInfo.gameName,
                "游戏初始化失败。\n请确认显卡驱动支持 Vulkan，并查看用户数据目录下的日志信息。"
            );
        }
#endif
        return 1;
    }
    const int exitCode = app.Run();
    if (profileSummary) {
        const RenderStats& rs = app.GetRenderer().GetStats();
        std::cout << FrameProfiler::Instance().DumpSummaryJson() << "\n";
        std::cout << "[RenderStats] draws=" << rs.drawCalls
                  << " tris=" << rs.triangleCount
                  << " cpuRenderMs=" << rs.cpuRenderMs
                  << " gpuTotalMs=" << rs.gpuTotalMs
                  << " (shadow=" << rs.gpuShadowMs
                  << " depthNrm=" << rs.gpuDepthNormalMs
                  << " ssao=" << rs.gpuSsaoMs
                  << " mainPbr=" << rs.gpuMainPbrMs
                  << " post=" << rs.gpuPostMs
                  << " ui=" << rs.gpuUiMs << ")\n";
    }
    app.Shutdown();
    return exitCode;
}
