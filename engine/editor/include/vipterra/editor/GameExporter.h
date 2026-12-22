#pragma once
/**
 * @file GameExporter.h
 * @brief 发布态游戏导出器（剔除全部编辑功能，打包可执行文件、项目清单与全部资源）
 */

#include "vipterra/core/Types.h"

#include <string>

namespace vipterra::editor {

struct ExportOptions {
    std::string gameName = "VIPTERRAGame";
    std::string entryScene = "scenes/main.vscene";
    std::string outputDir = "export_test";
    std::string runtimeBinaryOverride; // 可选：显式指定编译好的 vipterra_runtime 路径
    std::string projectSourceDir;      // 可选：指定源游戏项目目录（默认使用当前项目根目录或工作目录）
    std::string assetsSourceDir = "assets";
    bool runSmokeTest = false;
    int smokeTestFrames = 5;
};

struct ExportReport {
    bool ok = false;
    std::string message;
    std::string exportedExecutablePath;
    std::string projectManifestPath;
    std::string exportManifestPath;
    std::size_t copiedAssetFiles = 0;
    bool smokeTestPassed = false;
};

class GameExporter {
public:
    /// 查找当前构建目录中的纯发布态 vipterra_runtime 可执行文件
    static std::string LocateShippingRuntimeBinary();

    /// 执行完整发布导出流程
    static ExportReport Export(const ExportOptions& options);
};

} // namespace vipterra::editor
