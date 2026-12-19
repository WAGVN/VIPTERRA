#pragma once
/**
 * @file AssetTypes.h
 * @brief 引擎资产数据结构定义（顶点、网格、图像、PBR 纹理与 glTF 导入结果）
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/Components.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

/// 标准 PBR 渲染顶点格式（含切线空间向量，支持法线贴图）
struct Vertex {
    Vec3 position{0.0f};
    Vec3 normal{0.0f, 1.0f, 0.0f};
    Vec2 texCoord{0.0f};
    Vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f}; // xyz = 切线方向，w = 副切线手性 (+1 / -1)
};

/// CPU 端网格数据（上传 GPU 后仍保留包围盒信息）
struct MeshData {
    std::string name;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    AABB bounds;

    void RecomputeBounds() {
        bounds = AABB{};
        for (const auto& v : vertices) {
            bounds.Expand(v.position);
        }
    }
};

/// 8-bit RGBA 图像数据（用于纹理贴图与渲染截帧导出）
struct ImageDataRGBA8 {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels; // width * height * 4
    bool srgb = true;

    bool IsValid() const noexcept {
        return width > 0 && height > 0 && pixels.size() == static_cast<std::size_t>(width) * height * 4;
    }
};

/// 浮点 HDR 图像数据（用于 Poly Haven 等距柱状投影 .hdr 环境贴图）
struct ImageDataRGBA32F {
    int width = 0;
    int height = 0;
    std::vector<float> pixels; // width * height * 4

    bool IsValid() const noexcept {
        return width > 0 && height > 0 && pixels.size() == static_cast<std::size_t>(width) * height * 4;
    }
};

/// glTF 模型子网格描述符
struct GltfMeshPrimitive {
    std::string key;
    MeshData mesh;
    PbrMaterialData material;
};

/// glTF 节点描述符（用于无损还原模型内部层级结构）
struct GltfNode {
    std::string name;
    int parentIndex = -1;
    Vec3 position{0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 scale{1.0f};
    std::vector<std::uint32_t> primitiveIndices;
};

/// glTF 文件完整解析结果
struct GltfAsset {
    std::string sourcePath;
    std::vector<GltfMeshPrimitive> primitives;
    std::vector<GltfNode> nodes;
    std::unordered_map<std::string, ImageDataRGBA8> embeddedTextures;
    AABB totalBounds;
};

} // namespace vipterra
