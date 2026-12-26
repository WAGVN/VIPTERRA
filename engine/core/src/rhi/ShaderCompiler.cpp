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

#include <chrono>
#include <cstring>
#include <mutex>

namespace vipterra {

namespace {

std::mutex s_glslangMutex;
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
    const std::size_t verPos = source.find("#version");
    if (verPos == std::string::npos) {
        return defBlock + source;
    }
    const std::size_t eolPos = source.find('\n', verPos);
    if (eolPos == std::string::npos) {
        return source + "\n" + defBlock;
    }
    return source.substr(0, eolPos + 1) + defBlock + source.substr(eolPos + 1);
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
    std::int64_t sourceMtimeNs = 0;
};
constexpr char kSpvMagic[8] = {'V', 'S', 'P', 'V', '_', 'V', '2', '\0'};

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
    spvOptions.disableOptimizer = true;
    spvOptions.validate = true;
    glslang::GlslangToSpv(*program.getIntermediate(lang), outSpirv, &spvOptions);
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
    const std::int64_t mtimeNs = FileSystem::GetFileLastWriteTimeNs(resolved);

    std::string cacheKeySrc = "VIPTERRA_SPV_V2|" + resolved + "|stage=" + std::to_string(static_cast<int>(stage));
    for (const auto& d : defines) {
        cacheKeySrc += "|D:";
        cacheKeySrc += d;
    }
    const std::string cachePath = FileSystem::NormalizePath(
        GetCacheDirectory() + "/" + HashHex(FileSystem::HashString64(cacheKeySrc)) + ".spv"
    );

    std::vector<std::uint32_t> spirv;
    bool loadedFromCache = false;
    if (useDiskCache && mtimeNs != 0 && FileSystem::Exists(cachePath)) {
        std::vector<std::uint8_t> bytes;
        if (FileSystem::ReadBinaryFile(cachePath, bytes) && bytes.size() >= sizeof(SpvCacheHeader) + 4) {
            SpvCacheHeader hdr{};
            std::memcpy(&hdr, bytes.data(), sizeof(hdr));
            const std::size_t payloadSize = bytes.size() - sizeof(SpvCacheHeader);
            if (std::memcmp(hdr.magic, kSpvMagic, sizeof(kSpvMagic)) == 0 &&
                hdr.sourceMtimeNs == mtimeNs &&
                (payloadSize % 4u) == 0u) {
                spirv.resize(payloadSize / 4u);
                std::memcpy(spirv.data(), bytes.data() + sizeof(SpvCacheHeader), payloadSize);
                loadedFromCache = true;
            }
        }
    }

    if (!loadedFromCache) {
        std::string source;
        if (!FileSystem::ReadTextFile(resolved, source)) {
            VIPTERRA_LOG_ERROR("ShaderCompiler", "Failed to read shader file: ", resolved);
            return nullptr;
        }
        std::string err;
        if (!CompileGlslToSpirv(source, stage, resolved, spirv, &err, defines)) {
            return nullptr;
        }
        if (useDiskCache && mtimeNs != 0) {
            std::vector<std::uint8_t> blob(sizeof(SpvCacheHeader) + spirv.size() * sizeof(std::uint32_t));
            SpvCacheHeader hdr{};
            std::memcpy(hdr.magic, kSpvMagic, sizeof(kSpvMagic));
            hdr.sourceMtimeNs = mtimeNs;
            std::memcpy(blob.data(), &hdr, sizeof(hdr));
            std::memcpy(blob.data() + sizeof(SpvCacheHeader), spirv.data(), spirv.size() * sizeof(std::uint32_t));
            FileSystem::WriteBinaryFile(cachePath, blob.data(), blob.size());
        }
    }

    nvrhi::ShaderDesc desc;
    desc.shaderType = ToNvrhiStage(stage);
    desc.entryName = entryPoint;
    desc.debugName = resolved;

    return device->createShader(desc, spirv.data(), spirv.size() * sizeof(std::uint32_t));
}

void ShaderCompiler::SetCacheDirectory(const std::string& dirPath) {
    CacheDirStorage() = FileSystem::NormalizePath(dirPath);
}

std::string ShaderCompiler::GetCacheDirectory() {
    if (!CacheDirStorage().empty()) return CacheDirStorage();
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
