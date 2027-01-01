#pragma once
/**
 * @file WorldStreamer.h
 * @brief 开放世界分区流式加载器与浮点原点偏移（Origin Shifting）系统
 * @details
 *  设计要点：
 *   - 支持 Square（默认）与 Circle（圆形剔除）两种流式加载区域形态；
 *   - 静止观察者快速路径 + 增量距离队列，避免每帧重复扫描排序；
 *   - 预制体流式生成采用 updateTransforms=false 延后单次批量刷新矩阵；
 *   - ShiftWorldOrigin 同步平移物理、体素、AI、导航、相机、弹道与粒子子系统世界坐标。
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vipterra {

class PhysicsWorld;
class VoxelWorld;
class AiSystem;
class NavigationSystem;
class NavGrid;
class BallisticsSystem;
class ParticleSystem;
class AssetManager;
class SceneRenderer;

/// 大世界浮点原点平移监听接口（供内置与游戏自定义子系统接入）
class IWorldOriginAware {
public:
    virtual ~IWorldOriginAware() = default;
    virtual void OnWorldOriginShifted(const Vec3& shiftDelta, const glm::dvec3& totalOriginOffset) = 0;
};

enum class StreamShape : std::uint8_t {
    Square = 0, // 方形区块网格（默认，保证 3x3 严格网格语义兼容）
    Circle = 1  // 圆形半径剔除（可减约 21% 角部分区）
};

/// 开放世界流式加载每帧预算（同时约束耗时、字节数、实体数与区块数）
struct StreamBudget {
    float maxTimeMs = 2.0f;
    std::size_t maxBytes = 8ull * 1024ull * 1024ull;
    std::uint32_t maxEntities = 64u;
    int maxCellsPerFrame = 2;
};

/// 分区 2 级 HLOD 代理配置（远距用低模代理替代完整分区实体）
struct CellHlodBinding {
    int cx = 0;
    int cz = 0;
    std::string lod1MeshPath;
    std::string lod2MeshPath;
    float lod1RadiusCells = 4.0f;
    float lod2RadiusCells = 7.0f;
};

struct WorldShiftTargets {
    VoxelWorld* voxels = nullptr;
    AiSystem* ai = nullptr;
    NavigationSystem* navigation = nullptr;
    NavGrid* navGrid = nullptr;
    BallisticsSystem* ballistics = nullptr;
    ParticleSystem* particles = nullptr;
    SceneRenderer* renderer = nullptr;
};

/// 流式分区状态持久化存储抽象接口
class ICellStateStore {
public:
    virtual ~ICellStateStore() = default;
    virtual bool SaveCellState(int cx, int cz, const std::vector<std::uint8_t>& data) = 0;
    virtual bool LoadCellState(int cx, int cz, std::vector<std::uint8_t>& outData) = 0;
    virtual void Flush() {}
};

class WorldStreamer {
public:
    using CellLoadCallback = std::function<void(int cx, int cz, std::vector<Entity>& outSpawnedEntities)>;
    using CellUnloadCallback = std::function<void(int cx, int cz)>;

    void Configure(float cellSize, int loadRadius, int unloadRadius, int maxLoadsPerFrame = 2);
    void SetStreamBudget(const StreamBudget& budget) noexcept;
    const StreamBudget& GetStreamBudget() const noexcept { return m_budget; }
    void SetAsyncLoading(bool enabled) noexcept { m_asyncLoading = enabled; }
    bool IsAsyncLoading() const noexcept { return m_asyncLoading; }
    void SetStreamShape(StreamShape shape) noexcept;
    StreamShape GetStreamShape() const noexcept { return m_streamShape; }
    void SetEnabled(bool enabled) noexcept { m_enabled = enabled; }
    bool IsEnabled() const noexcept { return m_enabled; }
    void BindCellPrefab(int cx, int cz, const std::string& prefabPath);
    void BindCellHlod(
        int cx,
        int cz,
        const std::string& lod1MeshPath,
        const std::string& lod2MeshPath,
        float lod1RadiusCells = 4.0f,
        float lod2RadiusCells = 7.0f
    );
    void BindCellDataLayer(int cx, int cz, const std::string& layerName);
    void SetDataLayerEnabled(const std::string& layerName, bool enabled);
    bool IsDataLayerEnabled(const std::string& layerName) const;
    void BindCellPrefetchAssets(int cx, int cz, std::vector<std::string> gltfPaths, std::vector<std::string> texPaths);
    void SetResourceTargets(AssetManager* assets, SceneRenderer* renderer) noexcept {
        m_assets = assets;
        m_renderer = renderer;
    }
    void SetCellCallbacks(CellLoadCallback onLoad, CellUnloadCallback onUnload);
    void SetCellStateStore(std::shared_ptr<ICellStateStore> store);
    void SetPersistenceDirectory(const std::string& dirPath);
    void FlushPersistence(World* world = nullptr);
    std::size_t GetLastPersistBytes() const noexcept { return m_lastPersistBytes; }

    /// 按观察者世界位置执行滞回区块流式加载/卸载（受 StreamBudget 预算控制）
    void Update(World& world, const Vec3& viewerPos);

    virtual ~WorldStreamer() { Clear(nullptr); }

    bool IsCellLoaded(int cx, int cz) const;
    bool HasPendingAsyncLoads() const noexcept { return !m_asyncLoads.empty(); }
    void FlushAsyncLoads(World& world);
    std::size_t GetLoadedCellCount() const noexcept { return m_loadedCells.size(); }
    std::size_t GetActiveHlodProxyCount() const noexcept { return m_hlodProxies.size(); }
    void Clear(World* world = nullptr);

    /// 平移全部根实体与各子系统坐标，防止超大世界单精度浮点抖动
    void ShiftWorldOrigin(
        World& world,
        const Vec3& shiftDelta,
        PhysicsWorld* physics = nullptr,
        const WorldShiftTargets* targets = nullptr
    );
    glm::dvec3 GetWorldOriginOffset() const noexcept { return m_originOffset; }
    void ResetOriginOffset() noexcept { m_originOffset = glm::dvec3(0.0); }

    void RegisterOriginListener(IWorldOriginAware* listener);
    void UnregisterOriginListener(IWorldOriginAware* listener);
    void AddOriginShiftCallback(std::function<void(const Vec3&, const glm::dvec3&)> cb);

    IVec2 WorldToCell(const Vec3& pos) const noexcept;

private:
    static std::uint64_t PackCellKey(int cx, int cz) noexcept;
    void CleanupUnloadedCellResources(
        World& world,
        const std::vector<std::string>& candidateMeshes,
        const std::vector<std::string>& candidateTextures
    );
    void PrefetchNextQueuedCells();
    void UpdateHlodProxies(World& world, const IVec2& center);
    void DestroyHlodProxy(World& world, std::uint64_t key);
    bool IsCellAllowedByDataLayer(std::uint64_t key) const;

    struct CellPrefetchEntry {
        std::vector<std::string> gltfPaths;
        std::vector<std::string> texPaths;
    };

    struct LoadedCell {
        int cx = 0;
        int cz = 0;
        std::vector<Entity> entities;
    };

    struct PendingCell {
        int cx = 0;
        int cz = 0;
        int distSq = 0;
    };

    struct PreparedCellPayload {
        int cx = 0;
        int cz = 0;
        bool hasSavedState = false;
        std::vector<std::uint8_t> savedBytes;
        std::string prefabPath;
        bool hasPrefab = false;
        std::size_t estimatedBytes = 0;
        std::uint32_t estimatedEntities = 1u;
    };

    struct AsyncCellLoad {
        int cx = 0;
        int cz = 0;
        int distSq = 0;
        std::shared_ptr<std::atomic<bool>> cancelled;
        std::future<PreparedCellPayload> future;
    };

    struct HlodProxyState {
        Entity entity = Entity::Null();
        int level = 0;
    };

    float m_cellSize = 64.0f;
    int m_loadRadius = 2;
    int m_unloadRadius = 3;
    int m_maxLoadsPerFrame = 2;
    StreamBudget m_budget;
    StreamShape m_streamShape = StreamShape::Square;

    std::unordered_map<std::uint64_t, LoadedCell> m_loadedCells;
    std::unordered_map<std::uint64_t, std::string> m_cellPrefabs;
    std::unordered_map<std::uint64_t, CellPrefetchEntry> m_cellPrefetch;
    std::unordered_map<std::uint64_t, AsyncCellLoad> m_asyncLoads;
    std::vector<std::future<PreparedCellPayload>> m_cancelledAsyncLoads;
    std::unordered_map<std::uint64_t, CellHlodBinding> m_hlodBindings;
    std::unordered_map<std::uint64_t, HlodProxyState> m_hlodProxies;
    std::unordered_map<std::uint64_t, std::string> m_cellDataLayers;
    std::unordered_set<std::string> m_disabledDataLayers;
    std::vector<PendingCell> m_pendingQueue;
    std::size_t m_queueCursor = 0;
    IVec2 m_lastCenter{0, 0};
    bool m_hasLastCenter = false;
    bool m_queueDirty = true;

    CellLoadCallback m_onLoad;
    CellUnloadCallback m_onUnload;
    std::shared_ptr<ICellStateStore> m_cellStore;
    std::string m_persistenceDir;
    std::size_t m_lastPersistBytes = 0;
    glm::dvec3 m_originOffset{0.0};
    AssetManager* m_assets = nullptr;
    SceneRenderer* m_renderer = nullptr;
    std::vector<IWorldOriginAware*> m_originListeners;
    std::vector<std::function<void(const Vec3&, const glm::dvec3&)>> m_originCallbacks;
    bool m_enabled = false;
    bool m_asyncLoading = false;
};

} // namespace vipterra
