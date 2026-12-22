/**
 * @file AssetManager.cpp
 * @brief 引擎资产注册与缓存中心实现
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"

#include <cstring>

namespace vipterra {

AssetManager::AssetManager() {
    RegisterBuiltinPrimitives();
}

std::string AssetManager::PrimitiveKey(PrimitiveMeshType type) {
    switch (type) {
        case PrimitiveMeshType::Cube:     return "primitive://cube";
        case PrimitiveMeshType::Sphere:   return "primitive://sphere";
        case PrimitiveMeshType::Plane:    return "primitive://plane";
        case PrimitiveMeshType::Cylinder: return "primitive://cylinder";
        case PrimitiveMeshType::Capsule:  return "primitive://capsule";
        default:                          return {};
    }
}

void AssetManager::RegisterBuiltinPrimitives() {
    RegisterMesh(PrimitiveKey(PrimitiveMeshType::Cube), ProceduralMesh::CreateCube(1.0f));
    RegisterMesh(PrimitiveKey(PrimitiveMeshType::Sphere), ProceduralMesh::CreateSphere(0.5f, 36, 18));
    RegisterMesh(PrimitiveKey(PrimitiveMeshType::Plane), ProceduralMesh::CreatePlane(10.0f, 10.0f, 4.0f));
    RegisterMesh(PrimitiveKey(PrimitiveMeshType::Cylinder), ProceduralMesh::CreateCylinder(0.5f, 1.0f, 24));
    RegisterMesh(PrimitiveKey(PrimitiveMeshType::Capsule), ProceduralMesh::CreateCapsule(0.35f, 0.5f, 24, 8));
}

void AssetManager::RegisterMesh(const std::string& key, MeshData mesh) {
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_meshes[key] = std::move(mesh);
}

const MeshData* AssetManager::GetMesh(const std::string& key, PrimitiveMeshType primitive) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!key.empty()) {
            if (auto it = m_meshes.find(key); it != m_meshes.end()) {
                return &it->second;
            }
        }
        if (primitive != PrimitiveMeshType::None) {
            const std::string pKey = PrimitiveKey(primitive);
            if (auto it = m_meshes.find(pKey); it != m_meshes.end()) {
                return &it->second;
            }
        }
    }

    // 支持直接从 .vscene 中反序列化的 "gltf_mesh://<path>#..." 键按需懒加载对应 glTF 模型
    constexpr const char* kMeshPrefix = "gltf_mesh://";
    if (key.rfind(kMeshPrefix, 0) == 0) {
        const std::size_t start = std::strlen(kMeshPrefix);
        const std::size_t hashPos = key.find('#', start);
        const std::string gltfPath = (hashPos != std::string::npos) ? key.substr(start, hashPos - start) : key.substr(start);
        if (!gltfPath.empty() && LoadGltf(gltfPath)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (auto it = m_meshes.find(key); it != m_meshes.end()) {
                return &it->second;
            }
        }
    }
    return nullptr;
}

std::shared_ptr<GltfAsset> AssetManager::LoadGltf(const std::string& path, std::string* outError) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_gltfAssets.find(resolved); it != m_gltfAssets.end()) {
            return it->second;
        }
    }

    auto asset = std::make_shared<GltfAsset>();
    if (!GltfLoader::LoadFromFile(resolved, *asset, outError)) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& prim : asset->primitives) {
        m_meshes[prim.key] = prim.mesh;
    }
    for (const auto& kv : asset->embeddedTextures) {
        m_textures[kv.first] = kv.second;
    }
    m_gltfAssets[resolved] = asset;
    return asset;
}

Entity AssetManager::ImportGltfIntoWorld(World& world, const std::string& path, const std::string& rootName, std::string* outError) {
    const auto asset = LoadGltf(path, outError);
    if (!asset) return Entity::Null();
    return GltfLoader::InstantiateIntoWorld(world, *asset, rootName);
}

void AssetManager::RegisterTexture(const std::string& key, ImageDataRGBA8 image) {
    if (key.empty() || !image.IsValid()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_textures[key] = std::move(image);
}

const ImageDataRGBA8* AssetManager::GetTexture(const std::string& key, bool srgb) {
    if (key.empty()) return nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_textures.find(key); it != m_textures.end()) {
            return &it->second;
        }
    }

    // 支持直接从 .vscene 中反序列化的 "gltf_tex://<path>#<idx>" 键按需懒加载内嵌纹理
    constexpr const char* kTexPrefix = "gltf_tex://";
    if (key.rfind(kTexPrefix, 0) == 0) {
        const std::size_t start = std::strlen(kTexPrefix);
        const std::size_t hashPos = key.find('#', start);
        const std::string gltfPath = (hashPos != std::string::npos) ? key.substr(start, hashPos - start) : key.substr(start);
        if (!gltfPath.empty() && LoadGltf(gltfPath)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (auto it = m_textures.find(key); it != m_textures.end()) {
                return &it->second;
            }
        }
        return nullptr;
    }

    // 未命中内嵌纹理缓存时，按磁盘文件加载
    ImageDataRGBA8 img;
    if (!ImageIO::LoadImageRGBA8(key, img, srgb)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    auto [it, inserted] = m_textures.emplace(key, std::move(img));
    return &it->second;
}

const ImageDataRGBA32F* AssetManager::GetHdri(const std::string& path) {
    if (path.empty()) return nullptr;
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_hdris.find(resolved); it != m_hdris.end()) {
            return &it->second;
        }
    }
    ImageDataRGBA32F img;
    if (!ImageIO::LoadHdriRGBA32F(resolved, img)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    auto [it, inserted] = m_hdris.emplace(resolved, std::move(img));
    return &it->second;
}

void AssetManager::Clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_meshes.clear();
    m_gltfAssets.clear();
    m_textures.clear();
    m_hdris.clear();
    // 保留基础几何体，避免清空后无法创建立方体/球体
    m_meshes[PrimitiveKey(PrimitiveMeshType::Cube)] = ProceduralMesh::CreateCube(1.0f);
    m_meshes[PrimitiveKey(PrimitiveMeshType::Sphere)] = ProceduralMesh::CreateSphere(0.5f, 36, 18);
    m_meshes[PrimitiveKey(PrimitiveMeshType::Plane)] = ProceduralMesh::CreatePlane(10.0f, 10.0f, 4.0f);
    m_meshes[PrimitiveKey(PrimitiveMeshType::Cylinder)] = ProceduralMesh::CreateCylinder(0.5f, 1.0f, 24);
    m_meshes[PrimitiveKey(PrimitiveMeshType::Capsule)] = ProceduralMesh::CreateCapsule(0.35f, 0.5f, 24, 8);
}

} // namespace vipterra
