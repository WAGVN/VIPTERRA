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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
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
    void SetStreamShape(StreamShape shape) noexcept;
    StreamShape GetStreamShape() const noexcept { return m_streamShape; }
    void SetEnabled(bool enabled) noexcept { m_enabled = enabled; }
    bool IsEnabled() const noexcept { return m_enabled; }
    void BindCellPrefab(int cx, int cz, const std::string& prefabPath);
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

    /// 按观察者世界位置执行滞回区块流式加载/卸载（受 maxLoadsPerFrame 预算控制）
    void Update(World& world, const Vec3& viewerPos);

    bool IsCellLoaded(int cx, int cz) const;
    std::size_t GetLoadedCellCount() const noexcept { return m_loadedCells.size(); }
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

    float m_cellSize = 64.0f;
    int m_loadRadius = 2;
    int m_unloadRadius = 3;
    int m_maxLoadsPerFrame = 2;
    StreamShape m_streamShape = StreamShape::Square;

    std::unordered_map<std::uint64_t, LoadedCell> m_loadedCells;
    std::unordered_map<std::uint64_t, std::string> m_cellPrefabs;
    std::unordered_map<std::uint64_t, CellPrefetchEntry> m_cellPrefetch;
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
};

} // namespace vipterra
