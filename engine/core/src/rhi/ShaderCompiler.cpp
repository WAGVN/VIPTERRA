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

#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>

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
    std::ostringstream defBlock;
    for (const auto& d : defines) {
        defBlock << "#define " << d << "\n";
    }
    const std::size_t verPos = source.find("#version");
    if (verPos == std::string::npos) {
        return defBlock.str() + source;
    }
    const std::size_t eolPos = source.find('\n', verPos);
    if (eolPos == std::string::npos) {
        return source + "\n" + defBlock.str();
    }
    return source.substr(0, eolPos + 1) + defBlock.str() + source.substr(eolPos + 1);
}

std::string HashHex(std::uint64_t h) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << h;
    return oss.str();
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
    std::string source;
    if (!FileSystem::ReadTextFile(resolved, source)) {
        VIPTERRA_LOG_ERROR("ShaderCompiler", "Failed to read shader file: ", resolved);
        return nullptr;
    }

    std::string cacheKeySrc = source + "|stage=" + std::to_string(static_cast<int>(stage));
    for (const auto& d : defines) cacheKeySrc += "|D:" + d;
    const std::string cachePath = FileSystem::NormalizePath(
        GetCacheDirectory() + "/" + HashHex(FileSystem::HashString64(cacheKeySrc)) + ".spv"
    );

    std::vector<std::uint32_t> spirv;
    bool loadedFromCache = false;
    if (useDiskCache && FileSystem::Exists(cachePath)) {
        std::vector<std::uint8_t> bytes;
        if (FileSystem::ReadBinaryFile(cachePath, bytes) && !bytes.empty() && bytes.size() % 4 == 0) {
            spirv.resize(bytes.size() / 4);
            std::memcpy(spirv.data(), bytes.data(), bytes.size());
            loadedFromCache = true;
        }
    }

    if (!loadedFromCache) {
        std::string err;
        if (!CompileGlslToSpirv(source, stage, resolved, spirv, &err, defines)) {
            return nullptr;
        }
        if (useDiskCache) {
            FileSystem::WriteBinaryFile(cachePath, spirv.data(), spirv.size() * sizeof(std::uint32_t));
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
#ifdef VIPTERRA_BINARY_DIR
    return FileSystem::NormalizePath(std::string(VIPTERRA_BINARY_DIR) + "/shader_cache");
#else
    const std::string exeDir = FileSystem::GetExecutableDirectory();
    if (!exeDir.empty()) return FileSystem::NormalizePath(exeDir + "/shader_cache");
    return "shader_cache";
#endif
}

void ShaderCompiler::FinalizeProcess() {
    std::lock_guard<std::mutex> lock(s_glslangMutex);
    if (s_glslangInitialized) {
        glslang::FinalizeProcess();
        s_glslangInitialized = false;
    }
}

} // namespace vipterra
