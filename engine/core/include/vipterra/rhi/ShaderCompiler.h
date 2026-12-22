#pragma once
/**
 * @file ShaderCompiler.h
 * @brief 内嵌 glslang GLSL 450 -> SPIR-V 着色器编译器
 * @details 支持源码内容哈希磁盘缓存（.spv）、#define 宏注入与详尽错误行号日志，全平台免装外部 SDK
 */

#include <nvrhi/nvrhi.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

enum class ShaderStage : std::uint8_t {
    Vertex,
    Fragment,
    Compute
};

class ShaderCompiler {
public:
    /// 将 GLSL 源码字符串直接编译为 SPIR-V 字节码（uint32 数组）
    static bool CompileGlslToSpirv(
        const std::string& glslSource,
        ShaderStage stage,
        const std::string& debugName,
        std::vector<std::uint32_t>& outSpirv,
        std::string* outError = nullptr,
        const std::vector<std::string>& defines = {}
    );

    /// 从磁盘路径读取 GLSL（带内容哈希缓存）并创建 NVRHI ShaderHandle
    static nvrhi::ShaderHandle CreateShaderFromFile(
        nvrhi::IDevice* device,
        const std::string& path,
        ShaderStage stage,
        const std::vector<std::string>& defines = {},
        const std::string& entryPoint = "main",
        bool useDiskCache = true
    );

    /// 设置/获取 SPIR-V 磁盘缓存目录（默认写入构建/临时目录，保持源码树洁净）
    static void SetCacheDirectory(const std::string& dirPath);
    static std::string GetCacheDirectory();

    /// 显式释放 glslang 全局进程资源（程序退出前可选调用）
    static void FinalizeProcess();
};

} // namespace vipterra
