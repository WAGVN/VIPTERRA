#pragma once
/**
 * @file TerrainSystem.h
 * @brief 大尺度高度图地形与 4 层 RGBA 混合材质系统（PUBG 战场核心底座）
 * @details
 *  设计优化：
 *   - 按正方形栅格分辨率 n 缓存共享索引缓冲区与分块局部 AABB（patchBounds），零冗余 CPU 切线计算与高度数组拷贝；
 *   - 提供直接读取 TerrainComponent 的 SampleHeight/SampleNormal 重载，消除寻路烘焙等高频调用下的 ECS 查表；
 *   - 直接调用 TransformSystem::ComputeWorldMatrix 计算世界原点，避免循环内全图 UpdateAll。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/World.h"

#include <functional>
#include <future>
#include <memory>
#include <unordered_map>
#include <vector>

namespace vipterra {

class SceneRenderer;
class PhysicsWorld;

/// 多 Tile 分块开放世界地形生成配置
struct TiledTerrainConfig {
    Vec3 origin{0.0f};
    int tilesX = 4;
    int tilesZ = 4;
    float tileSize = 1000.0f;
    std::uint32_t samplesPerTile = 64;
    float maxHeight = 120.0f;
    float skirtDepth = 6.0f;
};

class TerrainSystem {
public:
    ~TerrainSystem();

    /// 扫描世界中的 TerrainComponent，将标记 dirty 的地形重建为多级 LOD 渲染网格并同步到 Jolt HeightField
    void Update(
        World& world,
        AssetManager& assets,
        SceneRenderer* renderer = nullptr,
        PhysicsWorld* physics = nullptr
    );

    /// 按相机距离更新多 Tile 地形的当前几何 LOD 级别（0=最高精度, 3=最远）
    void UpdateLod(World& world, const Vec3& cameraPos, SceneRenderer* renderer = nullptr);

    /// 创建多 Tile 分块地形（保证相邻 Tile 共享边界高度无缝衔接）
    std::vector<Entity> CreateTiledTerrain(
        World& world,
        const TiledTerrainConfig& cfg,
        const std::function<float(float worldX, float worldZ)>& heightFn
    );

    /// 开启/查询异步 Jolt HeightField 物理烘焙模式（避免主线程同步建 BVH 卡顿）
    void SetAsyncPhysicsEnabled(bool enabled) noexcept { m_asyncPhysics = enabled; }
    bool IsAsyncPhysicsEnabled() const noexcept { return m_asyncPhysics; }
    bool HasPendingPhysicsJobs() const noexcept { return !m_pendingPhysics.empty(); }
    void WaitPendingPhysicsJobs(World& world, PhysicsWorld* physics);
    void CancelAndDrainPhysicsJobs();

    /// 精确双线性采样地形世界高度（基于实体、组件或全场景多 Tile 地形）
    static float SampleHeight(const World& world, Entity terrainEntity, float worldX, float worldZ);
    static float SampleHeight(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ);
    static float SampleWorldHeight(const World& world, float worldX, float worldZ);

    /// 计算地形表面光滑世界法线
    static Vec3 SampleNormal(const World& world, Entity terrainEntity, float worldX, float worldZ);
    static Vec3 SampleNormal(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ);
    static Vec3 SampleWorldNormal(const World& world, float worldX, float worldZ);

private:
    struct PendingHeightFieldJob {
        Entity entity = Entity::Null();
        Vec3 originOffset{0.0f};
        std::future<std::shared_ptr<void>> future;
    };

    void CommitReadyPhysicsJobs(World& world, PhysicsWorld* physics);

    bool m_asyncPhysics = false;
    std::unordered_map<std::uint64_t, PendingHeightFieldJob> m_pendingPhysics;
    std::vector<std::future<std::shared_ptr<void>>> m_retiredPhysicsJobs;
};

} // namespace vipterra
