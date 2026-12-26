#pragma once
/**
 * @file AssetPipeline.h
 * @brief 离线资产烘焙管线（.vtex BC1/BC5/BC7 块压缩、QEM 网格简化与量化 .vmesh、资产依赖图）
 * @details
 *  - 纯 C++17 零外部依赖实现 BC1 / BC5 / BC7(Mode 6) 硬件纹理块压缩与按需 Mip 流送读取；
 *  - 实现 Garland-Heckbert 二次误差度量（QEM）网格简化与 12 字节/顶点量化 .vmesh 容器；
 *  - 提供 AssetDependencyGraph 追踪源文件哈希、增量脏列表与运行时热重载失效。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/AssetTypes.h"
#include "vipterra/core/Types.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

class SceneRenderer;

enum class VtexFormat : std::uint32_t {
    BC1_UNORM      = 1,
    BC1_UNORM_SRGB = 2,
    BC5_UNORM      = 3,
    BC7_UNORM      = 4,
    BC7_UNORM_SRGB = 5
};

struct VtexMipInfo {
    std::uint64_t offset = 0;
    std::uint32_t byteSize = 0;
    std::uint32_t rowPitch = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct VtexAsset {
    VtexFormat format = VtexFormat::BC7_UNORM_SRGB;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<VtexMipInfo> mips;
    std::vector<std::uint8_t> data; // 从 mips[0] 起连续或按需截断的块数据
    std::uint32_t baseMipLevel = 0; // 按需流送时的起始 Mip 级别
};

/// 将 RGBA8 图像编码并写入 .vtex 压缩纹理容器（支持多级 Mipmap）
bool CookTextureToVtex(
    const ImageDataRGBA8& src,
    VtexFormat format,
    const std::string& outPath,
    bool generateMips = true
);

/// 全量或按需部分 Mip 级别读取 .vtex 容器（minMipLevel > 0 可跳过高分辨率 Mip 实现流送）
bool LoadVtexFile(const std::string& path, VtexAsset& outAsset);
bool LoadVtexMipRange(const std::string& path, std::uint32_t minMipLevel, VtexAsset& outAsset);

/// CPU 端参考解码器（用于单元测试验证 BC1/BC5/BC7 编码质量与 PSNR）
bool DecodeVtexMipToRgba8(const VtexAsset& vtex, std::uint32_t relativeMipIdx, ImageDataRGBA8& outImage);

/// Garland-Heckbert QEM 二次误差网格简化
MeshData SimplifyMeshQem(const MeshData& src, float targetTriangleRatio);

/// 将网格多级 LOD（QEM 简化）+ 量化顶点流写入 .vmesh 容器
bool CookMeshToVmesh(
    const MeshData& src,
    const std::string& outPath,
    const std::vector<float>& lodRatios = {1.0f, 0.5f, 0.25f}
);

/// 从 .vmesh 容器反量化加载指定 LOD 级别网格
bool LoadVmeshLod(const std::string& path, std::uint32_t lodLevel, MeshData& outMesh, std::uint32_t* outTotalLods = nullptr);

/// 资产依赖图与增量烘焙缓存（追踪源资产内容哈希与热重载失效）
class AssetDependencyGraph {
public:
    struct Entry {
        std::string sourcePath;
        std::string cookedPath;
        std::uint64_t lastCookedHash = 0;
    };

    void RegisterAsset(const std::string& sourcePath, const std::string& cookedPath);
    std::vector<std::string> ComputeDirtySources() const;
    void MarkCooked(const std::string& sourcePath);
    void InvalidateHotReloaded(AssetManager& assets, SceneRenderer* renderer = nullptr);

    bool SaveJson(const std::string& path) const;
    bool LoadJson(const std::string& path);

    static std::uint64_t ComputeFileHash(const std::string& path);
    const std::unordered_map<std::string, Entry>& GetEntries() const noexcept { return m_entries; }

private:
    std::unordered_map<std::string, Entry> m_entries;
};

} // namespace vipterra
