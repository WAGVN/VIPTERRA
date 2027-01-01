#pragma once
/**
 * @file AssetManager.h
 * @brief 引擎资产注册、共享指针零拷贝引用与缓存中心
 * @details
 *  性能优化设计：
 *   - 读路径使用 std::shared_mutex 共享锁，支持工作线程与渲染线程高并发只读访问；
 *   - 返回 std::shared_ptr<const T>：glTF 子网格/内嵌纹理直接构造 C++17 aliasing shared_ptr，零深拷贝；
 *   - 按需懒生成内建几何体（builtin/primitive://），消除构造与 Clear() 时的 5 份网格冷启动开销；
 *   - 内置路径解析缓存（绑定 FileSystem::GetRootVersion()）、失败负缓存与 in-flight 并发加载去重；
 *   - 支持 JobSystem 异步预取、CPU 内存统计、LRU/引用计数裁剪 EvictUnused() 与 ReleaseHdri()。
 */

#include "vipterra/asset/AssetTypes.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/World.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace vipterra {

class AssetManager {
public:
    AssetManager() = default;
    ~AssetManager();

    /// 注册自定义网格（若覆盖旧键则自动递增 revision 供渲染/物理缓存感知）
    void RegisterMesh(const std::string& key, MeshData mesh);
    void UnregisterMesh(const std::string& key);

    /// 获取或按需生成网格（支持 "primitive://cube" 与 glTF 子网格键）
    std::shared_ptr<const MeshData> GetMesh(const std::string& key, PrimitiveMeshType primitive = PrimitiveMeshType::None);

    /// 加载并缓存 glTF 资产（子网格与内嵌纹理以 aliasing shared_ptr 零拷贝注入缓存）
    std::shared_ptr<GltfAsset> LoadGltf(const std::string& path, std::string* outError = nullptr);

    /// 将 glTF 资产加载并直接实例化到场景世界
    Entity ImportGltfIntoWorld(World& world, const std::string& path, const std::string& rootName = {}, std::string* outError = nullptr);

    /// 注册/获取 RGBA8 纹理图像（优先查内嵌纹理缓存，其次按磁盘路径加载）
    void RegisterTexture(const std::string& key, ImageDataRGBA8 image);
    void UnregisterTexture(const std::string& key);
    std::shared_ptr<const ImageDataRGBA8> GetTexture(const std::string& key, bool srgb = true, bool isNormalMap = false);

    /// 加载并缓存 HDRI 环境贴图
    std::shared_ptr<const ImageDataRGBA32F> GetHdri(const std::string& path);

    /// 异步预取资源（提交至全局 JobSystem）
    std::shared_future<std::shared_ptr<const ImageDataRGBA8>> PrefetchTextureAsync(const std::string& key, bool srgb = true, bool isNormalMap = false);
    std::shared_future<std::shared_ptr<GltfAsset>> PrefetchGltfAsync(const std::string& path);
    std::shared_future<std::shared_ptr<const ImageDataRGBA32F>> PrefetchHdriAsync(const std::string& path);

    /// GPU IBL 烘焙完成后释放庞大的 CPU 端 RGBA32F HDRI 内存
    void ReleaseHdri(const std::string& path);

    /// 主动失效指定路径的缓存与负缓存记录
    void InvalidatePath(const std::string& pathOrKey);

    /// 查询/裁剪 CPU 端缓存字节数（仅淘汰引用计数 == 1 的闲置非内建资产）
    std::size_t GetTotalCpuBytes() const;
    std::size_t EvictUnused(std::size_t targetBudgetBytes = 0);

    /// 资产管理器代数（Clear 时递增）
    std::uint64_t GetGeneration() const noexcept { return m_generation.load(std::memory_order_acquire); }

    /// 获取内建几何体的统一标识键
    static std::string PrimitiveKey(PrimitiveMeshType type);

    /// 清空全部缓存
    void Clear();

private:
    std::string ResolveCachedPath(const std::string& rawPath);
    std::shared_ptr<const MeshData> GetOrCreateBuiltinMesh(PrimitiveMeshType primitive, const std::string& key);

    mutable std::shared_mutex m_mutex;
    std::mutex m_inFlightMutex;

    std::unordered_map<std::string, std::shared_ptr<const MeshData>> m_meshes;
    std::unordered_map<std::string, std::shared_ptr<GltfAsset>> m_gltfAssets;
    std::unordered_map<std::string, std::shared_ptr<const ImageDataRGBA8>> m_textures;
    std::unordered_map<std::string, std::shared_ptr<const ImageDataRGBA32F>> m_hdris;

    std::unordered_map<std::string, std::string> m_pathResolveCache;
    std::uint64_t m_cachedRootVersion = 0;
    std::unordered_set<std::string> m_negativeCache;

    std::unordered_map<std::string, std::shared_future<std::shared_ptr<GltfAsset>>> m_inFlightGltf;
    std::unordered_map<std::string, std::shared_future<std::shared_ptr<const ImageDataRGBA8>>> m_inFlightTex;
    std::unordered_map<std::string, std::shared_future<std::shared_ptr<const ImageDataRGBA32F>>> m_inFlightHdri;

    mutable std::mutex m_lruMutex;
    mutable std::unordered_map<std::string, std::uint64_t> m_lruTicks;
    std::atomic<std::uint64_t> m_accessClock{1};
    std::shared_ptr<std::atomic<bool>> m_aliveFlag = std::make_shared<std::atomic<bool>>(true);
    std::atomic<std::uint64_t> m_generation{1};

    std::mutex m_shutdownMutex;
    std::condition_variable m_shutdownCv;
    bool m_shuttingDown = false;
    int m_inFlightPrefetches = 0;
};

} // namespace vipterra
