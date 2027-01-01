/**
 * @file ShaderCompiler.cpp
 * @brief 内嵌 glslang GLSL 450 -> SPIR-V 编译器与磁盘缓存实现
 */

#include "vipterra/rhi/ShaderCompiler.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace vipterra {

namespace {

std::mutex s_glslangMutex;
std::mutex s_cacheDirMutex;
bool s_glslangInitialized = false;
std::string& CacheDirStorage() {
    static std::string s_dir;
    return s_dir;
}

void EnsureGlslangInit() {
    if (!s_glslangInitialized) {
        glslang::InitializeProcess();
        s_glslangInitialized = true;
    }
}

EShLanguage ToGlslangStage(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex:   return EShLangVertex;
        case ShaderStage::Fragment: return EShLangFragment;
        case ShaderStage::Compute:  return EShLangCompute;
    }
    return EShLangVertex;
}

nvrhi::ShaderType ToNvrhiStage(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex:   return nvrhi::ShaderType::Vertex;
        case ShaderStage::Fragment: return nvrhi::ShaderType::Pixel;
        case ShaderStage::Compute:  return nvrhi::ShaderType::Compute;
    }
    return nvrhi::ShaderType::Vertex;
}

std::string InjectDefines(const std::string& source, const std::vector<std::string>& defines) {
    if (defines.empty()) return source;
    std::string defBlock;
    defBlock.reserve(defines.size() * 32);
    for (const auto& d : defines) {
        defBlock += "#define ";
        defBlock += d;
        defBlock.push_back('\n');
    }

    // 逐行查找实际 #version 指令（跳过空白和单行/多行注释），防止匹配注释内的 "#version"
    std::size_t pos = 0;
    bool inBlockComment = false;
    while (pos < source.size()) {
        std::size_t lineEnd = source.find('\n', pos);
        if (lineEnd == std::string::npos) lineEnd = source.size();
        else ++lineEnd;

        std::size_t i = pos;
        while (i < lineEnd) {
            if (inBlockComment) {
                const std::size_t close = source.find("*/", i);
                if (close == std::string::npos || close >= lineEnd) {
                    i = lineEnd;
                    break;
                }
                i = close + 2;
                inBlockComment = false;
                continue;
            }
            while (i < lineEnd && (source[i] == ' ' || source[i] == '\t' || source[i] == '\r')) ++i;
            if (i + 1 < lineEnd && source[i] == '/' && source[i + 1] == '/') {
                i = lineEnd;
                break;
            }
            if (i + 1 < lineEnd && source[i] == '/' && source[i + 1] == '*') {
                inBlockComment = true;
                i += 2;
                continue;
            }
            break;
        }
        if (i < lineEnd && source.compare(i, 8, "#version") == 0) {
            if (lineEnd > 0 && source[lineEnd - 1] == '\n') {
                return source.substr(0, lineEnd) + defBlock + source.substr(lineEnd);
            }
            return source + "\n" + defBlock;
        }
        pos = lineEnd;
    }
    return defBlock + source;
}

std::string HashHex(std::uint64_t h) {
    static constexpr char kHex[] = "0123456789abcdef";
    char buf[16];
    for (int i = 15; i >= 0; --i) {
        buf[i] = kHex[h & 0xFu];
        h >>= 4;
    }
    return std::string(buf, 16);
}

struct SpvCacheHeader {
    char magic[8];
    std::uint64_t sourceHash = 0;
    std::uint64_t definesHash = 0;
    std::uint32_t optFlag = 0;
    std::uint32_t stage = 0;
};
constexpr char kSpvMagic[8] = {'V', 'S', 'P', 'V', '_', 'V', '4', '\0'};

bool AtomicWriteCacheFile(const std::string& dstPath, const void* data, std::size_t byteSize) {
    namespace fs = std::filesystem;
    static std::atomic<std::uint64_t> s_seq{1};
    const std::uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    const std::string tmpPath = dstPath + "." + std::to_string(pid) + "." + std::to_string(seq) + ".tmp";
    if (!FileSystem::WriteBinaryFile(tmpPath, data, byteSize)) {
        std::error_code ec;
        fs::remove(fs::u8path(tmpPath), ec);
        return false;
    }
#if defined(_WIN32)
    if (!MoveFileExW(fs::u8path(tmpPath).wstring().c_str(), fs::u8path(dstPath).wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        fs::remove(fs::u8path(tmpPath), ec);
        return false;
    }
    return true;
#else
    std::error_code ec;
    fs::rename(fs::u8path(tmpPath), fs::u8path(dstPath), ec);
    if (ec) {
        fs::remove(fs::u8path(tmpPath), ec);
        return false;
    }
    return true;
#endif
}

} // namespace

bool ShaderCompiler::CompileGlslToSpirv(
    const std::string& glslSource,
    ShaderStage stage,
    const std::string& debugName,
    std::vector<std::uint32_t>& outSpirv,
    std::string* outError,
    const std::vector<std::string>& defines
) {
    std::lock_guard<std::mutex> lock(s_glslangMutex);
    EnsureGlslangInit();

    const std::string finalSource = InjectDefines(glslSource, defines);
    const EShLanguage lang = ToGlslangStage(stage);

    glslang::TShader shader(lang);
    const char* strings[] = { finalSource.c_str() };
    const int lengths[] = { static_cast<int>(finalSource.size()) };
    const char* names[] = { debugName.c_str() };
    shader.setStringsWithLengthsAndNames(strings, lengths, names, 1);

    shader.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 120);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_2);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_5);

    const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules | EShMsgDefault);
    if (!shader.parse(GetDefaultResources(), 450, false, messages)) {
        const std::string err = std::string(shader.getInfoLog()) + "\n" + shader.getInfoDebugLog();
        if (outError) *outError = err;
        VIPTERRA_LOG_ERROR("ShaderCompiler", "GLSL parse failed (", debugName, "): ", err);
        return false;
    }

    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
        const std::string err = std::string(program.getInfoLog()) + "\n" + program.getInfoDebugLog();
        if (outError) *outError = err;
        VIPTERRA_LOG_ERROR("ShaderCompiler", "GLSL link failed (", debugName, "): ", err);
        return false;
    }

    outSpirv.clear();
    glslang::SpvOptions spvOptions;
    spvOptions.generateDebugInfo = false;
#ifdef NDEBUG
    spvOptions.disableOptimizer = false;
#else
    spvOptions.disableOptimizer = true;
#endif
    spvOptions.validate = true;
    spv::SpvBuildLogger spvLogger;
    glslang::GlslangToSpv(*program.getIntermediate(lang), outSpirv, &spvLogger, &spvOptions);
    const std::string spvLog = spvLogger.getAllMessages();
    if (!spvLog.empty()) {
        if (spvLog.find("error:") != std::string::npos || spvLog.find("Error:") != std::string::npos ||
            spvLog.find("Validation") != std::string::npos) {
            if (outError) *outError = spvLog;
            VIPTERRA_LOG_ERROR("ShaderCompiler", "SPIR-V generation/validation failed (", debugName, "): ", spvLog);
            outSpirv.clear();
            return false;
        }
    }
    return !outSpirv.empty();
}

nvrhi::ShaderHandle ShaderCompiler::CreateShaderFromFile(
    nvrhi::IDevice* device,
    const std::string& path,
    ShaderStage stage,
    const std::vector<std::string>& defines,
    const std::string& entryPoint,
    bool useDiskCache
) {
    if (!device) return nullptr;
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::string source;
    if (!FileSystem::ReadTextFile(resolved, source)) {
        VIPTERRA_LOG_ERROR("ShaderCompiler", "Failed to read shader file: ", resolved);
        return nullptr;
    }
    const std::uint64_t sourceHash = FileSystem::HashString64(source);
#ifdef NDEBUG
    constexpr std::uint32_t kOptFlag = 1u;
#else
    constexpr std::uint32_t kOptFlag = 0u;
#endif

    std::string definesCanonical;
    for (const auto& d : defines) {
        definesCanonical += std::to_string(d.size()) + ":" + d + "|";
    }
    definesCanonical += "entry=" + entryPoint;
    const std::uint64_t definesHash = FileSystem::HashString64(definesCanonical);

    std::string cacheKeySrc = "VIPTERRA_SPV_V4|" + resolved + "|stage=" + std::to_string(static_cast<int>(stage)) +
                              "|opt=" + std::to_string(kOptFlag) + "|dh=" + HashHex(definesHash);
    const std::string cachePath = FileSystem::NormalizePath(
        GetCacheDirectory() + "/" + HashHex(FileSystem::HashString64(cacheKeySrc)) + ".spv"
    );

    std::vector<std::uint32_t> spirv;
    bool loadedFromCache = false;
    if (useDiskCache && FileSystem::Exists(cachePath)) {
        std::vector<std::uint8_t> bytes;
        if (FileSystem::ReadBinaryFile(cachePath, bytes) && bytes.size() >= sizeof(SpvCacheHeader) + 4) {
            SpvCacheHeader hdr{};
            std::memcpy(&hdr, bytes.data(), sizeof(hdr));
            const std::size_t payloadSize = bytes.size() - sizeof(SpvCacheHeader);
            if (std::memcmp(hdr.magic, kSpvMagic, sizeof(kSpvMagic)) == 0 &&
                hdr.sourceHash == sourceHash &&
                hdr.definesHash == definesHash &&
                hdr.optFlag == kOptFlag &&
                hdr.stage == static_cast<std::uint32_t>(stage) &&
                (payloadSize % 4u) == 0u) {
                spirv.resize(payloadSize / 4u);
                std::memcpy(spirv.data(), bytes.data() + sizeof(SpvCacheHeader), payloadSize);
                loadedFromCache = true;
            }
        }
    }

    if (!loadedFromCache) {
        std::string err;
        if (!CompileGlslToSpirv(source, stage, resolved, spirv, &err, defines)) {
            return nullptr;
        }
        if (useDiskCache) {
            std::vector<std::uint8_t> blob(sizeof(SpvCacheHeader) + spirv.size() * sizeof(std::uint32_t));
            SpvCacheHeader hdr{};
            std::memcpy(hdr.magic, kSpvMagic, sizeof(kSpvMagic));
            hdr.sourceHash = sourceHash;
            hdr.definesHash = definesHash;
            hdr.optFlag = kOptFlag;
            hdr.stage = static_cast<std::uint32_t>(stage);
            std::memcpy(blob.data(), &hdr, sizeof(hdr));
            std::memcpy(blob.data() + sizeof(SpvCacheHeader), spirv.data(), spirv.size() * sizeof(std::uint32_t));
            (void)AtomicWriteCacheFile(cachePath, blob.data(), blob.size());
        }
    }

    nvrhi::ShaderDesc desc;
    desc.shaderType = ToNvrhiStage(stage);
    desc.entryName = entryPoint;
    desc.debugName = resolved;

    return device->createShader(desc, spirv.data(), spirv.size() * sizeof(std::uint32_t));
}

void ShaderCompiler::SetCacheDirectory(const std::string& dirPath) {
    std::lock_guard<std::mutex> lock(s_cacheDirMutex);
    CacheDirStorage() = FileSystem::NormalizePath(dirPath);
}

std::string ShaderCompiler::GetCacheDirectory() {
    {
        std::lock_guard<std::mutex> lock(s_cacheDirMutex);
        if (!CacheDirStorage().empty()) return CacheDirStorage();
    }
    const std::string exeDir = FileSystem::GetExecutableDirectory();
#ifdef VIPTERRA_BINARY_DIR
    const std::string binDir = FileSystem::NormalizePath(VIPTERRA_BINARY_DIR);
    // 仅当进程仍在构建目录（开发/测试态）内运行时使用 VIPTERRA_BINARY_DIR，避免独立导出包跨机写缓存失败
    if (FileSystem::Exists(binDir) && (exeDir.empty() || exeDir.rfind(binDir, 0) == 0)) {
        return FileSystem::NormalizePath(binDir + "/shader_cache");
    }
#endif
    if (!exeDir.empty()) return FileSystem::NormalizePath(exeDir + "/shader_cache");
    return "shader_cache";
}

void ShaderCompiler::FinalizeProcess() {
    std::lock_guard<std::mutex> lock(s_glslangMutex);
    if (s_glslangInitialized) {
        glslang::FinalizeProcess();
        s_glslangInitialized = false;
    }
}

} // namespace vipterra
