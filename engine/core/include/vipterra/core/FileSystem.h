#pragma once
/**
 * @file FileSystem.h
 * @brief 跨平台文件系统与资产路径解析工具
 * @details 统一处理相对路径归一化、文本/二进制读写、根目录版本号及进程级路径缓存
 */

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vipterra {

namespace fs = std::filesystem;

class FileSystem {
public:
    /// 判断路径是否存在
    static bool Exists(const std::string& path);

    /// 读取完整文本文件（UTF-8）
    static bool ReadTextFile(const std::string& path, std::string& outText);

    /// 写入完整文本文件（自动创建父目录）
    static bool WriteTextFile(const std::string& path, const std::string& content);

    /// 读取二进制文件
    static bool ReadBinaryFile(const std::string& path, std::vector<std::uint8_t>& outBytes);

    /// 写入二进制文件（自动创建父目录）
    static bool WriteBinaryFile(const std::string& path, const void* data, std::size_t sizeBytes);

    /// 确保目录存在
    static bool EnsureDirectory(const std::string& dirPath);

    /// 统一路径分隔符为正斜杠 '/'，便于跨平台序列化与缓存键值一致
    static std::string NormalizePath(const std::string& path);

    /// 将给定相对路径解析为实际存在的绝对路径（支持 engine:// 与 project:// 前缀及多根目录搜索）
    static std::string ResolveAssetPath(const std::string& relativeOrAbsPath, const std::string& baseDir = {});

    /// 将写入路径（含不存在的新文件）解析为目标绝对/归一化路径，project:// 严格绑定当前活动项目目录
    static std::string ResolveWritePath(const std::string& relativeOrAbsPath);

    /// 解析引擎内置目录相对路径（优先 GetEngineRoot，其次工作目录 engine/、可执行文件目录与 VIPTERRA_ENGINE_DIR）
    static std::string ResolveEnginePath(const std::string& relativePath);

    /// 设置/获取引擎根目录与当前游戏项目根目录，并递增根目录版本号供路径缓存失效
    static void SetEngineRoot(const std::string& dirPath);
    static std::string GetEngineRoot();
    static void SetProjectRoot(const std::string& dirPath);
    static std::string GetProjectRoot();
    static std::uint64_t GetRootVersion() noexcept;

    /// 独立发布模式：资源解析只允许使用已设置的项目根与引擎根，禁止回退到工作目录或编译机绝对路径
    static void SetStandaloneMode(bool enabled) noexcept;
    static bool IsStandaloneMode() noexcept;

    /// 计算字符串 FNV-1a 64 位哈希（用于着色器缓存键与资源摘要）
    static std::uint64_t HashString64(const std::string& text) noexcept;

    /// 获取文件最后修改时间戳（纳秒级单调计数；不存在或失败返回 0）
    static std::int64_t GetFileLastWriteTimeNs(const std::string& path);

    /// 返回可执行文件所在目录（进程级缓存）
    static std::string GetExecutableDirectory();

    /// 复制文件（覆盖目标）
    static bool CopyFileOverwrite(const std::string& src, const std::string& dst);
};

} // namespace vipterra
