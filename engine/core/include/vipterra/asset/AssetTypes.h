#pragma once
/**
 * @file AssetTypes.h
 * @brief 引擎资产数据结构定义（顶点、网格、图像、PBR 纹理与 glTF 导入结果）
 */

#include "vipterra/animation/AnimationTypes.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/Components.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

/// 标准 PBR 渲染顶点格式（含切线空间、4 骨骼蒙皮权重与顶点颜色）
struct Vertex {
    Vec3 position{0.0f};
    Vec3 normal{0.0f, 1.0f, 0.0f};
    Vec2 texCoord{0.0f};
    Vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f}; // xyz = 切线方向，w = 副切线手性 (+1 / -1)
    UVec4 joints{0u, 0u, 0u, 0u};
    Vec4 weights{0.0f, 0.0f, 0.0f, 0.0f};
    Vec4 color{1.0f, 1.0f, 1.0f, 1.0f};
};

/// 变形目标（Morph Target / BlendShape）增量数据
struct MorphTargetDelta {
    std::string name;
    std::vector<Vec3> positionDeltas;
    std::vector<Vec3> normalDeltas;
};

/// CPU 端网格数据（上传 GPU 后仍保留包围盒与变形目标）
struct MeshData {
    std::string name;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<MorphTargetDelta> morphTargets;
    AABB bounds;
    std::vector<AABB> boneLocalBounds; // 每根骨骼影响的顶点局部保守包围盒（用于蒙皮视锥与阴影剔除）
    std::uint64_t revision = 1;

    void RecomputeBounds() {
        bounds = AABB{};
        boneLocalBounds.clear();
        std::uint32_t maxJoint = 0;
        bool hasSkinWeights = false;
        for (const auto& v : vertices) {
            bounds.Expand(v.position);
            for (int k = 0; k < 4; ++k) {
                if (v.weights[k] > 1e-4f) {
                    hasSkinWeights = true;
                    maxJoint = std::max(maxJoint, std::min(v.joints[k], 127u));
                }
            }
        }
        if (hasSkinWeights) {
            boneLocalBounds.resize(static_cast<std::size_t>(maxJoint) + 1u);
            for (const auto& v : vertices) {
                for (int k = 0; k < 4; ++k) {
                    if (v.weights[k] > 1e-4f) {
                        const std::uint32_t j = std::min(v.joints[k], 127u);
                        boneLocalBounds[j].Expand(v.position);
                    }
                }
            }
        }
    }

    MeshData ApplyMorphWeights(const std::vector<float>& morphWeights) const {
        MeshData out = *this;
        if (morphWeights.empty() || morphTargets.empty()) return out;
        const std::size_t vCount = out.vertices.size();
        const std::size_t tCount = std::min(morphWeights.size(), morphTargets.size());
        for (std::size_t ti = 0; ti < tCount; ++ti) {
            const float w = morphWeights[ti];
            if (std::abs(w) < 1e-5f) continue;
            const auto& mt = morphTargets[ti];
            const std::size_t pMax = std::min(vCount, mt.positionDeltas.size());
            for (std::size_t vi = 0; vi < pMax; ++vi) {
                out.vertices[vi].position += mt.positionDeltas[vi] * w;
            }
            const std::size_t nMax = std::min(vCount, mt.normalDeltas.size());
            for (std::size_t vi = 0; vi < nMax; ++vi) {
                out.vertices[vi].normal += mt.normalDeltas[vi] * w;
            }
        }
        for (auto& v : out.vertices) {
            const float lenSq = glm::dot(v.normal, v.normal);
            if (lenSq > 1e-8f) v.normal *= (1.0f / std::sqrt(lenSq));
        }
        out.RecomputeBounds();
        return out;
    }
};

/// 纹理预生成 Mip 层数据（供后台工作线程预先生成，主线程零拷贝直接上传 GPU）
struct MipLevelData {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

/// 8-bit RGBA 图像数据（用于纹理贴图与渲染截帧导出）
struct ImageDataRGBA8 {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels; // width * height * 4
    bool srgb = true;
    bool isNormalMap = false;
    std::vector<MipLevelData> prebuiltMips;

    bool IsValid() const noexcept {
        return width > 0 && height > 0 && pixels.size() == static_cast<std::size_t>(width) * height * 4;
    }

    static void BuildMipLevel(
        const std::uint8_t* src,
        int srcW,
        int srcH,
        std::vector<std::uint8_t>& dst,
        int dstW,
        int dstH,
        bool srgb,
        bool isNormalMap
    );
    void GeneratePrebuiltMips(bool isNormalMap = false);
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
    int skinIndex = -1;
    std::vector<std::uint32_t> primitiveIndices;
};

/// glTF 文件完整解析结果
struct GltfAsset {
    std::string sourcePath;
    std::vector<GltfMeshPrimitive> primitives;
    std::vector<GltfNode> nodes;
    std::vector<Skeleton> skeletons;
    std::vector<AnimationClip> animations;
    std::unordered_map<std::string, std::size_t> clipNameToIndex;
    std::unordered_map<std::string, ImageDataRGBA8> embeddedTextures;
    AABB totalBounds;

    void BuildClipIndex() {
        clipNameToIndex.clear();
        clipNameToIndex.reserve(animations.size());
        for (std::size_t i = 0; i < animations.size(); ++i) {
            clipNameToIndex[animations[i].name] = i;
        }
    }

    int FindClipIndex(const std::string& name) const {
        if (animations.empty()) return -1;
        if (name.empty()) return 0;
        if (!clipNameToIndex.empty()) {
            auto it = clipNameToIndex.find(name);
            return (it != clipNameToIndex.end()) ? static_cast<int>(it->second) : -1;
        }
        for (std::size_t i = 0; i < animations.size(); ++i) {
            if (animations[i].name == name) return static_cast<int>(i);
        }
        return -1;
    }

    const AnimationClip* FindClip(const std::string& name) const {
        const int idx = FindClipIndex(name);
        return (idx >= 0 && static_cast<std::size_t>(idx) < animations.size()) ? &animations[static_cast<std::size_t>(idx)] : nullptr;
    }
};

} // namespace vipterra
