/**
 * @file EmbeddedGameBundle.cpp
 * @brief 单文件发布包打包、完整性校验、释放与独立运行初始化实现
 */

#include "vipterra/runtime/EmbeddedGameBundle.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace vipterra {

namespace {

using Json = nlohmann::json;

constexpr std::size_t kFooterSize = 48;
constexpr std::uint32_t kBundleFormatVersion = 1;
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::uint64_t kMaxIndexBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxBundleFiles = 100000;
constexpr std::uint8_t kFooterMagic[8] = {'V', 'T', 'P', 'K', '1', '0', '0', '0'};

std::uint32_t ReadU32LE(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

std::uint64_t ReadU64LE(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(data[i]) << (i * 8);
    }
    return value;
}

void WriteU32LE(std::uint8_t* data, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) data[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
}

void WriteU64LE(std::uint8_t* data, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) data[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
}

void FnvUpdate(std::uint64_t& hash, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
}

std::uint64_t Fnv64(const void* data, std::size_t size) {
    std::uint64_t hash = kFnvOffsetBasis;
    FnvUpdate(hash, data, size);
    return hash;
}

std::string Hex64(std::uint64_t value) {
    char buffer[17]{};
    std::snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

bool ParseHex64(const std::string& text, std::uint64_t& outValue) {
    if (text.size() != 16) return false;
    std::uint64_t value = 0;
    for (char ch : text) {
        int digit = -1;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10;
        if (digit < 0) return false;
        value = (value << 4) | static_cast<std::uint64_t>(digit);
    }
    outValue = value;
    return true;
}

std::string LowerAscii(std::string text) {
    for (char& ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

bool EndsWithCI(const std::string& text, const char* suffix) {
    const std::size_t suffixLen = std::strlen(suffix);
    if (text.size() < suffixLen) return false;
    return LowerAscii(text.substr(text.size() - suffixLen)) == LowerAscii(suffix);
}

bool ShouldSkipPackagedFile(const std::string& relativePath) {
    const std::string lower = LowerAscii(relativePath);
    if (lower.find("shader_cache/") != std::string::npos) return true;
    if (EndsWithCI(lower, ".tmp") || EndsWithCI(lower, ".log") || EndsWithCI(lower, ".pdb") ||
        EndsWithCI(lower, ".ilk") || EndsWithCI(lower, ".exp")) {
        return true;
    }
    const std::size_t slash = lower.find_last_of('/');
    const std::string name = slash == std::string::npos ? lower : lower.substr(slash + 1);
    return name == "thumbs.db" || name == "desktop.ini" || name == ".ds_store" ||
           name == "imgui.ini" || name == "vipterra_imgui.ini";
}

bool IsSafeRelativePackagePath(const std::string& path) {
    if (path.empty() || path.size() > 1024) return false;
    if (path.front() == '/' || path.back() == '/' || path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos || path.find("//") != std::string::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start < path.size()) {
        const std::size_t end = path.find('/', start);
        const std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part.empty() || part == "." || part == "..") return false;
        for (unsigned char ch : part) {
            if (ch < 0x20u) return false;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    const fs::path native = fs::u8path(path);
    return !native.is_absolute() && !native.has_root_name() && !native.has_root_path();
}

bool ReadFooter(const std::string& executablePath, std::array<std::uint8_t, kFooterSize>& outFooter, std::uint64_t& outFileSize) {
    if (executablePath.empty()) return false;
    const fs::path path = fs::u8path(executablePath);
    std::error_code ec;
    const std::uint64_t fileSize = fs::file_size(path, ec);
    if (ec || fileSize < kFooterSize) return false;
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(static_cast<std::streamoff>(fileSize - kFooterSize), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(outFooter.data()), static_cast<std::streamsize>(outFooter.size()));
    if (ifs.gcount() != static_cast<std::streamsize>(outFooter.size())) return false;
    outFileSize = fileSize;
    return true;
}

bool FooterHasMagic(const std::array<std::uint8_t, kFooterSize>& footer) {
    return std::memcmp(footer.data(), kFooterMagic, sizeof(kFooterMagic)) == 0;
}

bool ReadFileRange(const fs::path& path, std::uint64_t offset, std::uint64_t size, std::vector<std::uint8_t>& outBytes) {
    outBytes.clear();
    if (size > kMaxIndexBytes) return false;
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    outBytes.resize(static_cast<std::size_t>(size));
    if (size > 0) {
        ifs.read(reinterpret_cast<char*>(outBytes.data()), static_cast<std::streamsize>(size));
        if (ifs.gcount() != static_cast<std::streamsize>(size)) {
            outBytes.clear();
            return false;
        }
    }
    return true;
}

bool HashFile(const fs::path& path, std::uint64_t& outChecksum, std::uint64_t& outSize) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    std::uint64_t hash = kFnvOffsetBasis;
    std::uint64_t total = 0;
    std::array<char, 64 * 1024> buffer{};
    while (ifs) {
        ifs.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            FnvUpdate(hash, buffer.data(), static_cast<std::size_t>(got));
            total += static_cast<std::uint64_t>(got);
        }
    }
    if (!ifs.eof()) return false;
    outChecksum = hash;
    outSize = total;
    return true;
}

bool CopyFileToStream(const fs::path& source, std::ofstream& out, std::uint64_t expectedSize) {
    std::ifstream ifs(source, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    std::array<char, 64 * 1024> buffer{};
    std::uint64_t copied = 0;
    while (ifs) {
        ifs.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            out.write(buffer.data(), got);
            if (!out.good()) return false;
            copied += static_cast<std::uint64_t>(got);
        }
    }
    return ifs.eof() && copied == expectedSize;
}

bool CopyRangeToFile(
    const fs::path& executablePath,
    std::uint64_t offset,
    std::uint64_t size,
    const fs::path& temporaryOutput,
    std::uint64_t& outChecksum
) {
    std::ifstream ifs(executablePath, std::ios::in | std::ios::binary);
    std::ofstream ofs(temporaryOutput, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ifs.is_open() || !ofs.is_open()) return false;
    ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    std::array<char, 64 * 1024> buffer{};
    std::uint64_t remaining = size;
    std::uint64_t hash = kFnvOffsetBasis;
    while (remaining > 0) {
        const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        ifs.read(buffer.data(), static_cast<std::streamsize>(chunk));
        if (ifs.gcount() != static_cast<std::streamsize>(chunk)) return false;
        ofs.write(buffer.data(), static_cast<std::streamsize>(chunk));
        if (!ofs.good()) return false;
        FnvUpdate(hash, buffer.data(), chunk);
        remaining -= static_cast<std::uint64_t>(chunk);
    }
    ofs.flush();
    if (!ofs.good()) return false;
    outChecksum = hash;
    return true;
}

bool AtomicReplaceFile(const fs::path& temporaryPath, const fs::path& destinationPath, std::string& outError) {
#if defined(_WIN32)
    const std::wstring wTmp = temporaryPath.wstring();
    const std::wstring wDst = destinationPath.wstring();
    DWORD lastErr = 0;
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (MoveFileExW(
                wTmp.c_str(),
                wDst.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        lastErr = GetLastError();
        if (lastErr != ERROR_ACCESS_DENIED && lastErr != ERROR_SHARING_VIOLATION) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    outError = "MoveFileExW 原子替换失败，错误码=" + std::to_string(lastErr);
    return false;
#else
    std::error_code ec;
    fs::rename(temporaryPath, destinationPath, ec);
    if (ec) {
        outError = "rename 原子替换失败: " + ec.message();
        return false;
    }
    return true;
#endif
}

std::string CurrentProcessTag() {
#if defined(_WIN32)
    return std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
#else
    return std::to_string(static_cast<long>(getpid()));
#endif
}

struct SourceFile {
    std::string packagePath;
    fs::path sourcePath;
    std::string inlineBytes;
    bool isInline = false;
};

bool CollectSourceFiles(
    const fs::path& sourceRoot,
    const std::string& packagePrefix,
    std::vector<SourceFile>& outFiles,
    std::string& outError
) {
    std::error_code ec;
    if (!fs::exists(sourceRoot, ec)) return true;
    if (!fs::is_directory(sourceRoot, ec)) {
        outError = "资源路径不是目录: " + sourceRoot.u8string();
        return false;
    }
    fs::recursive_directory_iterator it(sourceRoot, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        outError = "无法遍历资源目录 " + sourceRoot.u8string() + ": " + ec.message();
        return false;
    }
    const fs::recursive_directory_iterator end;
    while (it != end) {
        std::error_code entryEc;
        if (it->is_symlink(entryEc) || !it->is_regular_file(entryEc)) {
            it.increment(ec);
            if (ec) {
                outError = "遍历资源目录失败 " + sourceRoot.u8string() + ": " + ec.message();
                return false;
            }
            continue;
        }
        // 使用词法相对路径，避免受限祖先目录导致 fs::relative 触发访问拒绝
        const fs::path relative = it->path().lexically_relative(sourceRoot);
        if (relative.empty()) {
            outError = "计算资源相对路径失败: 空相对路径";
            return false;
        }
        const std::string relativeText = FileSystem::NormalizePath(relative.u8string());
        if (relativeText == ".." || relativeText.rfind("../", 0) == 0) {
            outError = "计算资源相对路径越界: " + relativeText;
            return false;
        }
        if (!ShouldSkipPackagedFile(relativeText)) {
            outFiles.push_back({packagePrefix + relativeText, it->path(), {}, false});
        }
        it.increment(ec);
        if (ec) {
            outError = "遍历资源目录失败 " + sourceRoot.u8string() + ": " + ec.message();
            return false;
        }
    }
    return true;
}

std::string ComputePackageId(const std::vector<EmbeddedPackageFile>& files) {
    std::string signature;
    signature.reserve(files.size() * 48);
    for (const auto& file : files) {
        signature += file.path;
        signature.push_back('\0');
        signature += Hex64(file.checksum);
        signature.push_back('\0');
        signature += std::to_string(file.size);
        signature.push_back('\n');
    }
    return Hex64(Fnv64(signature.data(), signature.size()));
}

#if defined(_WIN32)
std::wstring GetEnvironmentWide(const wchar_t* name) {
    const wchar_t* value = _wgetenv(name);
    return value ? std::wstring(value) : std::wstring();
}
#endif

} // namespace

std::string EmbeddedGameBundle::GetSelfExecutablePath() {
#if defined(_WIN32)
    std::wstring buffer(1024, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size() - 1) {
            return FileSystem::NormalizePath(fs::path(std::wstring(buffer.data(), length)).u8string());
        }
        buffer.resize(buffer.size() * 2);
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size + 1, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
    std::error_code ec;
    const fs::path resolved = fs::canonical(fs::u8path(buffer.data()), ec);
    return FileSystem::NormalizePath((ec ? fs::u8path(buffer.data()) : resolved).u8string());
#else
    std::vector<char> buffer(1024, '\0');
    for (;;) {
        const ssize_t length = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (length <= 0) return {};
        if (static_cast<std::size_t>(length) < buffer.size() - 1) {
            return FileSystem::NormalizePath(std::string(buffer.data(), static_cast<std::size_t>(length)));
        }
        buffer.resize(buffer.size() * 2);
    }
#endif
}

std::string EmbeddedGameBundle::SanitizeGameName(const std::string& gameName) {
    std::string result;
    result.reserve(gameName.size());
    for (unsigned char ch : gameName) {
        if (ch < 0x20u || ch == 0x7Fu) {
            result.push_back('_');
        } else if (ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' || ch == '\\' ||
                   ch == '|' || ch == '?' || ch == '*') {
            result.push_back('_');
        } else {
            result.push_back(static_cast<char>(ch));
        }
    }
    while (!result.empty() && (result.back() == '.' || result.back() == ' ')) result.pop_back();
    std::size_t first = 0;
    while (first < result.size() && (result[first] == '.' || result[first] == ' ')) ++first;
    result.erase(0, first);
    if (result.size() > 80) {
        std::size_t cut = 80;
        // 若截断落在 UTF-8 多字节续字节（10xxxxxx）或首字节中间，则回退至完整字符边界
        while (cut > 0 && (static_cast<unsigned char>(result[cut]) & 0xC0u) == 0x80u) {
            --cut;
        }
        if (cut > 0) {
            const unsigned char lead = static_cast<unsigned char>(result[cut]);
            std::size_t seqLen = 1;
            if ((lead & 0xE0u) == 0xC0u) seqLen = 2;
            else if ((lead & 0xF0u) == 0xE0u) seqLen = 3;
            else if ((lead & 0xF8u) == 0xF0u) seqLen = 4;
            if (seqLen > 1 && cut + seqLen > 80) {
                // 不完整多字节首字节（虽然 80 处是下一个字符开头，若 cut == 80 前面已经完整）
            }
        }
        result.resize(cut);
        while (!result.empty() && (result.back() == '.' || result.back() == ' ')) result.pop_back();
    }
    if (result.empty()) result = "VIPTERRAGame";

    const std::string lower = LowerAscii(result);
    const std::size_t dotPos = lower.find('.');
    const std::string baseName = (dotPos == std::string::npos) ? lower : lower.substr(0, dotPos);
    static const char* kReserved[] = {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    };
    for (const char* reserved : kReserved) {
        if (baseName == reserved) {
            result += "_game";
            break;
        }
    }
    return result;
}

std::string EmbeddedGameBundle::BuildUserDataDirectory(const EmbeddedPackageInfo& info) {
    const std::string safeName = SanitizeGameName(info.gameName);
    std::error_code ec;
    fs::path root;
#if defined(_WIN32)
    const std::wstring overrideDir = GetEnvironmentWide(L"VIPTERRA_USER_DATA_DIR");
    if (!overrideDir.empty()) {
        root = fs::path(overrideDir);
    } else {
        std::wstring localAppData = GetEnvironmentWide(L"LOCALAPPDATA");
        if (localAppData.empty()) {
            const std::wstring profile = GetEnvironmentWide(L"USERPROFILE");
            if (!profile.empty()) localAppData = (fs::path(profile) / L"AppData" / L"Local").wstring();
        }
        if (localAppData.empty()) {
            root = fs::temp_directory_path(ec) / L"VIPTERRA";
        } else {
            root = fs::path(localAppData) / L"VIPTERRA";
        }
    }
    root /= fs::u8path(safeName);
#else
    const char* overrideDir = std::getenv("VIPTERRA_USER_DATA_DIR");
    if (overrideDir && *overrideDir) {
        root = fs::u8path(overrideDir) / fs::u8path(safeName);
    } else {
        const char* xdgDataHome = std::getenv("XDG_DATA_HOME");
        const char* home = std::getenv("HOME");
        if (xdgDataHome && *xdgDataHome) {
            root = fs::u8path(xdgDataHome) / "vipterra" / fs::u8path(safeName);
        } else if (home && *home) {
            root = fs::u8path(home) / ".local" / "share" / "vipterra" / fs::u8path(safeName);
        } else {
            root = fs::temp_directory_path(ec) / "vipterra" / fs::u8path(safeName);
        }
    }
#endif
    const fs::path absolute = fs::absolute(root, ec);
    return FileSystem::NormalizePath((ec ? root : absolute).lexically_normal().u8string());
}

bool EmbeddedGameBundle::HasEmbeddedFooter(const std::string& executablePath) {
    std::array<std::uint8_t, kFooterSize> footer{};
    std::uint64_t fileSize = 0;
    return ReadFooter(executablePath, footer, fileSize) && FooterHasMagic(footer);
}

Result EmbeddedGameBundle::InspectExecutable(const std::string& executablePath, EmbeddedPackageInfo& outInfo) {
    outInfo = {};
    if (executablePath.empty()) return Result::Fail("发布包可执行文件路径为空");
    std::array<std::uint8_t, kFooterSize> footer{};
    std::uint64_t fileSize = 0;
    if (!ReadFooter(executablePath, footer, fileSize)) {
        return Result::Fail("未找到 VIPTERRA 单文件发布包尾标（文件过短或无法读取）");
    }
    if (!FooterHasMagic(footer)) return Result::Fail("未找到 VIPTERRA 单文件发布包尾标");

    const std::uint32_t formatVersion = ReadU32LE(footer.data() + 8);
    const std::uint32_t indexSize32 = ReadU32LE(footer.data() + 12);
    const std::uint64_t indexOffset = ReadU64LE(footer.data() + 16);
    const std::uint64_t payloadOffset = ReadU64LE(footer.data() + 24);
    const std::uint64_t indexChecksum = ReadU64LE(footer.data() + 32);
    const std::uint64_t reserved = ReadU64LE(footer.data() + 40);
    if (formatVersion != kBundleFormatVersion) {
        return Result::Fail("不支持的发布包格式版本: " + std::to_string(formatVersion));
    }
    if (reserved != 0) return Result::Fail("发布包尾标保留字段非法");

    const std::uint64_t indexSize = static_cast<std::uint64_t>(indexSize32);
    if (indexSize == 0 || indexSize > kMaxIndexBytes) return Result::Fail("发布包索引长度非法");
    if (payloadOffset > indexOffset || indexOffset > fileSize - kFooterSize) {
        return Result::Fail("发布包索引/资源区偏移越界");
    }
    if (indexOffset + indexSize + kFooterSize != fileSize) {
        return Result::Fail("发布包索引长度与文件大小不一致");
    }

    std::vector<std::uint8_t> indexBytes;
    if (!ReadFileRange(fs::u8path(executablePath), indexOffset, indexSize, indexBytes)) {
        return Result::Fail("读取发布包索引失败");
    }
    if (Fnv64(indexBytes.data(), indexBytes.size()) != indexChecksum) {
        return Result::Fail("发布包索引校验和不匹配，文件可能已损坏");
    }

    try {
        const Json index = Json::parse(indexBytes.begin(), indexBytes.end());
        if (!index.is_object()) return Result::Fail("发布包索引根节点不是对象");
        if (index.value("format", std::string()) != "vipterra.embedded_game") {
            return Result::Fail("发布包索引格式标识错误");
        }
        if (index.value("formatVersion", 0u) != kBundleFormatVersion) {
            return Result::Fail("发布包索引格式版本不受支持");
        }

        EmbeddedPackageInfo info;
        info.gameName = index.value("gameName", std::string());
        info.gameVersion = index.value("gameVersion", std::string());
        info.packageId = index.value("packageId", std::string());
        info.projectFile = index.value("projectFile", std::string());
        info.entryScene = index.value("entryScene", std::string());
        info.indexOffset = indexOffset;
        info.payloadOffset = payloadOffset;
        if (info.gameName.empty()) return Result::Fail("发布包缺少游戏名称");
        if (!IsSafeRelativePackagePath(info.projectFile)) return Result::Fail("发布包项目清单路径非法");
        std::uint64_t parsedId = 0;
        if (!ParseHex64(info.packageId, parsedId)) return Result::Fail("发布包 ID 非法");
        if (!index.contains("files") || !index["files"].is_array()) return Result::Fail("发布包缺少文件列表");
        const Json& files = index["files"];
        if (files.empty() || files.size() > kMaxBundleFiles) return Result::Fail("发布包文件数量非法");

        const std::uint64_t payloadBytes = indexOffset - payloadOffset;
        std::set<std::string> seenPaths;
        info.files.reserve(files.size());
        for (const Json& item : files) {
            if (!item.is_object()) return Result::Fail("发布包文件条目格式错误");
            EmbeddedPackageFile file;
            file.path = item.at("path").get<std::string>();
            file.size = item.at("size").get<std::uint64_t>();
            file.offset = item.at("offset").get<std::uint64_t>();
            if (!IsSafeRelativePackagePath(file.path) || file.path == "saves" || file.path.rfind("saves/", 0) == 0) {
                return Result::Fail("发布包包含不安全的相对路径: " + file.path);
            }
            if (!seenPaths.insert(file.path).second) {
                return Result::Fail("发布包包含重复文件路径: " + file.path);
            }
            if (file.offset > payloadBytes || file.size > payloadBytes - file.offset) {
                return Result::Fail("发布包文件数据范围越界: " + file.path);
            }
            if (!ParseHex64(item.at("checksum").get<std::string>(), file.checksum)) {
                return Result::Fail("发布包文件校验值非法: " + file.path);
            }
            info.files.push_back(std::move(file));
        }
        if (ComputePackageId(info.files) != info.packageId) {
            return Result::Fail("发布包内容摘要与 ID 不一致");
        }
        outInfo = std::move(info);
        return Result::Ok();
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("解析发布包索引异常: ") + ex.what());
    }
}

Result EmbeddedGameBundle::Pack(const EmbeddedPackageOptions& options) {
    if (options.runtimeBinaryPath.empty()) return Result::Fail("打包失败：未指定宿主运行时");
    if (options.projectDir.empty()) return Result::Fail("打包失败：未指定游戏项目目录");
    if (options.outputExecutable.empty()) return Result::Fail("打包失败：未指定输出 exe 路径");

    const fs::path runtimePath = fs::u8path(options.runtimeBinaryPath);
    const fs::path projectRoot = fs::u8path(options.projectDir);
    const fs::path outputPath = fs::u8path(options.outputExecutable);
    std::error_code ec;
    if (!fs::exists(runtimePath, ec) || !fs::is_regular_file(runtimePath, ec)) {
        return Result::Fail("宿主运行时不存在或不是文件: " + runtimePath.u8string());
    }
    if (HasEmbeddedFooter(runtimePath.u8string())) {
        return Result::Fail("宿主运行时已经包含发布包，请使用未打包的纯发布版运行时");
    }
    const fs::path absRuntime = fs::absolute(runtimePath, ec).lexically_normal();
    const fs::path absOutput = fs::absolute(outputPath, ec).lexically_normal();
    bool sameOutput = LowerAscii(FileSystem::NormalizePath(absRuntime.u8string())) ==
                      LowerAscii(FileSystem::NormalizePath(absOutput.u8string()));
    if (!sameOutput && fs::exists(outputPath, ec)) {
        std::error_code eqEc;
        sameOutput = fs::equivalent(runtimePath, outputPath, eqEc);
    }
    if (sameOutput) return Result::Fail("输出 exe 不能覆盖宿主运行时");

    const fs::path projectManifest = projectRoot / "project.vipproj";
    std::string projectText;
    if (!FileSystem::ReadTextFile(projectManifest.u8string(), projectText)) {
        return Result::Fail("读取项目清单失败: " + projectManifest.u8string());
    }
    Json projectJson;
    try {
        projectJson = Json::parse(projectText);
        if (!projectJson.is_object()) return Result::Fail("项目清单根节点不是对象");
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("项目清单 JSON 无效: ") + ex.what());
    }

    const std::string gameName = !options.gameName.empty()
        ? options.gameName
        : projectJson.value("name", std::string("VIPTERRAGame"));
    const std::string gameVersion = !options.gameVersion.empty()
        ? options.gameVersion
        : projectJson.value("version", std::string("1.0.0"));
    if (gameName.empty()) return Result::Fail("打包失败：游戏名称为空");
    const std::string entryScene = projectJson.value("entryScene", std::string());
    if (entryScene.empty()) return Result::Fail("打包失败：项目清单缺少 entryScene");
    std::string entryRelative = FileSystem::NormalizePath(entryScene);
    if (entryRelative.rfind("project://", 0) == 0) entryRelative = entryRelative.substr(10);
    if (!IsSafeRelativePackagePath(entryRelative) ||
        !fs::exists(projectRoot / fs::u8path(entryRelative), ec)) {
        return Result::Fail("打包失败：入口场景不存在或路径不安全: " + entryScene);
    }

    fs::path engineRoot;
    if (!options.engineDir.empty()) {
        engineRoot = fs::u8path(options.engineDir);
    } else {
#if defined(VIPTERRA_ENGINE_DIR)
        engineRoot = fs::u8path(VIPTERRA_ENGINE_DIR);
#else
        return Result::Fail("打包失败：未指定引擎目录");
#endif
    }
    const fs::path shaderRoot = engineRoot / "shaders";
    if (!fs::exists(shaderRoot, ec) || !fs::is_directory(shaderRoot, ec)) {
        return Result::Fail("打包失败：找不到引擎着色器目录: " + shaderRoot.u8string());
    }

    std::vector<SourceFile> sourceFiles;
    if (!options.gameName.empty() || !options.gameVersion.empty()) {
        projectJson["name"] = gameName;
        projectJson["version"] = gameVersion;
        std::string patchedManifest = projectJson.dump(2);
        patchedManifest.push_back('\n');
        sourceFiles.push_back({"game.vipproj", projectManifest, std::move(patchedManifest), true});
    } else {
        sourceFiles.push_back({"game.vipproj", projectManifest, {}, false});
    }
    static const char* kProjectDirs[] = {"assets", "scenes", "scripts", "prefabs"};
    std::string collectError;
    for (const char* dir : kProjectDirs) {
        if (!CollectSourceFiles(projectRoot / dir, std::string(dir) + "/", sourceFiles, collectError)) {
            return Result::Fail("打包失败：" + collectError);
        }
    }
    // 确保入口场景位于上述目录之外时仍被内嵌打包
    bool hasEntryScene = false;
    for (const auto& sf : sourceFiles) {
        if (sf.packagePath == entryRelative) {
            hasEntryScene = true;
            break;
        }
    }
    if (!hasEntryScene) {
        sourceFiles.push_back({entryRelative, projectRoot / fs::u8path(entryRelative), {}, false});
    }
    if (!CollectSourceFiles(shaderRoot, "engine/shaders/", sourceFiles, collectError)) {
        return Result::Fail("打包失败：" + collectError);
    }

    // 固定字典序，保证同一份输入生成的包 ID 与字节布局可复现
    std::sort(sourceFiles.begin(), sourceFiles.end(), [](const SourceFile& a, const SourceFile& b) {
        return a.packagePath < b.packagePath;
    });
    for (std::size_t i = 0; i < sourceFiles.size(); ++i) {
        if (!IsSafeRelativePackagePath(sourceFiles[i].packagePath)) {
            return Result::Fail("打包失败：非法资源路径 " + sourceFiles[i].packagePath);
        }
        if (i > 0 && sourceFiles[i - 1].packagePath == sourceFiles[i].packagePath) {
            return Result::Fail("打包失败：资源路径冲突 " + sourceFiles[i].packagePath);
        }
    }

    std::vector<EmbeddedPackageFile> packagedFiles;
    packagedFiles.reserve(sourceFiles.size());
    std::uint64_t payloadCursor = 0;
    for (const SourceFile& source : sourceFiles) {
        EmbeddedPackageFile file;
        file.path = source.packagePath;
        file.offset = payloadCursor;
        if (source.isInline) {
            file.size = static_cast<std::uint64_t>(source.inlineBytes.size());
            file.checksum = Fnv64(source.inlineBytes.data(), source.inlineBytes.size());
        } else if (!HashFile(source.sourcePath, file.checksum, file.size)) {
            return Result::Fail("读取待打包资源失败: " + source.sourcePath.u8string());
        }
        if (file.size > UINT64_MAX - payloadCursor) return Result::Fail("发布包资源总大小溢出");
        payloadCursor += file.size;
        packagedFiles.push_back(std::move(file));
    }

    const std::string packageId = ComputePackageId(packagedFiles);
    Json index;
    index["format"] = "vipterra.embedded_game";
    index["formatVersion"] = kBundleFormatVersion;
    index["gameName"] = gameName;
    index["gameVersion"] = gameVersion;
    index["packageId"] = packageId;
    index["projectFile"] = "game.vipproj";
    index["entryScene"] = entryScene;
    index["files"] = Json::array();
    for (const auto& file : packagedFiles) {
        index["files"].push_back({
            {"path", file.path},
            {"size", file.size},
            {"offset", file.offset},
            {"checksum", Hex64(file.checksum)}
        });
    }
    std::string indexText = index.dump(2);
    indexText.push_back('\n');
    if (indexText.size() > kMaxIndexBytes || indexText.size() > UINT32_MAX) {
        return Result::Fail("发布包索引过大");
    }

    const std::uint64_t runtimeSize = fs::file_size(runtimePath, ec);
    if (ec) return Result::Fail("无法获取宿主运行时大小: " + ec.message());
    if (runtimeSize > UINT64_MAX - payloadCursor) return Result::Fail("发布包偏移溢出");
    const std::uint64_t indexOffset = runtimeSize + payloadCursor;
    const std::uint64_t indexChecksum = Fnv64(indexText.data(), indexText.size());

    if (outputPath.has_parent_path()) {
        fs::create_directories(outputPath.parent_path(), ec);
        if (ec) return Result::Fail("创建输出目录失败: " + ec.message());
    }
    const fs::path temporaryOutput = fs::u8path(outputPath.u8string() + ".packing.tmp");
    fs::remove(temporaryOutput, ec);

    {
        std::ofstream ofs(temporaryOutput, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return Result::Fail("无法创建输出 exe 临时文件: " + temporaryOutput.u8string());
        if (!CopyFileToStream(runtimePath, ofs, runtimeSize)) {
            ofs.close();
            fs::remove(temporaryOutput, ec);
            return Result::Fail("写入宿主运行时失败");
        }
        for (std::size_t idx = 0; idx < sourceFiles.size(); ++idx) {
            const SourceFile& source = sourceFiles[idx];
            const std::uint64_t expectedSize = packagedFiles[idx].size;
            if (source.isInline) {
                if (!source.inlineBytes.empty()) {
                    ofs.write(source.inlineBytes.data(), static_cast<std::streamsize>(source.inlineBytes.size()));
                }
                if (!ofs.good()) {
                    ofs.close();
                    fs::remove(temporaryOutput, ec);
                    return Result::Fail("写入内联项目清单失败");
                }
            } else if (!CopyFileToStream(source.sourcePath, ofs, expectedSize)) {
                ofs.close();
                fs::remove(temporaryOutput, ec);
                return Result::Fail("写入资源失败（文件可能在打包期间被修改）: " + source.sourcePath.u8string());
            }
        }
        ofs.write(indexText.data(), static_cast<std::streamsize>(indexText.size()));
        std::array<std::uint8_t, kFooterSize> footer{};
        std::memcpy(footer.data(), kFooterMagic, sizeof(kFooterMagic));
        WriteU32LE(footer.data() + 8, kBundleFormatVersion);
        WriteU32LE(footer.data() + 12, static_cast<std::uint32_t>(indexText.size()));
        WriteU64LE(footer.data() + 16, indexOffset);
        WriteU64LE(footer.data() + 24, runtimeSize);
        WriteU64LE(footer.data() + 32, indexChecksum);
        WriteU64LE(footer.data() + 40, 0);
        ofs.write(reinterpret_cast<const char*>(footer.data()), static_cast<std::streamsize>(footer.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(temporaryOutput, ec);
            return Result::Fail("写入发布包尾部索引失败（磁盘空间不足？）");
        }
    }

#if !defined(_WIN32)
    {
        const fs::perms srcPerms = fs::status(runtimePath, ec).permissions();
        const fs::perms execBits = ec
            ? (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)
            : (srcPerms | fs::perms::owner_exec);
        fs::permissions(temporaryOutput, execBits, fs::perm_options::add, ec);
    }
#endif

    std::string replaceError;
    if (!AtomicReplaceFile(temporaryOutput, outputPath, replaceError)) {
        fs::remove(temporaryOutput, ec);
        return Result::Fail("替换输出 exe 失败: " + replaceError);
    }
    VIPTERRA_LOG_INFO(
        "Bundle",
        "Packed ", gameName, " v", gameVersion, " -> ", FileSystem::NormalizePath(outputPath.u8string()),
        " (files=", packagedFiles.size(), ", payload=", payloadCursor, ", packageId=", packageId, ")"
    );
    return Result::Ok();
}

Result EmbeddedGameBundle::ExtractExecutable(
    const std::string& executablePath,
    const std::string& destinationDir,
    EmbeddedPackageInfo* outInfo,
    EmbeddedExtractionReport* outReport
) {
    if (destinationDir.empty()) return Result::Fail("解包失败：目标目录为空");
    EmbeddedPackageInfo info;
    Result inspected = InspectExecutable(executablePath, info);
    if (!inspected.ok) return inspected;
    if (outInfo) *outInfo = info;

    const fs::path executable = fs::u8path(executablePath);
    std::error_code ec;
    const fs::path destinationRoot = fs::absolute(fs::u8path(destinationDir), ec).lexically_normal();
    if (ec) return Result::Fail("解析发布包目标目录失败: " + ec.message());
    fs::create_directories(destinationRoot, ec);
    if (ec) return Result::Fail("创建发布包目标目录失败: " + ec.message());

    EmbeddedExtractionReport report;
    report.totalFiles = info.files.size();
    const std::string processTag = CurrentProcessTag();
    for (std::size_t i = 0; i < info.files.size(); ++i) {
        const EmbeddedPackageFile& file = info.files[i];
        report.totalBytes += file.size;
        const fs::path destPath = destinationRoot / fs::u8path(file.path);
        std::error_code symEc;
        if (fs::is_symlink(destPath, symEc)) {
            return Result::Fail("拒绝覆盖目标符号链接: " + file.path);
        }
        bool skip = false;
        std::uint64_t existingSize = 0;
        std::uint64_t existingChecksum = 0;
        if (fs::is_regular_file(destPath, ec) && !ec &&
            HashFile(destPath, existingChecksum, existingSize) &&
            existingSize == file.size && existingChecksum == file.checksum) {
            skip = true;
        }
        if (skip) {
            ++report.skippedFiles;
            continue;
        }

        if (destPath.has_parent_path()) {
            fs::create_directories(destPath.parent_path(), ec);
            if (ec) return Result::Fail("创建资源目录失败: " + ec.message());
        }
        const fs::path temporaryPath = fs::u8path(
            destPath.u8string() + ".vtmp-" + processTag + "-" + std::to_string(i)
        );
        fs::remove(temporaryPath, ec);
        std::uint64_t writtenChecksum = 0;
        const std::uint64_t rangeOffset = info.payloadOffset + file.offset;
        if (!CopyRangeToFile(executable, rangeOffset, file.size, temporaryPath, writtenChecksum)) {
            fs::remove(temporaryPath, ec);
            return Result::Fail("释放发布包资源失败: " + file.path);
        }
        if (writtenChecksum != file.checksum) {
            fs::remove(temporaryPath, ec);
            return Result::Fail("发布包资源校验失败（文件可能已损坏）: " + file.path);
        }
        std::string replaceError;
        if (!AtomicReplaceFile(temporaryPath, destPath, replaceError)) {
            fs::remove(temporaryPath, ec);
            return Result::Fail("替换发布包资源失败: " + file.path + " (" + replaceError + ")");
        }
        ++report.writtenFiles;
        report.writtenBytes += file.size;
    }

    // 记录最近一次成功释放的包标识，便于诊断；真正的完整性依据仍是逐文件校验
    Json marker;
    marker["format"] = "vipterra.embedded_marker";
    marker["packageId"] = info.packageId;
    marker["gameName"] = info.gameName;
    marker["gameVersion"] = info.gameVersion;
    marker["fileCount"] = info.files.size();
    const fs::path markerDest = destinationRoot / ".vipterra_package.json";
    const fs::path markerTmp = fs::u8path(markerDest.u8string() + ".vtmp-" + processTag);
    const std::string markerPath = FileSystem::NormalizePath(markerDest.u8string());
    std::string markerErr;
    if (!FileSystem::WriteTextFile(markerTmp.u8string(), marker.dump(2) + "\n") ||
        !AtomicReplaceFile(markerTmp, markerDest, markerErr)) {
        fs::remove(markerTmp, ec);
        VIPTERRA_LOG_WARN("Bundle", "Unable to write package marker: ", markerPath);
    }
    if (outReport) *outReport = report;
    if (report.writtenFiles > 0) {
        VIPTERRA_LOG_INFO(
            "Bundle",
            "Prepared ", info.gameName, " v", info.gameVersion, " in ", FileSystem::NormalizePath(destinationRoot.u8string()),
            " (written=", report.writtenFiles, ", reused=", report.skippedFiles, ", bytes=", report.writtenBytes, ")"
        );
    }
    return Result::Ok();
}

Result EmbeddedGameBundle::ExtractSelf(
    const std::string& destinationDir,
    EmbeddedPackageInfo* outInfo,
    EmbeddedExtractionReport* outReport
) {
    const std::string selfPath = GetSelfExecutablePath();
    if (selfPath.empty()) return Result::Fail("无法定位当前可执行文件");
    return ExtractExecutable(selfPath, destinationDir, outInfo, outReport);
}

Result EmbeddedGameBundle::PrepareSelf(
    std::string& outProjectFilePath,
    EmbeddedPackageInfo* outInfo,
    EmbeddedExtractionReport* outReport
) {
    const std::string selfPath = GetSelfExecutablePath();
    if (selfPath.empty()) return Result::Fail("无法定位当前可执行文件");
    EmbeddedPackageInfo info;
    Result inspected = InspectExecutable(selfPath, info);
    if (!inspected.ok) return inspected;
    const std::string userDataDir = BuildUserDataDirectory(info);
    Result extracted = ExtractExecutable(selfPath, userDataDir, &info, outReport);
    if (!extracted.ok) return extracted;

    const fs::path projectRoot = fs::u8path(userDataDir);
    FileSystem::SetProjectRoot(userDataDir);
    FileSystem::SetEngineRoot((projectRoot / "engine").u8string());
    FileSystem::SetStandaloneMode(true);
    outProjectFilePath = FileSystem::NormalizePath((projectRoot / fs::u8path(info.projectFile)).u8string());
    if (outInfo) *outInfo = info;
    return Result::Ok();
}

} // namespace vipterra
