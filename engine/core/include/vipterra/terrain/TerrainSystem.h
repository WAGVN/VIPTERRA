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

namespace vipterra {

class SceneRenderer;
class PhysicsWorld;

class TerrainSystem {
public:
    /// 扫描世界中的 TerrainComponent，将标记 dirty 的地形重建为渲染网格并同步到 Jolt HeightField
    void Update(World& world, AssetManager& assets, SceneRenderer* renderer = nullptr, PhysicsWorld* physics = nullptr);

    /// 精确双线性采样地形世界高度（基于实体或直接基于 TerrainComponent 引用）
    static float SampleHeight(const World& world, Entity terrainEntity, float worldX, float worldZ);
    static float SampleHeight(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ);

    /// 计算地形表面光滑世界法线
    static Vec3 SampleNormal(const World& world, Entity terrainEntity, float worldX, float worldZ);
    static Vec3 SampleNormal(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ);
};

} // namespace vipterra
