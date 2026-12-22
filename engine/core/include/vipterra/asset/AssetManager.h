#pragma once
/**
 * @file AssetManager.h
 * @brief 引擎资产注册与缓存中心
 * @details 集中缓存内建网格、glTF 解析资产、纹理图像与 HDRI，避免重复磁盘 IO 与解码
 */

#include "vipterra/asset/AssetTypes.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/World.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace vipterra {

class AssetManager {
public:
    AssetManager();

    /// 注册自定义网格（如程序化资产）
    void RegisterMesh(const std::string& key, MeshData mesh);

    /// 获取或自动生成网格（支持 "primitive://cube" 与 glTF 子网格键）
    const MeshData* GetMesh(const std::string& key, PrimitiveMeshType primitive = PrimitiveMeshType::None);

    /// 加载并缓存 glTF 资产（同时把所有子网格与内嵌纹理注入缓存）
    std::shared_ptr<GltfAsset> LoadGltf(const std::string& path, std::string* outError = nullptr);

    /// 将 glTF 资产加载并直接实例化到场景世界
    Entity ImportGltfIntoWorld(World& world, const std::string& path, const std::string& rootName = {}, std::string* outError = nullptr);

    /// 注册/获取 RGBA8 纹理图像（优先查内嵌纹理缓存，其次按磁盘路径加载）
    void RegisterTexture(const std::string& key, ImageDataRGBA8 image);
    const ImageDataRGBA8* GetTexture(const std::string& key, bool srgb = true);

    /// 加载并缓存 HDRI 环境贴图
    const ImageDataRGBA32F* GetHdri(const std::string& path);

    /// 获取内建几何体的统一标识键
    static std::string PrimitiveKey(PrimitiveMeshType type);

    /// 清空全部缓存
    void Clear();

private:
    void RegisterBuiltinPrimitives();

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, MeshData> m_meshes;
    std::unordered_map<std::string, std::shared_ptr<GltfAsset>> m_gltfAssets;
    std::unordered_map<std::string, ImageDataRGBA8> m_textures;
    std::unordered_map<std::string, ImageDataRGBA32F> m_hdris;
};

} // namespace vipterra
