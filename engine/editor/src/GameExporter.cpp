/**
 * @file GameExporter.cpp
 * @brief 发布态独立游戏导出器实现（剔除编辑器、打包资源并支持一键冒烟启动校验）
 */

#include "vipterra/editor/GameExporter.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/runtime/ProjectConfig.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

namespace vipterra::editor {

using Json = nlohmann::json;

namespace {
bool EndsWithCI(const std::string& str, const char* suffix) {
    const std::size_t sLen = std::strlen(suffix);
    if (str.size() < sLen) return false;
    const std::size_t off = str.size() - sLen;
    for (std::size_t i = 0; i < sLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(str[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool ShouldSkipExportFile(const std::string& relStr) {
    if (relStr.find("shaders/cache/") != std::string::npos) return true;
    if (EndsWithCI(relStr, ".tmp") || EndsWithCI(relStr, ".log") || EndsWithCI(relStr, ".pdb")) return true;
    if (relStr == "imgui.ini" || EndsWithCI(relStr, "/imgui.ini") ||
        relStr == "vipterra_imgui.ini" || EndsWithCI(relStr, "/vipterra_imgui.ini")) {
        return true;
    }
    return false;
}

bool CopyFileIncremental(const fs::path& src, const fs::path& dst, std::error_code& ec) {
    if (fs::exists(dst, ec) && fs::is_regular_file(dst, ec)) {
        const auto sSize = fs::file_size(src, ec);
        const auto dSize = fs::file_size(dst, ec);
        const auto sTime = fs::last_write_time(src, ec);
        const auto dTime = fs::last_write_time(dst, ec);
        if (!ec && sSize == dSize && sTime == dTime) {
            return true; // 增量跳过未修改资产，保持零冗余磁盘复制
        }
    }
    fs::create_directories(dst.parent_path(), ec);
    return fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
}

std::string SanitizeExecutableStem(const std::string& rawName) {
    std::string clean;
    clean.reserve(rawName.size());
    for (unsigned char uc : rawName) {
        if (uc < 0x20u || uc == 0x7Fu ||
            uc == '/' || uc == '\\' || uc == ':' || uc == '*' ||
            uc == '?' || uc == '"' || uc == '<' || uc == '>' || uc == '|') {
            clean.push_back('_');
        } else {
            clean.push_back(static_cast<char>(uc));
        }
    }
    std::size_t pos = 0;
    while ((pos = clean.find("..", pos)) != std::string::npos) {
        clean.replace(pos, 2, "__");
    }
    while (!clean.empty() && (clean.front() == ' ' || clean.front() == '.')) {
        clean.erase(clean.begin());
    }
    while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.')) {
        clean.pop_back();
    }
    if (clean.empty()) return "VipterraGame";
    // 规避 Windows 保留设备名导致导出写入失败或打开设备句柄
    std::string upper;
    upper.reserve(clean.size());
    for (unsigned char ch : clean) {
        upper.push_back(static_cast<char>(std::toupper(ch)));
    }
    static const char* kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    for (const char* r : kReserved) {
        if (upper == r) {
            return std::string("_") + clean;
        }
    }
    return clean;
}

bool IsPathSameOrInside(const fs::path& candidate, const fs::path& root) {
    std::error_code ec;
    const fs::path cNorm = fs::weakly_canonical(candidate, ec).lexically_normal();
    const fs::path rNorm = fs::weakly_canonical(root, ec).lexically_normal();
    if (cNorm.empty() || rNorm.empty()) return false;
    if (cNorm == rNorm) return true;
    const fs::path rel = cNorm.lexically_relative(rNorm);
    if (rel.empty() || rel.is_absolute()) return false;
    auto it = rel.begin();
    return it != rel.end() && *it != "..";
}

int RunProcessDirect(const std::string& exePath, const std::string& projPath, int smokeTestFrames) {
    smokeTestFrames = std::max(1, smokeTestFrames);
#if defined(_WIN32)
    const std::wstring exeW = fs::u8path(exePath).wstring();
    const std::wstring projW = fs::u8path(projPath).wstring();
    std::wstring cmdLine = L"\"" + exeW + L"\" --project \"" + projW + L"\" --smoke-test-frames " + std::to_wstring(smokeTestFrames);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exeW.c_str(), &cmdLine[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    const DWORD waitRes = WaitForSingleObject(pi.hProcess, 60000);
    DWORD exitCode = 1;
    if (waitRes == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return -1;
    }
    if (waitRes != WAIT_OBJECT_0 || !GetExitCodeProcess(pi.hProcess, &exitCode)) {
        exitCode = 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::string framesStr = std::to_string(smokeTestFrames);
        std::string argProjFlag = "--project";
        std::string argFramesFlag = "--smoke-test-frames";
        std::string exeCopy = exePath;
        std::string projCopy = projPath;
        char* argv[] = {
            exeCopy.data(),
            argProjFlag.data(),
            projCopy.data(),
            argFramesFlag.data(),
            framesStr.data(),
            nullptr
        };
        execv(exePath.c_str(), argv);
        _exit(127);
    }
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            return -1;
        }
        if (r < 0) return -1;
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
}
} // namespace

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

    if (options.outputDir.empty()) {
        report.message = "Export outputDir cannot be empty.";
        return report;
    }

    const std::string engineShadersSrc = FileSystem::ResolveEnginePath("shaders");
    if (!FileSystem::Exists(engineShadersSrc)) {
        report.message = "Engine shaders directory not found: " + engineShadersSrc;
        return report;
    }

    const fs::path outPath = fs::u8path(options.outputDir);
    if (IsPathSameOrInside(outPath, fs::u8path(engineShadersSrc))) {
        report.message = "Export outputDir cannot be inside engine/shaders source directory.";
        return report;
    }

    const std::string projRoot = !options.projectSourceDir.empty()
        ? options.projectSourceDir
        : FileSystem::GetProjectRoot();
    const std::vector<std::string> projDirs = { options.assetsSourceDir, "scenes", "scripts", "prefabs" };
    if (!projRoot.empty()) {
        std::error_code rootEc;
        if (fs::weakly_canonical(outPath, rootEc) == fs::weakly_canonical(fs::u8path(projRoot), rootEc)) {
            report.message = "Export outputDir cannot equal project source directory.";
            return report;
        }
    }
    for (const auto& sub : projDirs) {
        if (sub.empty()) continue;
        const std::string resolvedSub = !projRoot.empty()
            ? FileSystem::NormalizePath((fs::u8path(projRoot) / fs::u8path(sub)).u8string())
            : FileSystem::ResolveAssetPath(sub);
        if (FileSystem::Exists(resolvedSub) && IsPathSameOrInside(outPath, fs::u8path(resolvedSub))) {
            report.message = "Export outputDir cannot be inside source directory: " + resolvedSub;
            return report;
        }
    }

    if (!FileSystem::EnsureDirectory(options.outputDir)) {
        report.message = "Unable to create export directory: " + options.outputDir;
        return report;
    }

    const std::string safeStem = SanitizeExecutableStem(options.gameName);
#if defined(_WIN32)
    const std::string dstExeName = safeStem + ".exe";
#else
    const std::string dstExeName = safeStem;
#endif
    const std::string dstExe = FileSystem::NormalizePath((outPath / dstExeName).u8string());
    if (!FileSystem::CopyFileOverwrite(runtimeSrc, dstExe)) {
        report.message = "Failed to copy shipping runtime: " + runtimeSrc + " -> " + dstExe;
        return report;
    }
#if !defined(_WIN32)
    {
        std::error_code permEc;
        fs::permissions(fs::u8path(dstExe),
                        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                        fs::perm_options::add, permEc);
    }
#endif
    report.exportedExecutablePath = dstExe;

    // 1. 复制引擎着色彩核 engine/shaders/ -> <outputDir>/engine/shaders/，确保纯发布包脱离开发机仍可编译/加载全部着色器
    std::size_t copiedShaderFiles = 0;
    {
        const fs::path srcShadersRoot = fs::u8path(engineShadersSrc);
        const fs::path dstShadersRoot = outPath / "engine/shaders";
        std::error_code iterEc;
        for (const auto& entry : fs::recursive_directory_iterator(srcShadersRoot, iterEc)) {
            if (!entry.is_regular_file()) continue;
            const fs::path rel = entry.path().lexically_relative(srcShadersRoot);
            if (rel.empty() || rel.is_absolute() || (!rel.empty() && *rel.begin() == "..")) continue;
            const std::string relStr = FileSystem::NormalizePath(rel.u8string());
            if (ShouldSkipExportFile(relStr)) continue;
            const fs::path dstFile = dstShadersRoot / rel;
            std::error_code copyEc;
            if (!CopyFileIncremental(entry.path(), dstFile, copyEc)) {
                report.message = "Failed to copy engine shader: " + relStr;
                return report;
            }
            ++copiedShaderFiles;
            ++report.copiedAssetFiles;
        }
        if (iterEc) {
            report.message = "Failed enumerating engine shaders directory: " + iterEc.message();
            return report;
        }
    }
    if (copiedShaderFiles == 0) {
        report.message = "No engine shaders found in: " + engineShadersSrc;
        return report;
    }

    // 2. 打包游戏项目资源目录（assets / scenes / scripts / prefabs，跳过 shader cache）
    for (const auto& sub : projDirs) {
        if (sub.empty()) continue;
        const std::string resolvedSub = !projRoot.empty()
            ? FileSystem::NormalizePath((fs::u8path(projRoot) / fs::u8path(sub)).u8string())
            : FileSystem::ResolveAssetPath(sub);
        if (!FileSystem::Exists(resolvedSub)) continue;

        const fs::path srcRoot = fs::u8path(resolvedSub);
        const fs::path dstRoot = outPath / fs::u8path(sub);
        std::error_code iterEc;
        for (const auto& entry : fs::recursive_directory_iterator(srcRoot, iterEc)) {
            if (!entry.is_regular_file()) continue;
            const fs::path rel = entry.path().lexically_relative(srcRoot);
            if (rel.empty() || rel.is_absolute() || (!rel.empty() && *rel.begin() == "..")) continue;
            const std::string relStr = FileSystem::NormalizePath(rel.u8string());
            if (ShouldSkipExportFile(relStr)) continue;

            const fs::path dstFile = dstRoot / rel;
            std::error_code copyEc;
            if (!CopyFileIncremental(entry.path(), dstFile, copyEc)) {
                report.message = "Failed to copy project asset: " + relStr;
                return report;
            }
            ++report.copiedAssetFiles;
        }
        if (iterEc) {
            report.message = "Failed enumerating project directory: " + resolvedSub;
            return report;
        }
    }

    // 写出游戏项目清单 game.vipproj（继承源项目的分辨率、VSync 与渲染默认值）
    ProjectConfig proj;
    if (!projRoot.empty()) {
        const std::string srcProjManifest = FileSystem::NormalizePath((fs::u8path(projRoot) / "project.vipproj").u8string());
        const std::string srcGameManifest = FileSystem::NormalizePath((fs::u8path(projRoot) / "game.vipproj").u8string());
        if (FileSystem::Exists(srcProjManifest)) {
            ProjectConfig::LoadFromFile(srcProjManifest, proj);
        } else if (FileSystem::Exists(srcGameManifest)) {
            ProjectConfig::LoadFromFile(srcGameManifest, proj);
        }
    }
    proj.name = options.gameName;
    proj.entryScene = FileSystem::NormalizePath(options.entryScene);
    const std::string projPath = FileSystem::NormalizePath((outPath / "game.vipproj").u8string());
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
    const std::string manifestPath = FileSystem::NormalizePath((outPath / "export_manifest.json").u8string());
    if (!FileSystem::WriteTextFile(manifestPath, manifest.dump(2))) {
        report.message = "Failed to write export manifest: " + manifestPath;
        return report;
    }
    report.exportManifestPath = manifestPath;

    // 可选：独立启动导出游戏做冒烟验证（直接派生子进程，绕过 Shell 防命令注入）
    if (options.runSmokeTest) {
        const std::string absExe = FileSystem::NormalizePath(fs::absolute(fs::u8path(dstExe)).u8string());
        const std::string absProj = FileSystem::NormalizePath(fs::absolute(fs::u8path(projPath)).u8string());
        const int exitCode = RunProcessDirect(absExe, absProj, options.smokeTestFrames);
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
