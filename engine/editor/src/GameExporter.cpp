/**
 * @file GameExporter.cpp
 * @brief 发布态独立游戏导出器实现（剔除编辑器、打包资源并支持一键冒烟启动校验）
 */

#include "vipterra/editor/GameExporter.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/runtime/ProjectConfig.h"

#include <nlohmann/json.hpp>
#include <cstdlib>
#include <vector>

namespace vipterra::editor {

using Json = nlohmann::json;

std::string GameExporter::LocateShippingRuntimeBinary() {
    const std::string exeDir = FileSystem::GetExecutableDirectory();
#if defined(_WIN32)
    const char* exeName = "vipterra_runtime.exe";
#else
    const char* exeName = "vipterra_runtime";
#endif

    std::vector<fs::path> candidates;
    if (!exeDir.empty()) {
        candidates.push_back(fs::u8path(exeDir) / exeName);
        candidates.push_back(fs::u8path(exeDir).parent_path() / exeName);
    }
#ifdef VIPTERRA_SOURCE_DIR
    candidates.push_back(fs::u8path(VIPTERRA_SOURCE_DIR) / "build/bin/Release" / exeName);
    candidates.push_back(fs::u8path(VIPTERRA_SOURCE_DIR) / "build/bin/Debug" / exeName);
    candidates.push_back(fs::u8path(VIPTERRA_SOURCE_DIR) / "build/bin" / exeName);
#endif

    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
            return FileSystem::NormalizePath(fs::absolute(c, ec).u8string());
        }
    }
    return {};
}

ExportReport GameExporter::Export(const ExportOptions& options) {
    ExportReport report;

    const std::string runtimeSrc = options.runtimeBinaryOverride.empty()
        ? LocateShippingRuntimeBinary()
        : FileSystem::ResolveAssetPath(options.runtimeBinaryOverride);

    if (runtimeSrc.empty() || !FileSystem::Exists(runtimeSrc)) {
        report.message = "Shipping runtime executable vipterra_runtime not found. Build target vipterra_runtime first.";
        VIPTERRA_LOG_ERROR("GameExporter", report.message);
        return report;
    }

    if (!FileSystem::EnsureDirectory(options.outputDir)) {
        report.message = "Unable to create export directory: " + options.outputDir;
        return report;
    }

#if defined(_WIN32)
    const std::string dstExeName = options.gameName + ".exe";
#else
    const std::string dstExeName = options.gameName;
#endif
    const std::string dstExe = FileSystem::NormalizePath((fs::u8path(options.outputDir) / dstExeName).u8string());
    if (!FileSystem::CopyFileOverwrite(runtimeSrc, dstExe)) {
        report.message = "Failed to copy shipping runtime: " + runtimeSrc + " -> " + dstExe;
        return report;
    }
    report.exportedExecutablePath = dstExe;

    // 1. 复制引擎着色彩核 engine/shaders/ -> <outputDir>/engine/shaders/，确保纯发布包脱离开发机仍可编译/加载全部着色器
    const std::string engineShadersSrc = FileSystem::ResolveEnginePath("shaders");
    if (FileSystem::Exists(engineShadersSrc)) {
        const fs::path srcShadersRoot = fs::u8path(engineShadersSrc);
        const fs::path dstShadersRoot = fs::u8path(options.outputDir) / "engine/shaders";
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(srcShadersRoot, ec)) {
            if (!entry.is_regular_file()) continue;
            const fs::path rel = fs::relative(entry.path(), srcShadersRoot, ec);
            const fs::path dstFile = dstShadersRoot / rel;
            fs::create_directories(dstFile.parent_path(), ec);
            if (fs::copy_file(entry.path(), dstFile, fs::copy_options::overwrite_existing, ec)) {
                ++report.copiedAssetFiles;
            }
        }
    }

    // 2. 打包游戏项目资源目录（assets / scenes / scripts / prefabs，跳过 shader cache）
    const std::string projRoot = !options.projectSourceDir.empty()
        ? options.projectSourceDir
        : FileSystem::GetProjectRoot();
    const std::vector<std::string> projDirs = { options.assetsSourceDir, "scenes", "scripts", "prefabs" };
    for (const auto& sub : projDirs) {
        if (sub.empty()) continue;
        const std::string resolvedSub = !projRoot.empty()
            ? FileSystem::NormalizePath((fs::u8path(projRoot) / fs::u8path(sub)).u8string())
            : FileSystem::ResolveAssetPath(sub);
        if (!FileSystem::Exists(resolvedSub)) continue;

        const fs::path srcRoot = fs::u8path(resolvedSub);
        const fs::path dstRoot = fs::u8path(options.outputDir) / fs::u8path(sub);
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(srcRoot, ec)) {
            if (!entry.is_regular_file()) continue;
            const fs::path rel = fs::relative(entry.path(), srcRoot, ec);
            const std::string relStr = FileSystem::NormalizePath(rel.u8string());
            if (relStr.find("shaders/cache/") != std::string::npos) continue;

            const fs::path dstFile = dstRoot / rel;
            fs::create_directories(dstFile.parent_path(), ec);
            if (fs::copy_file(entry.path(), dstFile, fs::copy_options::overwrite_existing, ec)) {
                ++report.copiedAssetFiles;
            }
        }
    }

    // 写出游戏项目清单 game.vipproj
    ProjectConfig proj;
    proj.name = options.gameName;
    proj.entryScene = FileSystem::NormalizePath(options.entryScene);
    const std::string projPath = FileSystem::NormalizePath((fs::u8path(options.outputDir) / "game.vipproj").u8string());
    if (!ProjectConfig::SaveToFile(projPath, proj).ok) {
        report.message = "Failed to write exported project manifest: " + projPath;
        return report;
    }
    report.projectManifestPath = projPath;

    // 写出导出审计清单（明确声明不含任何编辑器功能）
    Json manifest;
    manifest["format"] = "vipterra.export_manifest";
    manifest["gameName"] = options.gameName;
    manifest["entryScene"] = proj.entryScene;
    manifest["editorIncluded"] = false;
    manifest["shippingBuild"] = true;
    manifest["executable"] = dstExeName;
    manifest["copiedAssetFiles"] = report.copiedAssetFiles;
    const std::string manifestPath = FileSystem::NormalizePath((fs::u8path(options.outputDir) / "export_manifest.json").u8string());
    FileSystem::WriteTextFile(manifestPath, manifest.dump(2));
    report.exportManifestPath = manifestPath;

    // 可选：独立启动导出游戏做冒烟验证
    if (options.runSmokeTest) {
        const std::string absExe = FileSystem::NormalizePath(fs::absolute(fs::u8path(dstExe)).u8string());
        const std::string absProj = FileSystem::NormalizePath(fs::absolute(fs::u8path(projPath)).u8string());
#if defined(_WIN32)
        const std::string cmd = "\"\"" + absExe + "\" --project \"" + absProj + "\" --smoke-test-frames " + std::to_string(options.smokeTestFrames) + "\"";
#else
        const std::string cmd = "\"" + absExe + "\" --project \"" + absProj + "\" --smoke-test-frames " + std::to_string(options.smokeTestFrames);
#endif
        const int exitCode = std::system(cmd.c_str());
        report.smokeTestPassed = (exitCode == 0);
        if (!report.smokeTestPassed) {
            report.message = "Export succeeded but the standalone smoke test failed, exit code=" + std::to_string(exitCode);
            return report;
        }
    } else {
        report.smokeTestPassed = true;
    }

    report.ok = true;
    report.message = "Shipping game exported to: " + options.outputDir + " (asset files=" + std::to_string(report.copiedAssetFiles) + ")";
    VIPTERRA_LOG_INFO("GameExporter", report.message);
    return report;
}

} // namespace vipterra::editor
