#pragma once
/**
 * @file EmbeddedGameBundle.h
 * @brief 单文件发布包：把运行时、游戏资源与引擎着色器封装进一个可直接运行的可执行文件
 * @details
 *  - 打包器在宿主 PE 文件末尾追加“资源数据 + JSON 索引 + 固定尾标”，不修改 PE 结构；
 *  - 发布版运行时启动时识别尾标，将资源校验并释放到当前用户的持久化目录，再按独立游戏启动；
 *  - 玩家存档位于同一用户目录的 saves/ 下，升级包时只更新随包资源，不会删除玩家存档。
 */

#include "vipterra/core/Types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

/// 单文件发布包中的一个文件条目（偏移相对资源区起点）
struct EmbeddedPackageFile {
    std::string path;
    std::uint64_t size = 0;
    std::uint64_t offset = 0;
    std::uint64_t checksum = 0; // FNV-1a 64 位内容校验
};

/// 从可执行文件尾标与索引中解析出的发布包元数据
struct EmbeddedPackageInfo {
    std::string gameName;
    std::string gameVersion;
    std::string packageId;
    std::string projectFile = "game.vipproj";
    std::string entryScene;
    std::uint64_t indexOffset = 0;
    std::uint64_t payloadOffset = 0;
    std::vector<EmbeddedPackageFile> files;
};

/// 打包参数（路径均为 UTF-8，支持中文目录）
struct EmbeddedPackageOptions {
    std::string runtimeBinaryPath; // 宿主运行时（纯发布版且尚未追加过发布包）
    std::string projectDir;        // 游戏项目根目录，必须含 project.vipproj
    std::string engineDir;         // 引擎根目录（内含 shaders/）；留空使用编译期记录的 engine 目录
    std::string outputExecutable;  // 输出的单文件游戏 exe
    std::string gameName;          // 留空时读取 project.vipproj 的 name
    std::string gameVersion;       // 留空时读取 project.vipproj 的 version
};

/// 解包统计：重复启动时 skippedFiles 应等于 totalFiles，只有缺失/损坏文件才会重写
struct EmbeddedExtractionReport {
    std::size_t totalFiles = 0;
    std::size_t writtenFiles = 0;
    std::size_t skippedFiles = 0;
    std::uint64_t totalBytes = 0;
    std::uint64_t writtenBytes = 0;
};

class EmbeddedGameBundle {
public:
    /// 仅检查文件末尾是否带发布包尾标；索引损坏时仍返回 true，交由 InspectExecutable 报错
    static bool HasEmbeddedFooter(const std::string& executablePath);

    /// 校验尾标、索引校验和及每个文件的范围，不从包内写入任何磁盘文件
    static Result InspectExecutable(const std::string& executablePath, EmbeddedPackageInfo& outInfo);

    /// 将宿主运行时、项目资源、游戏清单与引擎着色器打包为一个输出可执行文件
    static Result Pack(const EmbeddedPackageOptions& options);

    /// 将指定单文件包中的全部资源校验并解包到目标目录（保留该目录已有存档）
    static Result ExtractExecutable(
        const std::string& executablePath,
        const std::string& destinationDir,
        EmbeddedPackageInfo* outInfo = nullptr,
        EmbeddedExtractionReport* outReport = nullptr
    );

    /// 解包当前正在运行的自身可执行文件
    static Result ExtractSelf(
        const std::string& destinationDir,
        EmbeddedPackageInfo* outInfo = nullptr,
        EmbeddedExtractionReport* outReport = nullptr
    );

    /// 发布版启动入口：定位当前 exe、解包到每用户目录，并切换文件系统到隔离的独立运行模式
    static Result PrepareSelf(
        std::string& outProjectFilePath,
        EmbeddedPackageInfo* outInfo = nullptr,
        EmbeddedExtractionReport* outReport = nullptr
    );

    /// 取得当前进程的完整可执行文件路径
    static std::string GetSelfExecutablePath();

    /// 计算当前用户下该游戏的持久化根目录（存档与解包资源均位于此目录）
    static std::string BuildUserDataDirectory(const EmbeddedPackageInfo& info);

    /// 将游戏名转换为安全的单级目录名（过滤路径分隔符、非法字符与 Windows 保留设备名）
    static std::string SanitizeGameName(const std::string& gameName);
};

} // namespace vipterra
