/**
 * @file vipterra_pack.cpp
 * @brief VIPTERRA 单文件游戏发布工具：把纯发布运行时、项目资源与着色器封装为一个可执行文件
 */

#include "vipterra/core/FileSystem.h"
#include "vipterra/runtime/EmbeddedGameBundle.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace vipterra;

void PrintUsage(std::ostream& out) {
    out << "VIPTERRA single-file game packager\n"
        << "Usage:\n"
        << "  vipterra_pack --runtime <shipping-runtime.exe> --project <game-dir> --output <Game.exe>\n"
        << "                 [--engine <engine-dir>] [--game-name <name>] [--game-version <version>]\n"
        << "  vipterra_pack --inspect <Game.exe>\n"
        << "\n"
        << "Options:\n"
        << "  --runtime      未追加发布包的宿主运行时（Windows 建议用本游戏的无控制台 GUI 宿主）\n"
        << "  --project      游戏项目目录，必须包含 project.vipproj，并内嵌 assets/、scenes/、scripts/、prefabs/\n"
        << "  --engine       引擎根目录（其下需有 shaders/）；缺省使用编译期记录的引擎目录\n"
        << "  --output       输出的单文件游戏 exe 路径\n"
        << "  --game-name    写入发布包的游戏名；缺省读取 project.vipproj 的 name\n"
        << "  --game-version 写入发布包的游戏版本；缺省读取 project.vipproj 的 version\n"
        << "  --inspect      只读校验现有单文件发布包并打印摘要\n";
}

int InspectAndPrint(const std::string& path) {
    EmbeddedPackageInfo info;
    const Result result = EmbeddedGameBundle::InspectExecutable(path, info);
    if (!result.ok) {
        std::cerr << "INSPECT FAILED: " << result.message << "\n";
        return 2;
    }
    std::uint64_t totalBytes = 0;
    for (const auto& file : info.files) totalBytes += file.size;
    std::cout << "PACK OK: name=\"" << info.gameName << "\" version=" << info.gameVersion
              << " packageId=" << info.packageId << " files=" << info.files.size()
              << " payloadBytes=" << totalBytes << " entryScene=" << info.entryScene << "\n";
    return 0;
}

int Run(const std::vector<std::string>& args) {
    if (args.size() <= 1) {
        PrintUsage(std::cout);
        return 1;
    }
    EmbeddedPackageOptions options;
    std::string inspectPath;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        auto needValue = [&](const char* option) -> const std::string* {
            if (i + 1 >= args.size()) {
                std::cerr << "Missing value for " << option << "\n";
                return nullptr;
            }
            return &args[++i];
        };
        if (arg == "--help" || arg == "-h") {
            PrintUsage(std::cout);
            return 0;
        } else if (arg == "--inspect") {
            const std::string* value = needValue("--inspect");
            if (!value) return 1;
            inspectPath = *value;
        } else if (arg == "--runtime") {
            const std::string* value = needValue("--runtime");
            if (!value) return 1;
            options.runtimeBinaryPath = *value;
        } else if (arg == "--project") {
            const std::string* value = needValue("--project");
            if (!value) return 1;
            options.projectDir = *value;
        } else if (arg == "--engine") {
            const std::string* value = needValue("--engine");
            if (!value) return 1;
            options.engineDir = *value;
        } else if (arg == "--output") {
            const std::string* value = needValue("--output");
            if (!value) return 1;
            options.outputExecutable = *value;
        } else if (arg == "--game-name") {
            const std::string* value = needValue("--game-name");
            if (!value) return 1;
            options.gameName = *value;
        } else if (arg == "--game-version") {
            const std::string* value = needValue("--game-version");
            if (!value) return 1;
            options.gameVersion = *value;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            PrintUsage(std::cerr);
            return 1;
        }
    }
    if (!inspectPath.empty()) {
        if (!options.runtimeBinaryPath.empty() || !options.outputExecutable.empty()) {
            std::cerr << "--inspect cannot be combined with --runtime/--output\n";
            return 1;
        }
        return InspectAndPrint(inspectPath);
    }
    if (options.runtimeBinaryPath.empty() || options.projectDir.empty() || options.outputExecutable.empty()) {
        std::cerr << "Missing required --runtime, --project or --output\n";
        PrintUsage(std::cerr);
        return 1;
    }
    const Result packed = EmbeddedGameBundle::Pack(options);
    if (!packed.ok) {
        std::cerr << "PACK FAILED: " << packed.message << "\n";
        return 2;
    }
    return InspectAndPrint(options.outputExecutable);
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> utf8Args;
    utf8Args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        utf8Args.push_back(std::filesystem::path(std::wstring(argv[i])).u8string());
    }
    return Run(utf8Args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    return Run(args);
}
#endif
