/**
 * @file FileSystem.cpp
 * @brief 跨平台文件系统与资产路径解析实现
 */

#include "vipterra/core/FileSystem.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <sstream>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

namespace vipterra {

namespace {
std::mutex& RootStorageMutex() {
    static std::mutex m;
    return m;
}
std::string& EngineRootStorage() {
    static std::string s_root;
    return s_root;
}
std::string& ProjectRootStorage() {
    static std::string s_projRoot;
    return s_projRoot;
}
std::string CopyEngineRoot() {
    std::lock_guard<std::mutex> lock(RootStorageMutex());
    return EngineRootStorage();
}
std::string CopyProjectRoot() {
    std::lock_guard<std::mutex> lock(RootStorageMutex());
    return ProjectRootStorage();
}
std::atomic<std::uint64_t>& RootVersionStorage() {
    static std::atomic<std::uint64_t> s_ver{1};
    return s_ver;
}
std::atomic<bool>& StandaloneModeStorage() {
    static std::atomic<bool> s_standalone{false};
    return s_standalone;
}

bool IsSafeSubpath(const fs::path& rel) {
    if (rel.is_absolute() || rel.has_root_name() || rel.has_root_path()) return false;
    const fs::path norm = rel.lexically_normal();
    for (const auto& part : norm) {
        if (part == "..") return false;
    }
    return true;
}
} // namespace

bool FileSystem::Exists(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return fs::exists(fs::u8path(path), ec);
}

bool FileSystem::ReadTextFile(const std::string& path, std::string& outText) {
    std::ifstream ifs(fs::u8path(path), std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        outText.clear();
        return false;
    }
    outText = oss.str();
    return true;
}

bool FileSystem::WriteTextFile(const std::string& path, const std::string& content) {
    const fs::path p = fs::u8path(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return ofs.good();
}

bool FileSystem::ReadBinaryFile(const std::string& path, std::vector<std::uint8_t>& outBytes) {
    std::ifstream ifs(fs::u8path(path), std::ios::in | std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const auto endPos = ifs.tellg();
    if (endPos < 0) return false;
    outBytes.resize(static_cast<std::size_t>(endPos));
    ifs.seekg(0, std::ios::beg);
    if (!outBytes.empty()) {
        ifs.read(reinterpret_cast<char*>(outBytes.data()), endPos);
        if (ifs.gcount() != static_cast<std::streamsize>(endPos) || ifs.bad()) {
            outBytes.clear();
            return false;
        }
    }
    return true;
}

bool FileSystem::WriteBinaryFile(const std::string& path, const void* data, std::size_t sizeBytes) {
    const fs::path p = fs::u8path(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    if (data && sizeBytes > 0) {
        ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(sizeBytes));
    }
    return ofs.good();
}

bool FileSystem::EnsureDirectory(const std::string& dirPath) {
    if (dirPath.empty()) return false;
    std::error_code ec;
    const fs::path p = fs::u8path(dirPath);
    if (fs::exists(p, ec)) return fs::is_directory(p, ec);
    return fs::create_directories(p, ec);
}

std::string FileSystem::NormalizePath(const std::string& path) {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::string FileSystem::GetExecutableDirectory() {
    static const std::string s_cachedExeDir = []() -> std::string {
#if defined(_WIN32)
        wchar_t buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
        if (len == 0) return {};
        return NormalizePath(fs::path(buf, buf + len).parent_path().u8string());
#elif defined(__APPLE__)
        std::uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
        return NormalizePath(fs::path(buf.c_str()).parent_path().u8string());
#else
        char buf[4096]{};
        const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len <= 0) return {};
        buf[len] = '\0';
        return NormalizePath(fs::path(buf).parent_path().u8string());
#endif
    }();
    return s_cachedExeDir;
}

void FileSystem::SetEngineRoot(const std::string& dirPath) {
    {
        std::lock_guard<std::mutex> lock(RootStorageMutex());
        EngineRootStorage() = NormalizePath(dirPath);
    }
    RootVersionStorage().fetch_add(1, std::memory_order_relaxed);
}

std::string FileSystem::GetEngineRoot() {
    const std::string stored = CopyEngineRoot();
    if (!stored.empty()) return stored;
    if (IsStandaloneMode()) return "engine";
    std::error_code ec;
    const std::string exeDir = GetExecutableDirectory();
    if (!exeDir.empty()) {
        const fs::path exeEng = fs::u8path(exeDir) / "engine";
        if (fs::exists(exeEng, ec)) return NormalizePath(fs::absolute(exeEng, ec).u8string());
    }
    const fs::path cwdEng = fs::u8path("engine");
    if (fs::exists(cwdEng, ec)) return NormalizePath(fs::absolute(cwdEng, ec).u8string());
#ifdef VIPTERRA_ENGINE_DIR
    return NormalizePath(VIPTERRA_ENGINE_DIR);
#else
    return "engine";
#endif
}

void FileSystem::SetProjectRoot(const std::string& dirPath) {
    {
        std::lock_guard<std::mutex> lock(RootStorageMutex());
        ProjectRootStorage() = NormalizePath(dirPath);
    }
    RootVersionStorage().fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t FileSystem::GetRootVersion() noexcept {
    return RootVersionStorage().load(std::memory_order_relaxed);
}

void FileSystem::SetStandaloneMode(bool enabled) noexcept {
    StandaloneModeStorage().store(enabled, std::memory_order_relaxed);
    RootVersionStorage().fetch_add(1, std::memory_order_relaxed);
}

bool FileSystem::IsStandaloneMode() noexcept {
    return StandaloneModeStorage().load(std::memory_order_relaxed);
}

std::string FileSystem::GetProjectRoot() {
    return CopyProjectRoot();
}

std::string FileSystem::ResolveEnginePath(const std::string& relativePath) {
    if (relativePath.empty()) return {};
    std::string rel = NormalizePath(relativePath);
    constexpr const char* kPrefix = "engine://";
    if (rel.rfind(kPrefix, 0) == 0) {
        rel = rel.substr(std::char_traits<char>::length(kPrefix));
    }
    const fs::path relPath = fs::u8path(rel);
    if (!IsSafeSubpath(relPath)) return {};

    const std::string engRoot = CopyEngineRoot();
    if (IsStandaloneMode()) {
        const fs::path root = engRoot.empty()
            ? fs::u8path("engine")
            : fs::u8path(engRoot);
        return NormalizePath((root / relPath).lexically_normal().u8string());
    }

    std::error_code ec;
    std::vector<fs::path> candidates;
    if (!engRoot.empty()) {
        candidates.push_back(fs::u8path(engRoot) / relPath);
    }
    const std::string exeDir = GetExecutableDirectory();
    if (!exeDir.empty()) {
        candidates.push_back(fs::u8path(exeDir) / "engine" / relPath);
        candidates.push_back(fs::u8path(exeDir).parent_path() / "engine" / relPath);
    }
    candidates.push_back(fs::u8path("engine") / relPath);
#ifdef VIPTERRA_ENGINE_DIR
    candidates.push_back(fs::u8path(VIPTERRA_ENGINE_DIR) / relPath);
#endif
#ifdef VIPTERRA_SOURCE_DIR
    candidates.push_back(fs::u8path(VIPTERRA_SOURCE_DIR) / "engine" / relPath);
#endif

    for (const auto& c : candidates) {
        ec.clear();
        if (fs::exists(c, ec)) {
            return NormalizePath(fs::absolute(c, ec).u8string());
        }
    }
    return NormalizePath((fs::u8path(GetEngineRoot()) / relPath).u8string());
}

std::string FileSystem::ResolveAssetPath(const std::string& relativeOrAbsPath, const std::string& baseDir) {
    if (relativeOrAbsPath.empty()) return {};

    std::string cleanPath = NormalizePath(relativeOrAbsPath);
    if (cleanPath.rfind("engine://", 0) == 0) {
        return ResolveEnginePath(cleanPath);
    }
    bool isProjectScoped = false;
    constexpr const char* kProjPrefix = "project://";
    if (cleanPath.rfind(kProjPrefix, 0) == 0) {
        cleanPath = cleanPath.substr(std::char_traits<char>::length(kProjPrefix));
        isProjectScoped = true;
    }

    const fs::path input = fs::u8path(cleanPath);
    if (isProjectScoped && !IsSafeSubpath(input)) {
        return {};
    }

    const std::string projRoot = CopyProjectRoot();
    std::error_code ec;
    if (IsStandaloneMode()) {
        if (input.is_absolute()) return NormalizePath(input.lexically_normal().u8string());
        const fs::path root = !baseDir.empty()
            ? fs::u8path(baseDir)
            : (!projRoot.empty() ? fs::u8path(projRoot) : fs::path());
        if (!root.empty()) return NormalizePath((root / input).lexically_normal().u8string());
        return NormalizePath(input.lexically_normal().u8string());
    }

    // 1. 优先检查给定基准目录、当前活动游戏项目目录（避免被工作目录同名文件劫持）
    std::vector<fs::path> candidates;
    if (!baseDir.empty()) {
        candidates.push_back(fs::u8path(baseDir) / input);
    }
    if (!projRoot.empty()) {
        candidates.push_back(fs::u8path(projRoot) / input);
    }
    if (!isProjectScoped) {
        candidates.push_back(input);
    }

    const std::string exeDir = GetExecutableDirectory();
    if (!exeDir.empty()) {
        candidates.push_back(fs::u8path(exeDir) / input);
        candidates.push_back(fs::u8path(exeDir).parent_path() / input);
    }
    if (isProjectScoped) {
        candidates.push_back(input);
    }
#ifdef VIPTERRA_ENGINE_DIR
    candidates.push_back(fs::u8path(VIPTERRA_ENGINE_DIR) / input);
#endif
#ifdef VIPTERRA_SOURCE_DIR
    candidates.push_back(fs::u8path(VIPTERRA_SOURCE_DIR) / input);
#endif

    for (const auto& candidate : candidates) {
        ec.clear();
        if (fs::exists(candidate, ec)) {
            return NormalizePath(fs::absolute(candidate, ec).u8string());
        }
    }

    // 找不到时返回原归一化路径，由调用方给出清晰报错
    return cleanPath;
}

std::string FileSystem::ResolveWritePath(const std::string& relativeOrAbsPath) {
    if (relativeOrAbsPath.empty()) return {};
    const std::string cleanPath = NormalizePath(relativeOrAbsPath);
    const std::string projRoot = CopyProjectRoot();
    constexpr const char* kProjPrefix = "project://";
    if (cleanPath.rfind(kProjPrefix, 0) == 0) {
        const std::string rel = cleanPath.substr(std::char_traits<char>::length(kProjPrefix));
        const fs::path relPath = fs::u8path(rel);
        if (!IsSafeSubpath(relPath)) return {};
        if (!projRoot.empty()) {
            return NormalizePath((fs::u8path(projRoot) / relPath).lexically_normal().u8string());
        }
        return rel;
    }
    constexpr const char* kEngPrefix = "engine://";
    if (cleanPath.rfind(kEngPrefix, 0) == 0) {
        const std::string rel = cleanPath.substr(std::char_traits<char>::length(kEngPrefix));
        const fs::path relPath = fs::u8path(rel);
        if (!IsSafeSubpath(relPath)) return {};
        return NormalizePath((fs::u8path(GetEngineRoot()) / relPath).lexically_normal().u8string());
    }
    if (IsStandaloneMode() && !projRoot.empty()) {
        const fs::path p = fs::u8path(cleanPath);
        if (!p.is_absolute() && !p.has_root_name() && !p.has_root_path()) {
            return NormalizePath((fs::u8path(projRoot) / p).lexically_normal().u8string());
        }
    }
    return cleanPath;
}

std::uint64_t FileSystem::HashString64(const std::string& text) noexcept {
    // 标准 FNV-1a 64 位哈希算法：分布均匀且计算极快
    constexpr std::uint64_t kOffsetBasis = 14695981039346656037ULL;
    constexpr std::uint64_t kPrime       = 1099511628211ULL;
    std::uint64_t hash = kOffsetBasis;
    for (unsigned char c : text) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= kPrime;
    }
    return hash;
}

std::int64_t FileSystem::GetFileLastWriteTimeNs(const std::string& path) {
    if (path.empty()) return 0;
    std::error_code ec;
    const auto ftime = fs::last_write_time(fs::u8path(path), ec);
    if (ec) return 0;
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count()
    );
}

bool FileSystem::CopyFileOverwrite(const std::string& src, const std::string& dst) {
    const fs::path dstPath = fs::u8path(dst);
    if (dstPath.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(dstPath.parent_path(), ec);
    }
    std::error_code ec;
    return fs::copy_file(fs::u8path(src), dstPath, fs::copy_options::overwrite_existing, ec);
}

} // namespace vipterra
