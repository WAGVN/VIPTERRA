/**
 * @file TerrainSystem.cpp
 * @brief 高度图地形网格生成、共享索引缓存、双线性采样与 Jolt HeightField 同步实现
 */

#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace vipterra {
namespace {

constexpr int kPatchQuads = 16;

inline float SampleGridBilinear(const std::vector<float>& grid, int side, float u01, float v01) noexcept {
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

inline int AlignUpPow2(int n) noexcept {
    int p = 16;
    while (p < n && p < 512) p <<= 1;
    return p;
}

struct CachedGridIndices {
    std::vector<std::uint32_t> indices;
    struct PatchSpan {
        int x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        std::uint32_t indexOffset = 0;
        std::uint32_t indexCount = 0;
    };
    std::vector<PatchSpan> spans;
};

/// 获取或构造指定采样边长 n 的分块有序地形索引缓冲（按 kPatchQuads×kPatchQuads 分块）
const CachedGridIndices& GetOrBuildGridIndices(int n) {
    static std::unordered_map<int, CachedGridIndices> s_cache;
    if (auto it = s_cache.find(n); it != s_cache.end()) {
        return it->second;
    }

    CachedGridIndices entry;
    const int quads = n - 1;
    entry.indices.reserve(static_cast<std::size_t>(quads) * quads * 6u);

    for (int pz = 0; pz < quads; pz += kPatchQuads) {
        const int zEnd = std::min(quads, pz + kPatchQuads);
        for (int px = 0; px < quads; px += kPatchQuads) {
            const int xEnd = std::min(quads, px + kPatchQuads);
            CachedGridIndices::PatchSpan span;
            span.x0 = px;
            span.z0 = pz;
            span.x1 = xEnd;
            span.z1 = zEnd;
            span.indexOffset = static_cast<std::uint32_t>(entry.indices.size());

            for (int z = pz; z < zEnd; ++z) {
                for (int x = px; x < xEnd; ++x) {
                    const std::uint32_t i00 = static_cast<std::uint32_t>(z * n + x);
                    const std::uint32_t i10 = static_cast<std::uint32_t>(z * n + (x + 1));
                    const std::uint32_t i01 = static_cast<std::uint32_t>((z + 1) * n + x);
                    const std::uint32_t i11 = static_cast<std::uint32_t>((z + 1) * n + (x + 1));

                    entry.indices.push_back(i00);
                    entry.indices.push_back(i01);
                    entry.indices.push_back(i10);

                    entry.indices.push_back(i10);
                    entry.indices.push_back(i01);
                    entry.indices.push_back(i11);
                }
            }
            span.indexCount = static_cast<std::uint32_t>(entry.indices.size()) - span.indexOffset;
            entry.spans.push_back(span);
        }
    }

    auto [insIt, _] = s_cache.emplace(n, std::move(entry));
    return insIt->second;
}

} // namespace

void TerrainSystem::Update(World& world, AssetManager& assets, SceneRenderer* renderer, PhysicsWorld* physics) {
    const auto* pool = world.GetPool<TerrainComponent>();
    if (!pool || pool->Size() == 0) return;

    world.ForEach<TransformComponent, TerrainComponent>([&](Entity e, TransformComponent&, TerrainComponent& tcComp) {
        auto* tc = &tcComp;
        if (!tc->dirty) return;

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

        // 2. 构建地形顶点网格与分块局部包围盒（直接复用共享索引与 tc->heights）
        MeshData mesh;
        mesh.name = "Terrain_" + std::to_string(e.Pack());
        mesh.vertices.resize(totalSamples);

        const float stepX = tc->sizeX / static_cast<float>(n - 1);
        const float stepZ = tc->sizeZ / static_cast<float>(n - 1);
        const float invMaxIdx = 1.0f / static_cast<float>(n - 1);

        for (int z = 0; z < n; ++z) {
            for (int x = 0; x < n; ++x) {
                const std::size_t idx = static_cast<std::size_t>(z) * n + x;
                const float hWorld = tc->heights[idx] * tc->maxHeight;

                Vertex& v = mesh.vertices[idx];
                v.position = Vec3(static_cast<float>(x) * stepX, hWorld, static_cast<float>(z) * stepZ);
                v.texCoord = Vec2(static_cast<float>(x) * invMaxIdx, static_cast<float>(z) * invMaxIdx);
                v.tangent = Vec4(1.0f, 0.0f, 0.0f, 1.0f);
                v.color = Vec4(1.0f);
            }
        }

        // 中心差分计算光滑法线
        for (int z = 0; z < n; ++z) {
            const int zm = std::max(0, z - 1);
            const int zp = std::min(n - 1, z + 1);
            const float dz = static_cast<float>(zp - zm) * stepZ;
            for (int x = 0; x < n; ++x) {
                const int xm = std::max(0, x - 1);
                const int xp = std::min(n - 1, x + 1);
                const float hL = tc->heights[static_cast<std::size_t>(z) * n + xm] * tc->maxHeight;
                const float hR = tc->heights[static_cast<std::size_t>(z) * n + xp] * tc->maxHeight;
                const float hD = tc->heights[static_cast<std::size_t>(zm) * n + x] * tc->maxHeight;
                const float hU = tc->heights[static_cast<std::size_t>(zp) * n + x] * tc->maxHeight;
                const float dx = static_cast<float>(xp - xm) * stepX;
                mesh.vertices[static_cast<std::size_t>(z) * n + x].normal =
                    glm::normalize(Vec3((hL - hR) / std::max(dx, 1e-4f), 1.0f, (hD - hU) / std::max(dz, 1e-4f)));
            }
        }

        const CachedGridIndices& gridIndices = GetOrBuildGridIndices(n);
        mesh.indices = gridIndices.indices;

        tc->patches.clear();
        tc->patches.reserve(gridIndices.spans.size());
        for (const auto& span : gridIndices.spans) {
            TerrainPatch patch;
            patch.indexOffset = span.indexOffset;
            patch.indexCount = span.indexCount;
            patch.localBounds.min = Vec3(static_cast<float>(span.x0) * stepX, 1e30f, static_cast<float>(span.z0) * stepZ);
            patch.localBounds.max = Vec3(static_cast<float>(span.x1) * stepX, -1e30f, static_cast<float>(span.z1) * stepZ);
            for (int z = span.z0; z <= span.z1; ++z) {
                for (int x = span.x0; x <= span.x1; ++x) {
                    const float hy = mesh.vertices[static_cast<std::size_t>(z) * n + x].position.y;
                    patch.localBounds.min.y = std::min(patch.localBounds.min.y, hy);
                    patch.localBounds.max.y = std::max(patch.localBounds.max.y, hy);
                }
            }
            patch.localBounds.valid = true;
            tc->patches.push_back(patch);
        }
        mesh.RecomputeBounds();

        tc->meshKey = "terrain://" + std::to_string(e.Pack());
        assets.RegisterMesh(tc->meshKey, std::move(mesh));
        if (renderer) renderer->InvalidateMesh(tc->meshKey);

        // 3. 同步至 Jolt HeightFieldShape（局部计算目标世界原点，消除全图 UpdateAll）
        if (physics) {
            const Mat4 worldMat = TransformSystem::ComputeWorldMatrix(world, e);
            const Vec3 originOffset(worldMat[3]);
            const Vec3 hfScale(stepX, tc->maxHeight, stepZ);
            physics->SetEntityHeightField(
                e, tc->heights.data(), tc->sampleCount, originOffset, hfScale, 0x0001, 0xFFFF
            );
        }

        tc->dirty = false;
    });
}

float TerrainSystem::SampleHeight(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ) {
    if (tc.heights.empty() || tc.sampleCount < 2) return 0.0f;
    const float u = (worldX - origin.x) / std::max(1e-4f, tc.sizeX);
    const float v = (worldZ - origin.z) / std::max(1e-4f, tc.sizeZ);
    return origin.y + SampleGridBilinear(tc.heights, static_cast<int>(tc.sampleCount), u, v) * tc.maxHeight;
}

Vec3 TerrainSystem::SampleNormal(const TerrainComponent& tc, const Vec3& origin, float worldX, float worldZ) {
    const float eps = 0.5f;
    const float hL = SampleHeight(tc, origin, worldX - eps, worldZ);
    const float hR = SampleHeight(tc, origin, worldX + eps, worldZ);
    const float hD = SampleHeight(tc, origin, worldX, worldZ - eps);
    const float hU = SampleHeight(tc, origin, worldX, worldZ + eps);
    return glm::normalize(Vec3(hL - hR, 2.0f * eps, hD - hU));
}

float TerrainSystem::SampleHeight(const World& world, Entity terrainEntity, float worldX, float worldZ) {
    const auto* tc = world.GetComponent<TerrainComponent>(terrainEntity);
    const auto* tf = world.GetComponent<TransformComponent>(terrainEntity);
    if (!tc || !tf || tc->heights.empty() || tc->sampleCount < 2) return 0.0f;
    return SampleHeight(*tc, tf->GetWorldPosition(), worldX, worldZ);
}

Vec3 TerrainSystem::SampleNormal(const World& world, Entity terrainEntity, float worldX, float worldZ) {
    const auto* tc = world.GetComponent<TerrainComponent>(terrainEntity);
    const auto* tf = world.GetComponent<TransformComponent>(terrainEntity);
    if (!tc || !tf || tc->heights.empty() || tc->sampleCount < 2) return Vec3(0.0f, 1.0f, 0.0f);
    return SampleNormal(*tc, tf->GetWorldPosition(), worldX, worldZ);
}

} // namespace vipterra
