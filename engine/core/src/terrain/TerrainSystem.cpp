/**
 * @file TerrainSystem.cpp
 * @brief 高度图地形网格生成、双线性采样与 Jolt HeightField 同步实现
 */

#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <algorithm>
#include <cmath>

namespace vipterra {
namespace {

inline float SampleGridBilinear(const std::vector<float>& grid, int side, float u01, float v01) {
    if (grid.empty() || side < 2) return 0.0f;
    const float fx = std::clamp(u01, 0.0f, 1.0f) * static_cast<float>(side - 1);
    const float fz = std::clamp(v01, 0.0f, 1.0f) * static_cast<float>(side - 1);
    const int x0 = std::min(side - 2, static_cast<int>(std::floor(fx)));
    const int z0 = std::min(side - 2, static_cast<int>(std::floor(fz)));
    const float tx = fx - static_cast<float>(x0);
    const float tz = fz - static_cast<float>(z0);

    const float h00 = grid[static_cast<std::size_t>(z0) * side + x0];
    const float h10 = grid[static_cast<std::size_t>(z0) * side + (x0 + 1)];
    const float h01 = grid[static_cast<std::size_t>(z0 + 1) * side + x0];
    const float h11 = grid[static_cast<std::size_t>(z0 + 1) * side + (x0 + 1)];
    const float hx0 = h00 + (h10 - h00) * tx;
    const float hx1 = h01 + (h11 - h01) * tx;
    return hx0 + (hx1 - hx0) * tz;
}

inline int AlignUpPow2(int n) {
    int p = 16;
    while (p < n && p < 512) p <<= 1;
    return p;
}

} // namespace

void TerrainSystem::Update(World& world, AssetManager& assets, SceneRenderer* renderer, PhysicsWorld* physics) {
    for (Entity e : world.View<TransformComponent, TerrainComponent>()) {
        auto* tc = world.GetComponent<TerrainComponent>(e);
        if (!tc->dirty) continue;

        // 1. 如指定了磁盘高度图文件则解码 8/16-bit PNG；否则使用程序化/自定义 heights 阵列
        if (!tc->heightmapPath.empty() && tc->heights.empty()) {
            int hw = 0, hh = 0;
            std::vector<float> loaded;
            if (ImageIO::LoadHeightmapNormalized(tc->heightmapPath, hw, hh, loaded)) {
                const int target = AlignUpPow2(std::min(256, std::max(16, std::max(hw, hh))));
                tc->sampleCount = static_cast<std::uint32_t>(target);
                tc->heights.resize(static_cast<std::size_t>(target) * target);
                for (int z = 0; z < target; ++z) {
                    const int srcZ = std::min(hh - 1, z * hh / target);
                    for (int x = 0; x < target; ++x) {
                        const int srcX = std::min(hw - 1, x * hw / target);
                        tc->heights[static_cast<std::size_t>(z) * target + x] =
                            loaded[static_cast<std::size_t>(srcZ) * hw + srcX];
                    }
                }
            }
        }

        // 确保样本尺寸对齐为 Jolt 兼容的 2 的幂（>= 16 且为 mBlockSize=4 的整数倍）
        const int n = AlignUpPow2(std::max<int>(16, static_cast<int>(tc->sampleCount)));
        tc->sampleCount = static_cast<std::uint32_t>(n);
        const std::size_t totalSamples = static_cast<std::size_t>(n) * n;
        if (tc->heights.size() != totalSamples) {
            if (tc->heights.empty()) {
                tc->heights.assign(totalSamples, 0.0f);
            } else {
                const int oldSide = std::max(2, static_cast<int>(std::sqrt(static_cast<double>(tc->heights.size()))));
                std::vector<float> resampled(totalSamples, 0.0f);
                for (int z = 0; z < n; ++z) {
                    for (int x = 0; x < n; ++x) {
                        resampled[static_cast<std::size_t>(z) * n + x] = SampleGridBilinear(
                            tc->heights, oldSide,
                            static_cast<float>(x) / static_cast<float>(n - 1),
                            static_cast<float>(z) / static_cast<float>(n - 1)
                        );
                    }
                }
                tc->heights = std::move(resampled);
            }
        }

        // 2. 构建地形顶点网格与物理世界高度阵
        MeshData mesh;
        mesh.name = "Terrain_" + std::to_string(e.Pack());
        mesh.vertices.resize(totalSamples);
        std::vector<float> worldHeights(totalSamples, 0.0f);

        const float stepX = tc->sizeX / static_cast<float>(n - 1);
        const float stepZ = tc->sizeZ / static_cast<float>(n - 1);

        for (int z = 0; z < n; ++z) {
            for (int x = 0; x < n; ++x) {
                const std::size_t idx = static_cast<std::size_t>(z) * n + x;
                const float hWorld = tc->heights[idx] * tc->maxHeight;
                worldHeights[idx] = tc->heights[idx];

                Vertex& v = mesh.vertices[idx];
                v.position = Vec3(static_cast<float>(x) * stepX, hWorld, static_cast<float>(z) * stepZ);
                v.texCoord = Vec2(static_cast<float>(x) / static_cast<float>(n - 1),
                                  static_cast<float>(z) / static_cast<float>(n - 1));
                v.color = Vec4(1.0f);
            }
        }

        // 中心差分计算平滑法线
        for (int z = 0; z < n; ++z) {
            for (int x = 0; x < n; ++x) {
                const int xm = std::max(0, x - 1);
                const int xp = std::min(n - 1, x + 1);
                const int zm = std::max(0, z - 1);
                const int zp = std::min(n - 1, z + 1);
                const float hL = tc->heights[static_cast<std::size_t>(z) * n + xm] * tc->maxHeight;
                const float hR = tc->heights[static_cast<std::size_t>(z) * n + xp] * tc->maxHeight;
                const float hD = tc->heights[static_cast<std::size_t>(zm) * n + x] * tc->maxHeight;
                const float hU = tc->heights[static_cast<std::size_t>(zp) * n + x] * tc->maxHeight;
                const float dx = static_cast<float>(xp - xm) * stepX;
                const float dz = static_cast<float>(zp - zm) * stepZ;
                mesh.vertices[static_cast<std::size_t>(z) * n + x].normal =
                    glm::normalize(Vec3((hL - hR) / std::max(dx, 1e-4f), 1.0f, (hD - hU) / std::max(dz, 1e-4f)));
            }
        }

        // 右手系 CCW 三角剖分（+Y 朝上，-Z/+X 平面对应）
        mesh.indices.reserve(static_cast<std::size_t>(n - 1) * (n - 1) * 6);
        for (int z = 0; z < n - 1; ++z) {
            for (int x = 0; x < n - 1; ++x) {
                const std::uint32_t i00 = static_cast<std::uint32_t>(z * n + x);
                const std::uint32_t i10 = static_cast<std::uint32_t>(z * n + (x + 1));
                const std::uint32_t i01 = static_cast<std::uint32_t>((z + 1) * n + x);
                const std::uint32_t i11 = static_cast<std::uint32_t>((z + 1) * n + (x + 1));

                mesh.indices.push_back(i00);
                mesh.indices.push_back(i01);
                mesh.indices.push_back(i10);

                mesh.indices.push_back(i10);
                mesh.indices.push_back(i01);
                mesh.indices.push_back(i11);
            }
        }
        ProceduralMesh::ComputeTangents(mesh);
        mesh.RecomputeBounds();

        tc->meshKey = "terrain://" + std::to_string(e.Pack());
        assets.RegisterMesh(tc->meshKey, std::move(mesh));
        if (renderer) renderer->InvalidateMesh(tc->meshKey);

        // 3. 同步至 Jolt HeightFieldShape
        if (physics) {
            TransformSystem::UpdateAll(world);
            const auto* tf = world.GetComponent<TransformComponent>(e);
            const Vec3 originOffset = tf->GetWorldPosition();
            const Vec3 hfScale(stepX, tc->maxHeight, stepZ);
            physics->SetEntityHeightField(
                e, worldHeights.data(), tc->sampleCount, originOffset, hfScale, 0x0001, 0xFFFF
            );
        }

        tc->dirty = false;
    }
}

float TerrainSystem::SampleHeight(const World& world, Entity terrainEntity, float worldX, float worldZ) {
    const auto* tc = world.GetComponent<TerrainComponent>(terrainEntity);
    const auto* tf = world.GetComponent<TransformComponent>(terrainEntity);
    if (!tc || !tf || tc->heights.empty() || tc->sampleCount < 2) return 0.0f;

    const Vec3 origin = tf->GetWorldPosition();
    const float u = (worldX - origin.x) / std::max(1e-4f, tc->sizeX);
    const float v = (worldZ - origin.z) / std::max(1e-4f, tc->sizeZ);
    return origin.y + SampleGridBilinear(tc->heights, static_cast<int>(tc->sampleCount), u, v) * tc->maxHeight;
}

Vec3 TerrainSystem::SampleNormal(const World& world, Entity terrainEntity, float worldX, float worldZ) {
    const float eps = 0.5f;
    const float hL = SampleHeight(world, terrainEntity, worldX - eps, worldZ);
    const float hR = SampleHeight(world, terrainEntity, worldX + eps, worldZ);
    const float hD = SampleHeight(world, terrainEntity, worldX, worldZ - eps);
    const float hU = SampleHeight(world, terrainEntity, worldX, worldZ + eps);
    return glm::normalize(Vec3(hL - hR, 2.0f * eps, hD - hU));
}

} // namespace vipterra
