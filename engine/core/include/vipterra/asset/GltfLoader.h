#pragma once
/**
 * @file GltfLoader.h
 * @brief glTF 2.0 / GLB 模型导入与 ECS 实例化
 * @details 完整保留节点层级、网格几何、法线/切线、全部 PBR 材质属性与嵌入式/外部纹理
 */

#include "vipterra/asset/AssetTypes.h"
#include "vipterra/ecs/World.h"

#include <string>

namespace vipterra {

class GltfLoader {
public:
    /// 从磁盘加载 .gltf 或 .glb 文件
    static bool LoadFromFile(const std::string& path, GltfAsset& outAsset, std::string* outError = nullptr);

    /// 将已解析的 glTF 资产按原节点层级实例化进 ECS 世界，返回根节点句柄
    static Entity InstantiateIntoWorld(World& world, const GltfAsset& asset, const std::string& rootNameOverride = {});

    /// 便捷接口：写出一个标准 PBR 测试用 .glb 模型（含程序化 BaseColor/Normal/MetallicRoughness/Emissive 贴图）
    static bool WriteProceduralShowcaseGlb(const std::string& outputPath, bool asCrateVariant = false);

    /// 便捷接口：写出一个含 3 根骨骼、双关键帧动画剪辑与 Morph Target 的测试用 .glb 模型（Blender 规范）
    static bool WriteProceduralSkinnedGlb(const std::string& outputPath);

    /// 便捷接口：写出一个单节点多图元（2 个不同材质 Primitive）、非单位缩放、3 根骨骼、Morph Target 与双剪辑的测试用 .glb 模型
    static bool WriteProceduralMultiPrimSkinnedGlb(const std::string& outputPath);
};

} // namespace vipterra
