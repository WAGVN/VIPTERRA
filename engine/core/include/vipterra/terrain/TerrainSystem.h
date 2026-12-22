#pragma once
/**
 * @file TerrainSystem.h
 * @brief 大尺度高度图地形与 4 层 RGBA 混合材质系统（PUBG 战场核心底座）
 * @details
 *  能力：
 *   - 支持 8-bit/16-bit 高度图 PNG 解码或程序化高度矩阵生成地形几何网格；
 *   - 自动重采样至 Jolt 兼容幂次方格点构建 JPH::HeightFieldShape 精确物理地形；
 *   - 提供连续世界坐标双线性高度采样 SampleHeight() 与曲面法线采样 SampleNormal()；
 *   - 配合 terrain_splat.vert/.frag 实现 4 通道权重混合（草地/岩石/泥土/沙砾）。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

namespace vipterra {

class SceneRenderer;
class PhysicsWorld;

class TerrainSystem {
public:
    /// 扫描世界中的 TerrainComponent，将标记 dirty 的地形重建为渲染网格并同步到 Jolt HeightField
    void Update(World& world, AssetManager& assets, SceneRenderer* renderer = nullptr, PhysicsWorld* physics = nullptr);

    /// 精确双线性采样地形世界高度（坐标位于实体局部 [0..sizeX, 0..sizeZ] 经实体变换后的位置）
    static float SampleHeight(const World& world, Entity terrainEntity, float worldX, float worldZ);

    /// 计算地形表面光滑世界法线
    static Vec3 SampleNormal(const World& world, Entity terrainEntity, float worldX, float worldZ);
};

} // namespace vipterra
