/**
 * @file AssetManager.cpp
 * @brief 引擎资产注册、零拷贝共享缓存与异步预取实现
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace vipterra {

namespace {
const float* GetExactSrgbToLinearLut() noexcept {
    static const std::array<float, 256> s_lut = []() {
        std::array<float, 256> lut{};
        for (int i = 0; i < 256; ++i) {
            const double c = static_cast<double>(i) / 255.0;
            const double lin = (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
            lut[static_cast<std::size_t>(i)] = static_cast<float>(lin);
        }
        return lut;
    }();
    return s_lut.data();
}

const std::uint8_t* GetExactLinearToSrgbLut4096() noexcept {
    static const std::array<std::uint8_t, 4096> s_lut = []() {
        std::array<std::uint8_t, 4096> lut{};
        for (int i = 0; i < 4096; ++i) {
            const double l = static_cast<double>(i) / 4095.0;
            const double enc = (l <= 0.0031308) ? (12.92 * l) : (1.055 * std::pow(l, 1.0 / 2.4) - 0.055);
            lut[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(std::lround(std::clamp(enc, 0.0, 1.0) * 255.0));
        }
        return lut;
    }();
    return s_lut.data();
}

std::size_t EstimateTextureBytes(const ImageDataRGBA8& img) noexcept {
    std::size_t bytes = img.pixels.capacity();
    for (const auto& mip : img.prebuiltMips) {
        bytes += mip.pixels.capacity();
    }
    return bytes;
}
} // namespace

void ImageDataRGBA8::BuildMipLevel(
    const std::uint8_t* src,
    int srcW,
    int srcH,
    std::vector<std::uint8_t>& dst,
    int dstW,
    int dstH,
    bool isSrgb,
    bool isNormalMap
) {
    dst.resize(static_cast<std::size_t>(dstW) * dstH * 4u);
    const float* srgbLut = isSrgb ? GetExactSrgbToLinearLut() : nullptr;
    const std::uint8_t* encLut = isSrgb ? GetExactLinearToSrgbLut4096() : nullptr;

    for (int y = 0; y < dstH; ++y) {
        const int sy0 = std::min(srcH - 1, y * 2);
        const int sy1 = std::min(srcH - 1, sy0 + 1);
        for (int x = 0; x < dstW; ++x) {
            const int sx0 = std::min(srcW - 1, x * 2);
            const int sx1 = std::min(srcW - 1, sx0 + 1);

            const std::uint8_t* p00 = src + (static_cast<std::size_t>(sy0) * srcW + sx0) * 4u;
            const std::uint8_t* p10 = src + (static_cast<std::size_t>(sy0) * srcW + sx1) * 4u;
            const std::uint8_t* p01 = src + (static_cast<std::size_t>(sy1) * srcW + sx0) * 4u;
            const std::uint8_t* p11 = src + (static_cast<std::size_t>(sy1) * srcW + sx1) * 4u;
            std::uint8_t* out = dst.data() + (static_cast<std::size_t>(y) * dstW + x) * 4u;

            if (isNormalMap) {
                Vec3 nSum(0.0f);
                const std::uint8_t* pts[4] = {p00, p10, p01, p11};
                for (int k = 0; k < 4; ++k) {
                    nSum += Vec3(
                        static_cast<float>(pts[k][0]) / 255.0f * 2.0f - 1.0f,
                        static_cast<float>(pts[k][1]) / 255.0f * 2.0f - 1.0f,
                        static_cast<float>(pts[k][2]) / 255.0f * 2.0f - 1.0f
                    );
                }
                const float l2 = glm::dot(nSum, nSum);
                const Vec3 n = (l2 > 1e-8f) ? (nSum * (1.0f / std::sqrt(l2))) : Vec3(0.0f, 0.0f, 1.0f);
                out[0] = static_cast<std::uint8_t>(std::lround(std::clamp(n.x * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                out[1] = static_cast<std::uint8_t>(std::lround(std::clamp(n.y * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                out[2] = static_cast<std::uint8_t>(std::lround(std::clamp(n.z * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                out[3] = static_cast<std::uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
            } else if (isSrgb) {
                for (int c = 0; c < 3; ++c) {
                    const float lin = 0.25f * (srgbLut[p00[c]] + srgbLut[p10[c]] + srgbLut[p01[c]] + srgbLut[p11[c]]);
                    const int lutIdx = std::clamp(static_cast<int>(lin * 4095.0f + 0.5f), 0, 4095);
                    out[c] = encLut[lutIdx];
                }
                out[3] = static_cast<std::uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
            } else {
                for (int c = 0; c < 4; ++c) {
                    out[c] = static_cast<std::uint8_t>((p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
                }
            }
        }
    }
}

void ImageDataRGBA8::GeneratePrebuiltMips(bool normalMap) {
    this->isNormalMap = normalMap;
    prebuiltMips.clear();
    if (!IsValid() || (width <= 1 && height <= 1)) return;
    const std::uint32_t maxDim = static_cast<std::uint32_t>(std::max(width, height));
    const std::uint32_t mipLevels = 1u + static_cast<std::uint32_t>(std::floor(std::log2(static_cast<double>(maxDim))));
    if (mipLevels <= 1u) return;

    prebuiltMips.resize(mipLevels - 1u);
    const std::uint8_t* srcPtr = pixels.data();
    int curW = width;
    int curH = height;
    for (std::uint32_t mip = 1u; mip < mipLevels; ++mip) {
        MipLevelData& dst = prebuiltMips[mip - 1u];
        dst.width = std::max(1, curW / 2);
        dst.height = std::max(1, curH / 2);
        BuildMipLevel(srcPtr, curW, curH, dst.pixels, dst.width, dst.height, srgb, normalMap);
        srcPtr = dst.pixels.data();
        curW = dst.width;
        curH = dst.height;
    }
}

namespace {
bool IsBuiltinPrimitiveKey(const std::string& key) noexcept {
    return key.rfind("primitive://", 0) == 0;
}

PrimitiveMeshType PrimitiveTypeFromKey(const std::string& key) noexcept {
    if (key == "primitive://cube") return PrimitiveMeshType::Cube;
    if (key == "primitive://sphere") return PrimitiveMeshType::Sphere;
    if (key == "primitive://plane") return PrimitiveMeshType::Plane;
    if (key == "primitive://cylinder") return PrimitiveMeshType::Cylinder;
    if (key == "primitive://capsule") return PrimitiveMeshType::Capsule;
    return PrimitiveMeshType::None;
}

std::size_t EstimateMeshBytes(const MeshData& m) noexcept {
    std::size_t bytes = m.vertices.capacity() * sizeof(Vertex)
                      + m.indices.capacity() * sizeof(std::uint32_t)
                      + m.boneLocalBounds.capacity() * sizeof(AABB);
    for (const auto& mt : m.morphTargets) {
        bytes += mt.positionDeltas.capacity() * sizeof(Vec3) + mt.normalDeltas.capacity() * sizeof(Vec3);
    }
    return bytes;
}

template <typename T>
T WaitFutureHelping(const std::shared_future<T>& fut) {
    while (fut.wait_for(std::chrono::microseconds(100)) != std::future_status::ready) {
        (void)JobSystem::Instance().HelpExecuteOne(JobPriority::Normal);
    }
    return fut.get();
}
} // namespace

AssetManager::~AssetManager() {
    {
        std::lock_guard<std::mutex> lock(m_shutdownMutex);
        m_shuttingDown = true;
        if (m_aliveFlag) {
            m_aliveFlag->store(false, std::memory_order_release);
        }
    }
    std::unique_lock<std::mutex> lock(m_shutdownMutex);
    while (m_inFlightPrefetches > 0) {
        lock.unlock();
        (void)JobSystem::Instance().HelpExecuteOne(JobPriority::Normal);
        lock.lock();
        if (m_inFlightPrefetches <= 0) break;
        m_shutdownCv.wait_for(lock, std::chrono::microseconds(100), [this]() { return m_inFlightPrefetches == 0; });
    }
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

std::string AssetManager::ResolveCachedPath(const std::string& rawPath) {
    if (rawPath.empty()) return {};
    const std::uint64_t rootVer = FileSystem::GetRootVersion();
    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (m_cachedRootVersion == rootVer) {
            if (auto it = m_pathResolveCache.find(rawPath); it != m_pathResolveCache.end()) {
                return it->second;
            }
        }
    }
    const std::string resolved = FileSystem::ResolveAssetPath(rawPath);
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    if (m_cachedRootVersion != rootVer) {
        m_pathResolveCache.clear();
        m_negativeCache.clear();
        m_cachedRootVersion = rootVer;
    }
    m_pathResolveCache[rawPath] = resolved;
    return resolved;
}

std::shared_ptr<const MeshData> AssetManager::GetOrCreateBuiltinMesh(PrimitiveMeshType primitive, const std::string& key) {
    PrimitiveMeshType targetType = primitive;
    if (targetType == PrimitiveMeshType::None && IsBuiltinPrimitiveKey(key)) {
        targetType = PrimitiveTypeFromKey(key);
    }
    if (targetType == PrimitiveMeshType::None) return nullptr;

    const std::string pKey = PrimitiveKey(targetType);
    if (pKey.empty()) return nullptr;

    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (auto it = m_meshes.find(pKey); it != m_meshes.end()) {
            return it->second;
        }
    }

    MeshData generated;
    switch (targetType) {
        case PrimitiveMeshType::Cube:     generated = ProceduralMesh::CreateCube(1.0f); break;
        case PrimitiveMeshType::Sphere:   generated = ProceduralMesh::CreateSphere(0.5f, 36, 18); break;
        case PrimitiveMeshType::Plane:    generated = ProceduralMesh::CreatePlane(10.0f, 10.0f, 4.0f); break;
        case PrimitiveMeshType::Cylinder: generated = ProceduralMesh::CreateCylinder(0.5f, 1.0f, 24); break;
        case PrimitiveMeshType::Capsule:  generated = ProceduralMesh::CreateCapsule(0.35f, 0.5f, 24, 8); break;
        default: return nullptr;
    }

    auto ptr = std::make_shared<MeshData>(std::move(generated));
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    auto [it, inserted] = m_meshes.emplace(pKey, ptr);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks["mesh:" + pKey] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
    }
    return it->second;
}

void AssetManager::RegisterMesh(const std::string& key, MeshData mesh) {
    if (key.empty()) return;
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_negativeCache.erase(key);
    std::uint64_t nextRev = mesh.revision > 0 ? mesh.revision : 1;
    if (auto it = m_meshes.find(key); it != m_meshes.end() && it->second) {
        nextRev = std::max(nextRev, it->second->revision + 1);
    }
    auto ptr = std::make_shared<MeshData>(std::move(mesh));
    ptr->revision = nextRev;
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks["mesh:" + key] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
    }
    m_meshes[key] = std::move(ptr);
    m_generation.fetch_add(1, std::memory_order_release);
}

void AssetManager::UnregisterMesh(const std::string& key) {
    if (key.empty()) return;
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_meshes.erase(key);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks.erase("mesh:" + key);
    }
    m_generation.fetch_add(1, std::memory_order_release);
}

std::shared_ptr<const MeshData> AssetManager::GetMesh(const std::string& key, PrimitiveMeshType primitive) {
    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (!key.empty()) {
            if (auto it = m_meshes.find(key); it != m_meshes.end()) {
                std::lock_guard<std::mutex> llock(m_lruMutex);
                m_lruTicks["mesh:" + key] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
                return it->second;
            }
        }
        if (primitive != PrimitiveMeshType::None) {
            const std::string pKey = PrimitiveKey(primitive);
            if (auto it = m_meshes.find(pKey); it != m_meshes.end()) {
                std::lock_guard<std::mutex> llock(m_lruMutex);
                m_lruTicks["mesh:" + pKey] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
                return it->second;
            }
        }
    }

    // 懒按需创建内建基础几何体
    if (primitive != PrimitiveMeshType::None || IsBuiltinPrimitiveKey(key)) {
        if (auto builtin = GetOrCreateBuiltinMesh(primitive, key)) {
            return builtin;
        }
    }

    // 支持 "gltf_mesh://<path>#..." 键按需懒加载对应 glTF 模型
    constexpr const char* kMeshPrefix = "gltf_mesh://";
    if (key.rfind(kMeshPrefix, 0) == 0) {
        const std::size_t start = std::strlen(kMeshPrefix);
        const std::size_t hashPos = key.find('#', start);
        const std::string gltfPath = (hashPos != std::string::npos) ? key.substr(start, hashPos - start) : key.substr(start);
        if (!gltfPath.empty() && LoadGltf(gltfPath)) {
            std::shared_lock<std::shared_mutex> rlock(m_mutex);
            if (auto it = m_meshes.find(key); it != m_meshes.end()) {
                return it->second;
            }
        }
    }
    return nullptr;
}

std::shared_ptr<GltfAsset> AssetManager::LoadGltf(const std::string& path, std::string* outError) {
    if (path.empty()) return nullptr;
    const std::string resolved = ResolveCachedPath(path);
    const std::string negKey = "gltf:" + resolved;
    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (auto it = m_gltfAssets.find(resolved); it != m_gltfAssets.end()) {
            std::lock_guard<std::mutex> llock(m_lruMutex);
            m_lruTicks["gltf:" + resolved] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
        if (m_negativeCache.count(negKey) > 0) {
            return nullptr;
        }
    }

    // 并发去重：若同一路径已在加载，等待共用 future
    std::shared_future<std::shared_ptr<GltfAsset>> waitFuture;
    std::promise<std::shared_ptr<GltfAsset>> ownPromise;
    bool isLoader = false;
    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        auto it = m_inFlightGltf.find(resolved);
        if (it != m_inFlightGltf.end()) {
            waitFuture = it->second;
        } else {
            waitFuture = ownPromise.get_future().share();
            m_inFlightGltf.emplace(resolved, waitFuture);
            isLoader = true;
        }
    }

    if (!isLoader) {
        return WaitFutureHelping(waitFuture);
    }

    std::shared_ptr<GltfAsset> asset;
    try {
        auto loaded = std::make_shared<GltfAsset>();
        const bool ok = GltfLoader::LoadFromFile(resolved, *loaded, outError);

        if (ok) {
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            m_negativeCache.erase(negKey);
            const std::uint64_t tick = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> llock(m_lruMutex);
                for (const auto& prim : loaded->primitives) {
                    m_meshes[prim.key] = std::shared_ptr<const MeshData>(loaded, &prim.mesh);
                    m_lruTicks["mesh:" + prim.key] = tick;
                }
                for (const auto& kv : loaded->embeddedTextures) {
                    m_textures[kv.first] = std::shared_ptr<const ImageDataRGBA8>(loaded, &kv.second);
                    m_lruTicks["tex:" + kv.first] = tick;
                }
                m_lruTicks["gltf:" + resolved] = tick;
            }
            m_gltfAssets[resolved] = loaded;
            asset = std::move(loaded);
        } else {
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            m_negativeCache.insert(negKey);
        }
    } catch (...) {
        asset.reset();
    }

    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        m_inFlightGltf.erase(resolved);
    }
    ownPromise.set_value(asset);
    return asset;
}

Entity AssetManager::ImportGltfIntoWorld(World& world, const std::string& path, const std::string& rootName, std::string* outError) {
    const auto asset = LoadGltf(path, outError);
    if (!asset) return Entity::Null();
    return GltfLoader::InstantiateIntoWorld(world, *asset, rootName);
}

void AssetManager::RegisterTexture(const std::string& key, ImageDataRGBA8 image) {
    if (key.empty() || !image.IsValid()) return;
    auto ptr = std::make_shared<ImageDataRGBA8>(std::move(image));
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_negativeCache.erase("tex:" + key);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks["tex:" + key] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
    }
    m_textures[key] = std::move(ptr);
    m_generation.fetch_add(1, std::memory_order_release);
}

void AssetManager::UnregisterTexture(const std::string& key) {
    if (key.empty()) return;
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_textures.erase(key);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks.erase("tex:" + key);
    }
    m_generation.fetch_add(1, std::memory_order_release);
}

std::shared_ptr<const ImageDataRGBA8> AssetManager::GetTexture(const std::string& key, bool srgb, bool isNormalMap) {
    if (key.empty()) return nullptr;
    const bool isVirtualKey = (key.rfind("gltf_tex://", 0) == 0) || (key.rfind("ui://", 0) == 0) ||
                              (key.rfind("voxel://", 0) == 0) || (key.rfind("test://", 0) == 0) ||
                              (key.rfind("builtin://", 0) == 0);
    const std::string lookupKey = isVirtualKey ? key : ResolveCachedPath(key);
    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (auto it = m_textures.find(lookupKey); it != m_textures.end()) {
            std::lock_guard<std::mutex> llock(m_lruMutex);
            m_lruTicks["tex:" + lookupKey] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
        if (m_negativeCache.count("tex:" + lookupKey) > 0) {
            return nullptr;
        }
    }

    constexpr const char* kTexPrefix = "gltf_tex://";
    if (lookupKey.rfind(kTexPrefix, 0) == 0) {
        const std::size_t start = std::strlen(kTexPrefix);
        const std::size_t hashPos = lookupKey.find('#', start);
        const std::string gltfPath = (hashPos != std::string::npos) ? lookupKey.substr(start, hashPos - start) : lookupKey.substr(start);
        if (!gltfPath.empty() && LoadGltf(gltfPath)) {
            std::shared_lock<std::shared_mutex> rlock(m_mutex);
            if (auto it = m_textures.find(lookupKey); it != m_textures.end()) {
                return it->second;
            }
        }
        return nullptr;
    }

    std::shared_future<std::shared_ptr<const ImageDataRGBA8>> waitFuture;
    std::promise<std::shared_ptr<const ImageDataRGBA8>> ownPromise;
    bool isLoader = false;
    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        auto it = m_inFlightTex.find(lookupKey);
        if (it != m_inFlightTex.end()) {
            waitFuture = it->second;
        } else {
            waitFuture = ownPromise.get_future().share();
            m_inFlightTex.emplace(lookupKey, waitFuture);
            isLoader = true;
        }
    }

    if (!isLoader) {
        return WaitFutureHelping(waitFuture);
    }

    std::shared_ptr<const ImageDataRGBA8> result;
    try {
        ImageDataRGBA8 img;
        if (ImageIO::LoadImageRGBA8(lookupKey, img, srgb)) {
            if (lookupKey.rfind("ui://", 0) != 0 && lookupKey.rfind("voxel://", 0) != 0) {
                img.GeneratePrebuiltMips(isNormalMap);
            }
            auto ptr = std::make_shared<ImageDataRGBA8>(std::move(img));
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            {
                std::lock_guard<std::mutex> llock(m_lruMutex);
                m_lruTicks["tex:" + lookupKey] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            }
            auto [it, inserted] = m_textures.emplace(lookupKey, ptr);
            result = it->second;
        } else {
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            m_negativeCache.insert("tex:" + lookupKey);
        }
    } catch (...) {
        result.reset();
    }

    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        m_inFlightTex.erase(lookupKey);
    }
    ownPromise.set_value(result);
    return result;
}

std::shared_ptr<const ImageDataRGBA32F> AssetManager::GetHdri(const std::string& path) {
    if (path.empty()) return nullptr;
    const std::string resolved = ResolveCachedPath(path);
    const std::string negKey = "hdri:" + resolved;
    {
        std::shared_lock<std::shared_mutex> rlock(m_mutex);
        if (auto it = m_hdris.find(resolved); it != m_hdris.end()) {
            std::lock_guard<std::mutex> llock(m_lruMutex);
            m_lruTicks["hdri:" + resolved] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
        if (m_negativeCache.count(negKey) > 0) {
            return nullptr;
        }
    }

    std::shared_future<std::shared_ptr<const ImageDataRGBA32F>> waitFuture;
    std::promise<std::shared_ptr<const ImageDataRGBA32F>> ownPromise;
    bool isLoader = false;
    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        auto it = m_inFlightHdri.find(resolved);
        if (it != m_inFlightHdri.end()) {
            waitFuture = it->second;
        } else {
            waitFuture = ownPromise.get_future().share();
            m_inFlightHdri.emplace(resolved, waitFuture);
            isLoader = true;
        }
    }

    if (!isLoader) {
        return WaitFutureHelping(waitFuture);
    }

    std::shared_ptr<const ImageDataRGBA32F> result;
    try {
        ImageDataRGBA32F img;
        if (ImageIO::LoadHdriRGBA32F(resolved, img)) {
            auto ptr = std::make_shared<ImageDataRGBA32F>(std::move(img));
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            {
                std::lock_guard<std::mutex> llock(m_lruMutex);
                m_lruTicks["hdri:" + resolved] = m_accessClock.fetch_add(1, std::memory_order_relaxed);
            }
            auto [it, inserted] = m_hdris.emplace(resolved, ptr);
            result = it->second;
        } else {
            std::unique_lock<std::shared_mutex> wlock(m_mutex);
            m_negativeCache.insert(negKey);
        }
    } catch (...) {
        result.reset();
    }

    {
        std::lock_guard<std::mutex> ilock(m_inFlightMutex);
        m_inFlightHdri.erase(resolved);
    }
    ownPromise.set_value(result);
    return result;
}

std::shared_future<std::shared_ptr<const ImageDataRGBA8>> AssetManager::PrefetchTextureAsync(const std::string& key, bool srgb, bool isNormalMap) {
    {
        std::lock_guard<std::mutex> lock(m_shutdownMutex);
        if (m_shuttingDown) {
            std::promise<std::shared_ptr<const ImageDataRGBA8>> p;
            p.set_value(nullptr);
            return p.get_future().share();
        }
        ++m_inFlightPrefetches;
    }
    return JobSystem::Instance().Submit([this, alive = m_aliveFlag, key, srgb, isNormalMap]() -> std::shared_ptr<const ImageDataRGBA8> {
        struct Guard {
            AssetManager* self;
            ~Guard() {
                std::lock_guard<std::mutex> lock(self->m_shutdownMutex);
                if (--self->m_inFlightPrefetches == 0) self->m_shutdownCv.notify_all();
            }
        } guard{this};
        if (!alive || !alive->load(std::memory_order_acquire)) return nullptr;
        return GetTexture(key, srgb, isNormalMap);
    }).share();
}

std::shared_future<std::shared_ptr<GltfAsset>> AssetManager::PrefetchGltfAsync(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(m_shutdownMutex);
        if (m_shuttingDown) {
            std::promise<std::shared_ptr<GltfAsset>> p;
            p.set_value(nullptr);
            return p.get_future().share();
        }
        ++m_inFlightPrefetches;
    }
    return JobSystem::Instance().Submit([this, alive = m_aliveFlag, path]() -> std::shared_ptr<GltfAsset> {
        struct Guard {
            AssetManager* self;
            ~Guard() {
                std::lock_guard<std::mutex> lock(self->m_shutdownMutex);
                if (--self->m_inFlightPrefetches == 0) self->m_shutdownCv.notify_all();
            }
        } guard{this};
        if (!alive || !alive->load(std::memory_order_acquire)) return nullptr;
        return LoadGltf(path, nullptr);
    }).share();
}

std::shared_future<std::shared_ptr<const ImageDataRGBA32F>> AssetManager::PrefetchHdriAsync(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(m_shutdownMutex);
        if (m_shuttingDown) {
            std::promise<std::shared_ptr<const ImageDataRGBA32F>> p;
            p.set_value(nullptr);
            return p.get_future().share();
        }
        ++m_inFlightPrefetches;
    }
    return JobSystem::Instance().Submit([this, alive = m_aliveFlag, path]() -> std::shared_ptr<const ImageDataRGBA32F> {
        struct Guard {
            AssetManager* self;
            ~Guard() {
                std::lock_guard<std::mutex> lock(self->m_shutdownMutex);
                if (--self->m_inFlightPrefetches == 0) self->m_shutdownCv.notify_all();
            }
        } guard{this};
        if (!alive || !alive->load(std::memory_order_acquire)) return nullptr;
        return GetHdri(path);
    }).share();
}

void AssetManager::ReleaseHdri(const std::string& path) {
    if (path.empty()) return;
    const std::string resolved = ResolveCachedPath(path);
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_hdris.erase(resolved);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks.erase("hdri:" + resolved);
    }
    m_generation.fetch_add(1, std::memory_order_release);
}

void AssetManager::InvalidatePath(const std::string& pathOrKey) {
    if (pathOrKey.empty()) return;
    const std::string resolved = ResolveCachedPath(pathOrKey);
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_pathResolveCache.erase(pathOrKey);
    m_negativeCache.erase("tex:" + pathOrKey);
    m_negativeCache.erase("tex:" + resolved);
    m_negativeCache.erase("gltf:" + resolved);
    m_negativeCache.erase("hdri:" + resolved);
    m_negativeCache.erase(pathOrKey);
    m_textures.erase(pathOrKey);
    m_textures.erase(resolved);
    m_meshes.erase(pathOrKey);
    m_hdris.erase(resolved);
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks.erase("tex:" + pathOrKey);
        m_lruTicks.erase("tex:" + resolved);
        m_lruTicks.erase("mesh:" + pathOrKey);
        m_lruTicks.erase("hdri:" + resolved);
        if (auto git = m_gltfAssets.find(resolved); git != m_gltfAssets.end()) {
            if (git->second) {
                for (const auto& prim : git->second->primitives) {
                    m_meshes.erase(prim.key);
                    m_lruTicks.erase("mesh:" + prim.key);
                }
                for (const auto& kv : git->second->embeddedTextures) {
                    m_textures.erase(kv.first);
                    m_lruTicks.erase("tex:" + kv.first);
                }
            }
            m_lruTicks.erase("gltf:" + resolved);
            m_gltfAssets.erase(git);
        }
    }
    m_generation.fetch_add(1, std::memory_order_release);
}

std::size_t AssetManager::GetTotalCpuBytes() const {
    std::shared_lock<std::shared_mutex> rlock(m_mutex);
    std::size_t total = 0;
    for (const auto& kv : m_meshes) {
        if (kv.second) total += EstimateMeshBytes(*kv.second);
    }
    for (const auto& kv : m_textures) {
        if (kv.second) total += EstimateTextureBytes(*kv.second);
    }
    for (const auto& kv : m_hdris) {
        if (kv.second) total += kv.second->pixels.capacity() * sizeof(float);
    }
    return total;
}

std::size_t AssetManager::EvictUnused(std::size_t targetBudgetBytes) {
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    std::size_t currentBytes = 0;
    for (const auto& kv : m_meshes) {
        if (kv.second) currentBytes += EstimateMeshBytes(*kv.second);
    }
    for (const auto& kv : m_textures) {
        if (kv.second) currentBytes += EstimateTextureBytes(*kv.second);
    }
    for (const auto& kv : m_hdris) {
        if (kv.second) currentBytes += kv.second->pixels.capacity() * sizeof(float);
    }
    if (currentBytes <= targetBudgetBytes) return 0;

    std::lock_guard<std::mutex> llock(m_lruMutex);
    auto getTick = [&](const std::string& tickKey) -> std::uint64_t {
        auto it = m_lruTicks.find(tickKey);
        return (it != m_lruTicks.end()) ? it->second : 0u;
    };

    std::size_t freed = 0;
    auto tryEraseHdri = [&]() {
        std::vector<std::pair<std::uint64_t, std::string>> cands;
        for (const auto& kv : m_hdris) {
            if (kv.second && kv.second.use_count() == 1) {
                cands.emplace_back(getTick("hdri:" + kv.first), kv.first);
            }
        }
        std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& c : cands) {
            if (currentBytes <= targetBudgetBytes) break;
            auto it = m_hdris.find(c.second);
            if (it != m_hdris.end() && it->second && it->second.use_count() == 1) {
                const std::size_t b = it->second->pixels.capacity() * sizeof(float);
                currentBytes = (currentBytes > b) ? (currentBytes - b) : 0;
                freed += b;
                m_hdris.erase(it);
                m_lruTicks.erase("hdri:" + c.second);
            }
        }
    };
    auto tryEraseTextures = [&]() {
        std::vector<std::pair<std::uint64_t, std::string>> cands;
        for (const auto& kv : m_textures) {
            if (kv.second && kv.second.use_count() == 1) {
                cands.emplace_back(getTick("tex:" + kv.first), kv.first);
            }
        }
        std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& c : cands) {
            if (currentBytes <= targetBudgetBytes) break;
            auto it = m_textures.find(c.second);
            if (it != m_textures.end() && it->second && it->second.use_count() == 1) {
                const std::size_t b = EstimateTextureBytes(*it->second);
                currentBytes = (currentBytes > b) ? (currentBytes - b) : 0;
                freed += b;
                m_textures.erase(it);
                m_lruTicks.erase("tex:" + c.second);
            }
        }
    };
    auto tryEraseMeshes = [&]() {
        std::vector<std::pair<std::uint64_t, std::string>> cands;
        for (const auto& kv : m_meshes) {
            if (!IsBuiltinPrimitiveKey(kv.first) && kv.second && kv.second.use_count() == 1) {
                cands.emplace_back(getTick("mesh:" + kv.first), kv.first);
            }
        }
        std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& c : cands) {
            if (currentBytes <= targetBudgetBytes) break;
            auto it = m_meshes.find(c.second);
            if (it != m_meshes.end() && it->second && it->second.use_count() == 1) {
                const std::size_t b = EstimateMeshBytes(*it->second);
                currentBytes = (currentBytes > b) ? (currentBytes - b) : 0;
                freed += b;
                m_meshes.erase(it);
                m_lruTicks.erase("mesh:" + c.second);
            }
        }
    };
    auto tryEraseUnusedGltfs = [&]() {
        std::vector<std::pair<std::uint64_t, std::string>> cands;
        cands.reserve(m_gltfAssets.size());
        for (const auto& kv : m_gltfAssets) {
            cands.emplace_back(getTick("gltf:" + kv.first), kv.first);
        }
        std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

        for (const auto& c : cands) {
            if (currentBytes <= targetBudgetBytes) break;
            auto it = m_gltfAssets.find(c.second);
            if (it == m_gltfAssets.end()) continue;
            const auto& asset = it->second;
            if (!asset) {
                m_gltfAssets.erase(it);
                m_lruTicks.erase("gltf:" + c.second);
                continue;
            }
            long expectedRefs = 1;
            for (const auto& prim : asset->primitives) {
                auto mit = m_meshes.find(prim.key);
                if (mit != m_meshes.end() && mit->second.get() == &prim.mesh) ++expectedRefs;
            }
            for (const auto& kv : asset->embeddedTextures) {
                auto tit = m_textures.find(kv.first);
                if (tit != m_textures.end() && tit->second.get() == &kv.second) ++expectedRefs;
            }
            if (asset.use_count() <= expectedRefs) {
                std::size_t b = 0;
                for (const auto& prim : asset->primitives) {
                    b += EstimateMeshBytes(prim.mesh);
                    m_meshes.erase(prim.key);
                    m_lruTicks.erase("mesh:" + prim.key);
                }
                for (const auto& kv : asset->embeddedTextures) {
                    b += EstimateTextureBytes(kv.second);
                    m_textures.erase(kv.first);
                    m_lruTicks.erase("tex:" + kv.first);
                }
                currentBytes = (currentBytes > b) ? (currentBytes - b) : 0;
                freed += b;
                m_lruTicks.erase("gltf:" + c.second);
                m_gltfAssets.erase(it);
            }
        }
    };

    tryEraseHdri();
    if (currentBytes > targetBudgetBytes) tryEraseTextures();
    if (currentBytes > targetBudgetBytes) tryEraseMeshes();
    if (currentBytes > targetBudgetBytes) tryEraseUnusedGltfs();
    if (freed > 0) {
        m_generation.fetch_add(1, std::memory_order_release);
    }
    return freed;
}

void AssetManager::Clear() {
    std::unique_lock<std::shared_mutex> wlock(m_mutex);
    m_meshes.clear();
    m_gltfAssets.clear();
    m_textures.clear();
    m_hdris.clear();
    m_pathResolveCache.clear();
    m_negativeCache.clear();
    {
        std::lock_guard<std::mutex> llock(m_lruMutex);
        m_lruTicks.clear();
    }
    m_generation.fetch_add(1, std::memory_order_release);
}

} // namespace vipterra
