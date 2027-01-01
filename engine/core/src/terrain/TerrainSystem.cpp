/**
 * @file TerrainSystem.cpp
 * @brief 高度图地形网格生成、共享索引缓存、双线性采样与 Jolt HeightField 同步实现
 */

#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vipterra {
namespace {

constexpr int kPatchQuads = 16;

inline float SampleGridBilinear(const std::vector<float>& grid, int side, float u01, float v01) noexcept {
    if (side < 2 || grid.size() < static_cast<std::size_t>(side) * static_cast<std::size_t>(side)) return 0.0f;
    if (!std::isfinite(u01) || !std::isfinite(v01)) return 0.0f;
    const float fx = std::clamp(u01, 0.0f, 1.0f) * static_cast<float>(side - 1);
    const float fz = std::clamp(v01, 0.0f, 1.0f) * static_cast<float>(side - 1);
    const int x0 = std::min(side - 2, static_cast<int>(std::floor(fx)));
    const int z0 = std::min(side - 2, static_cast<int>(std::floor(fz)));
    const float tx = fx - static_cast<float>(x0);
    const float tz = fz - static_cast<float>(z0);

    auto readH = [&](int gx, int gz) noexcept {
        const float h = grid[static_cast<std::size_t>(gz) * side + gx];
        return std::isfinite(h) ? h : 0.0f;
    };
    const float h00 = readH(x0, z0);
    const float h10 = readH(x0 + 1, z0);
    const float h01 = readH(x0, z0 + 1);
    const float h11 = readH(x0 + 1, z0 + 1);
    const float hx0 = h00 + (h10 - h00) * tx;
    const float hx1 = h01 + (h11 - h01) * tx;
    return hx0 + (hx1 - hx0) * tz;
}

inline int AlignUpPow2(int n) noexcept {
    int p = 16;
    while (p < n && p < 2048) p <<= 1;
    return p;
}

/// 生成指定 LOD 步长与边界裙边（Skirt）的地形网格（防止相邻不同 LOD Tile 出现 T-junction 裂缝）
MeshData BuildTerrainLodMesh(
    const TerrainComponent& tc,
    const std::string& name,
    int n,
    int stride,
    float skirtDepth,
    const std::vector<Vec3>& fullNormals
) {
    MeshData mesh;
    mesh.name = name;
    const int s = std::max(1, stride);
    std::vector<int> gridIndices;
    for (int i = 0; i < n; i += s) gridIndices.push_back(i);
    if (gridIndices.back() != n - 1) gridIndices.push_back(n - 1);
    const int lodN = static_cast<int>(gridIndices.size());

    const float stepX = tc.sizeX / static_cast<float>(n - 1);
    const float stepZ = tc.sizeZ / static_cast<float>(n - 1);
    const float invMaxIdx = 1.0f / static_cast<float>(n - 1);

    mesh.vertices.resize(static_cast<std::size_t>(lodN) * lodN);
    for (int lz = 0; lz < lodN; ++lz) {
        const int z = gridIndices[static_cast<std::size_t>(lz)];
        for (int lx = 0; lx < lodN; ++lx) {
            const int x = gridIndices[static_cast<std::size_t>(lx)];
            const std::size_t fullIdx = static_cast<std::size_t>(z) * n + x;
            const std::size_t dstIdx = static_cast<std::size_t>(lz) * lodN + lx;
            Vertex& v = mesh.vertices[dstIdx];
            v.position = Vec3(static_cast<float>(x) * stepX, tc.heights[fullIdx] * tc.maxHeight, static_cast<float>(z) * stepZ);
            v.normal = fullNormals[fullIdx];
            v.texCoord = Vec2(static_cast<float>(x) * invMaxIdx, static_cast<float>(z) * invMaxIdx);
            v.tangent = Vec4(1.0f, 0.0f, 0.0f, 1.0f);
            v.color = Vec4(1.0f);
        }
    }

    mesh.indices.reserve(static_cast<std::size_t>(lodN - 1) * (lodN - 1) * 6u);
    for (int lz = 0; lz < lodN - 1; ++lz) {
        for (int lx = 0; lx < lodN - 1; ++lx) {
            const std::uint32_t i00 = static_cast<std::uint32_t>(lz * lodN + lx);
            const std::uint32_t i10 = static_cast<std::uint32_t>(lz * lodN + (lx + 1));
            const std::uint32_t i01 = static_cast<std::uint32_t>((lz + 1) * lodN + lx);
            const std::uint32_t i11 = static_cast<std::uint32_t>((lz + 1) * lodN + (lx + 1));
            mesh.indices.push_back(i00);
            mesh.indices.push_back(i01);
            mesh.indices.push_back(i10);
            mesh.indices.push_back(i10);
            mesh.indices.push_back(i01);
            mesh.indices.push_back(i11);
        }
    }

    // 沿四条外边界追加垂直裙边（Skirt）消除跨 Tile LOD 缝隙
    if (skirtDepth > 0.001f && lodN >= 2) {
        auto addSkirtStrip = [&](const std::vector<std::uint32_t>& edgeVerts, bool flipWinding) {
            const std::uint32_t base = static_cast<std::uint32_t>(mesh.vertices.size());
            for (std::uint32_t topIdx : edgeVerts) {
                Vertex skirtV = mesh.vertices[topIdx];
                skirtV.position.y -= skirtDepth;
                mesh.vertices.push_back(skirtV);
            }
            for (std::size_t i = 0; i + 1 < edgeVerts.size(); ++i) {
                const std::uint32_t t0 = edgeVerts[i];
                const std::uint32_t t1 = edgeVerts[i + 1];
                const std::uint32_t b0 = base + static_cast<std::uint32_t>(i);
                const std::uint32_t b1 = base + static_cast<std::uint32_t>(i + 1);
                if (!flipWinding) {
                    mesh.indices.push_back(t0); mesh.indices.push_back(b0); mesh.indices.push_back(t1);
                    mesh.indices.push_back(t1); mesh.indices.push_back(b0); mesh.indices.push_back(b1);
                } else {
                    mesh.indices.push_back(t0); mesh.indices.push_back(t1); mesh.indices.push_back(b0);
                    mesh.indices.push_back(t1); mesh.indices.push_back(b1); mesh.indices.push_back(b0);
                }
            }
        };
        std::vector<std::uint32_t> topEdge(lodN), bottomEdge(lodN), leftEdge(lodN), rightEdge(lodN);
        for (int i = 0; i < lodN; ++i) {
            topEdge[i] = static_cast<std::uint32_t>(i);
            bottomEdge[i] = static_cast<std::uint32_t>((lodN - 1) * lodN + i);
            leftEdge[i] = static_cast<std::uint32_t>(i * lodN);
            rightEdge[i] = static_cast<std::uint32_t>(i * lodN + (lodN - 1));
        }
        // 保证四条边界裙边朝外（Top=-Z, Bottom=+Z, Left=-X, Right=+X）为 CCW 正面
        addSkirtStrip(topEdge, true);
        addSkirtStrip(bottomEdge, false);
        addSkirtStrip(leftEdge, false);
        addSkirtStrip(rightEdge, true);
    }

    mesh.RecomputeBounds();
    return mesh;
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

/// 获取或构造指定采样边长 n 的分块有序地形索引缓冲（按 kPatchQuads×kPatchQuads 分块，互斥保护多线程安全）
std::shared_ptr<const CachedGridIndices> GetOrBuildGridIndices(int n) {
    static std::mutex s_cacheMutex;
    static std::unordered_map<int, std::shared_ptr<const CachedGridIndices>> s_cache;
    std::lock_guard<std::mutex> lock(s_cacheMutex);
    if (auto it = s_cache.find(n); it != s_cache.end()) {
        return it->second;
    }

    auto entry = std::make_shared<CachedGridIndices>();
    const int quads = n - 1;
    entry->indices.reserve(static_cast<std::size_t>(quads) * quads * 6u);

    for (int pz = 0; pz < quads; pz += kPatchQuads) {
        const int zEnd = std::min(quads, pz + kPatchQuads);
        for (int px = 0; px < quads; px += kPatchQuads) {
            const int xEnd = std::min(quads, px + kPatchQuads);
            CachedGridIndices::PatchSpan span;
            span.x0 = px;
            span.z0 = pz;
            span.x1 = xEnd;
            span.z1 = zEnd;
            span.indexOffset = static_cast<std::uint32_t>(entry->indices.size());

            for (int z = pz; z < zEnd; ++z) {
                for (int x = px; x < xEnd; ++x) {
                    const std::uint32_t i00 = static_cast<std::uint32_t>(z * n + x);
                    const std::uint32_t i10 = static_cast<std::uint32_t>(z * n + (x + 1));
                    const std::uint32_t i01 = static_cast<std::uint32_t>((z + 1) * n + x);
                    const std::uint32_t i11 = static_cast<std::uint32_t>((z + 1) * n + (x + 1));

                    entry->indices.push_back(i00);
                    entry->indices.push_back(i01);
                    entry->indices.push_back(i10);

                    entry->indices.push_back(i10);
                    entry->indices.push_back(i01);
                    entry->indices.push_back(i11);
                }
            }
            span.indexCount = static_cast<std::uint32_t>(entry->indices.size()) - span.indexOffset;
            entry->spans.push_back(span);
        }
    }

    auto [insIt, _] = s_cache.emplace(n, std::move(entry));
    return insIt->second;
}

} // namespace

TerrainSystem::~TerrainSystem() {
    CancelAndDrainPhysicsJobs();
}

void TerrainSystem::CancelAndDrainPhysicsJobs() {
    for (auto& [_, job] : m_pendingPhysics) {
        if (job.future.valid()) {
            job.future.wait();
        }
    }
    m_pendingPhysics.clear();
    for (auto& fut : m_retiredPhysicsJobs) {
        if (fut.valid()) {
            fut.wait();
        }
    }
    m_retiredPhysicsJobs.clear();
}

void TerrainSystem::CommitReadyPhysicsJobs(World& world, PhysicsWorld* physics) {
    for (auto rit = m_retiredPhysicsJobs.begin(); rit != m_retiredPhysicsJobs.end(); ) {
        if (!rit->valid() || rit->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            rit = m_retiredPhysicsJobs.erase(rit);
        } else {
            ++rit;
        }
    }
    if (!physics || m_pendingPhysics.empty()) return;
    for (auto it = m_pendingPhysics.begin(); it != m_pendingPhysics.end(); ) {
        if (!it->second.future.valid()) {
            it = m_pendingPhysics.erase(it);
            continue;
        }
        if (it->second.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        std::shared_ptr<void> shape = it->second.future.get();
        const Entity e = it->second.entity;
        Vec3 originOffset = it->second.originOffset;
        it = m_pendingPhysics.erase(it);
        if (world.IsAlive(e) && shape) {
            // 提交时按当前世界原点补偿重新计算变换，防止异步烘焙期间原点漂移错位
            if (world.HasComponent<TransformComponent>(e)) {
                originOffset = Vec3(TransformSystem::ComputeWorldMatrix(world, e)[3]);
            }
            if (physics->SetEntityHeightFieldShape(e, originOffset, shape, 0x0001, 0xFFFF)) {
                if (auto* tc = world.GetComponent<TerrainComponent>(e)) {
                    tc->physicsReady = true;
                }
            }
        }
    }
}

void TerrainSystem::WaitPendingPhysicsJobs(World& world, PhysicsWorld* physics) {
    for (auto& fut : m_retiredPhysicsJobs) {
        if (fut.valid()) fut.wait();
    }
    m_retiredPhysicsJobs.clear();
    while (!m_pendingPhysics.empty()) {
        for (auto it = m_pendingPhysics.begin(); it != m_pendingPhysics.end(); ) {
            if (!it->second.future.valid()) {
                it = m_pendingPhysics.erase(it);
                continue;
            }
            std::shared_ptr<void> shape = it->second.future.get();
            const Entity e = it->second.entity;
            Vec3 originOffset = it->second.originOffset;
            it = m_pendingPhysics.erase(it);
            if (physics && world.IsAlive(e) && shape) {
                if (world.HasComponent<TransformComponent>(e)) {
                    originOffset = Vec3(TransformSystem::ComputeWorldMatrix(world, e)[3]);
                }
                if (physics->SetEntityHeightFieldShape(e, originOffset, shape, 0x0001, 0xFFFF)) {
                    if (auto* tc = world.GetComponent<TerrainComponent>(e)) {
                        tc->physicsReady = true;
                    }
                }
            }
        }
    }
}

void TerrainSystem::Update(World& world, AssetManager& assets, SceneRenderer* renderer, PhysicsWorld* physics) {
    CommitReadyPhysicsJobs(world, physics);
    const auto* pool = world.GetPool<TerrainComponent>();
    if (!pool || pool->Size() == 0) return;

    world.ForEach<TransformComponent, TerrainComponent>([&](Entity e, TransformComponent&, TerrainComponent& tcComp) {
        auto* tc = &tcComp;
        if (!tc->dirty) return;

        // 1. 如指定了磁盘高度图文件则解码 8/16-bit PNG（支持 >512 分辨率双线性重采样）
        if (!tc->heightmapPath.empty() && tc->heights.empty()) {
            int hw = 0, hh = 0;
            std::vector<float> loaded;
            if (ImageIO::LoadHeightmapNormalized(tc->heightmapPath, hw, hh, loaded)) {
                const int target = AlignUpPow2(std::min(2048, std::max(16, std::max(hw, hh))));
                tc->sampleCount = static_cast<std::uint32_t>(target);
                tc->heights.resize(static_cast<std::size_t>(target) * target);
                for (int z = 0; z < target; ++z) {
                    const float v01 = static_cast<float>(z) / static_cast<float>(target - 1);
                    const float fz = v01 * static_cast<float>(std::max(1, hh - 1));
                    const int z0 = std::min(std::max(0, hh - 2), static_cast<int>(std::floor(fz)));
                    const int z1 = std::min(hh - 1, z0 + 1);
                    const float tz = fz - static_cast<float>(z0);
                    for (int x = 0; x < target; ++x) {
                        const float u01 = static_cast<float>(x) / static_cast<float>(target - 1);
                        const float fx = u01 * static_cast<float>(std::max(1, hw - 1));
                        const int x0 = std::min(std::max(0, hw - 2), static_cast<int>(std::floor(fx)));
                        const int x1 = std::min(hw - 1, x0 + 1);
                        const float tx = fx - static_cast<float>(x0);
                        const float h00 = loaded[static_cast<std::size_t>(z0) * hw + x0];
                        const float h10 = loaded[static_cast<std::size_t>(z0) * hw + x1];
                        const float h01 = loaded[static_cast<std::size_t>(z1) * hw + x0];
                        const float h11 = loaded[static_cast<std::size_t>(z1) * hw + x1];
                        const float hx0 = h00 + (h10 - h00) * tx;
                        const float hx1 = h01 + (h11 - h01) * tx;
                        tc->heights[static_cast<std::size_t>(z) * target + x] = hx0 + (hx1 - hx0) * tz;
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

        const auto gridIndices = GetOrBuildGridIndices(n);
        mesh.indices = gridIndices->indices;

        tc->patches.clear();
        tc->patches.reserve(gridIndices->spans.size());
        for (const auto& span : gridIndices->spans) {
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
        std::vector<Vec3> fullNormals(totalSamples);
        for (std::size_t i = 0; i < totalSamples; ++i) {
            fullNormals[i] = mesh.vertices[i].normal;
        }
        assets.RegisterMesh(tc->meshKey, std::move(mesh));
        if (renderer) renderer->InvalidateMesh(tc->meshKey);

        // 2b. 若为多 Tile 地形，额外生成带接缝裙边的 LOD0..LOD3 网格
        if (tc->isTiled) {
            const int lodCount = std::clamp(tc->maxLodLevels, 1, 4);
            tc->lodMeshKeys[0] = tc->meshKey;
            for (int lod = 1; lod < lodCount; ++lod) {
                const int stride = 1 << lod;
                const std::string lodKey = "terrain://" + std::to_string(e.Pack()) + "_lod" + std::to_string(lod);
                tc->lodMeshKeys[static_cast<std::size_t>(lod)] = lodKey;
                MeshData lodMesh = BuildTerrainLodMesh(*tc, lodKey, n, stride, tc->skirtDepth, fullNormals);
                assets.RegisterMesh(lodKey, std::move(lodMesh));
                if (renderer) renderer->InvalidateMesh(lodKey);
            }
            tc->currentLod = 0;
        }

        // 3. 同步至 Jolt HeightFieldShape（支持异步工作线程烘焙或主线程即时同步）
        if (physics) {
            const Mat4 worldMat = TransformSystem::ComputeWorldMatrix(world, e);
            const Vec3 originOffset(worldMat[3]);
            const Vec3 hfScale(stepX, tc->maxHeight, stepZ);
            if (m_asyncPhysics) {
                tc->physicsReady = false;
                std::vector<float> heightsCopy = tc->heights;
                const std::uint32_t sampleCount = tc->sampleCount;
                if (auto existingIt = m_pendingPhysics.find(e.Pack()); existingIt != m_pendingPhysics.end() &&
                    existingIt->second.future.valid()) {
                    m_retiredPhysicsJobs.push_back(std::move(existingIt->second.future));
                }
                PendingHeightFieldJob job;
                job.entity = e;
                job.originOffset = originOffset;
                job.future = JobSystem::Instance().Submit([heights = std::move(heightsCopy), sampleCount, hfScale]() {
                    return PhysicsWorld::BuildHeightFieldShapeOpaque(heights.data(), sampleCount, hfScale);
                });
                m_pendingPhysics[e.Pack()] = std::move(job);
            } else {
                physics->SetEntityHeightField(
                    e, tc->heights.data(), tc->sampleCount, originOffset, hfScale, 0x0001, 0xFFFF
                );
                tc->physicsReady = true;
            }
        }

        tc->dirty = false;
    });
}

void TerrainSystem::UpdateLod(World& world, const Vec3& cameraPos, SceneRenderer* renderer) {
    world.ForEach<TransformComponent, TerrainComponent>([&](Entity e, const TransformComponent& tf, TerrainComponent& tc) {
        if (!tc.isTiled || tc.dirty) return;
        const Vec3 center = Vec3(tf.worldMatrix[3]) + Vec3(tc.sizeX * 0.5f, 0.0f, tc.sizeZ * 0.5f);
        const float dist = glm::distance(Vec2(cameraPos.x, cameraPos.z), Vec2(center.x, center.z));
        const int lodCount = std::clamp(tc.maxLodLevels, 1, 4);
        int chosen = lodCount - 1;
        for (int i = 0; i < lodCount; ++i) {
            if (dist <= tc.lodDistances[static_cast<std::size_t>(i)]) {
                chosen = i;
                break;
            }
        }
        if (chosen != tc.currentLod && !tc.lodMeshKeys[static_cast<std::size_t>(chosen)].empty()) {
            tc.currentLod = chosen;
            tc.meshKey = tc.lodMeshKeys[static_cast<std::size_t>(chosen)];
            if (auto* mr = world.GetComponent<MeshRendererComponent>(e)) {
                mr->meshPath = tc.meshKey;
            }
        }
    });
}

std::vector<Entity> TerrainSystem::CreateTiledTerrain(
    World& world,
    const TiledTerrainConfig& cfg,
    const std::function<float(float worldX, float worldZ)>& heightFn
) {
    std::vector<Entity> tiles;
    const int txCount = std::max(1, cfg.tilesX);
    const int tzCount = std::max(1, cfg.tilesZ);
    const int n = AlignUpPow2(std::max<int>(16, static_cast<int>(cfg.samplesPerTile)));
    const float invN = 1.0f / static_cast<float>(n - 1);
    const float invMaxH = 1.0f / std::max(1e-3f, cfg.maxHeight);

    tiles.reserve(static_cast<std::size_t>(txCount) * tzCount);
    for (int tz = 0; tz < tzCount; ++tz) {
        for (int tx = 0; tx < txCount; ++tx) {
            Entity e = world.CreateEntity("TerrainTile_" + std::to_string(tx) + "_" + std::to_string(tz));
            const Vec3 tileOrigin = cfg.origin + Vec3(static_cast<float>(tx) * cfg.tileSize, 0.0f, static_cast<float>(tz) * cfg.tileSize);
            auto* tf = world.GetComponent<TransformComponent>(e);
            tf->position = tileOrigin;
            tf->InvalidateLocalCache();

            auto& tc = world.AddComponent<TerrainComponent>(e);
            tc.tileX = tx;
            tc.tileZ = tz;
            tc.isTiled = true;
            tc.sizeX = cfg.tileSize;
            tc.sizeZ = cfg.tileSize;
            tc.maxHeight = cfg.maxHeight;
            tc.sampleCount = static_cast<std::uint32_t>(n);
            tc.skirtDepth = cfg.skirtDepth;
            tc.heights.resize(static_cast<std::size_t>(n) * n, 0.0f);
            for (int z = 0; z < n; ++z) {
                const float wz = tileOrigin.z + (static_cast<float>(z) * invN) * cfg.tileSize;
                for (int x = 0; x < n; ++x) {
                    const float wx = tileOrigin.x + (static_cast<float>(x) * invN) * cfg.tileSize;
                    const float h = heightFn ? heightFn(wx, wz) : 0.0f;
                    tc.heights[static_cast<std::size_t>(z) * n + x] = std::clamp((h - tileOrigin.y) * invMaxH, 0.0f, 1.0f);
                }
            }
            tc.dirty = true;
            tiles.push_back(e);
        }
    }
    TransformSystem::UpdateAll(world);
    return tiles;
}

float TerrainSystem::SampleWorldHeight(const World& world, float worldX, float worldZ) {
    float result = 0.0f;
    bool found = false;
    world.ForEach<TransformComponent, TerrainComponent>([&](Entity, const TransformComponent& tf, const TerrainComponent& tc) {
        if (found || tc.heights.empty() || tc.sampleCount < 2) return;
        const Vec3 origin = tf.GetWorldPosition();
        if (worldX >= origin.x - 1e-3f && worldX <= origin.x + tc.sizeX + 1e-3f &&
            worldZ >= origin.z - 1e-3f && worldZ <= origin.z + tc.sizeZ + 1e-3f) {
            result = SampleHeight(tc, origin, worldX, worldZ);
            found = true;
        }
    });
    return result;
}

Vec3 TerrainSystem::SampleWorldNormal(const World& world, float worldX, float worldZ) {
    auto trySampleAt = [&](float wx, float wz, float& outH) -> bool {
        bool hit = false;
        world.ForEach<TransformComponent, TerrainComponent>([&](Entity, const TransformComponent& tf, const TerrainComponent& tc) {
            if (hit || tc.heights.empty() || tc.sampleCount < 2) return;
            const Vec3 origin = tf.GetWorldPosition();
            if (wx >= origin.x - 1e-3f && wx <= origin.x + tc.sizeX + 1e-3f &&
                wz >= origin.z - 1e-3f && wz <= origin.z + tc.sizeZ + 1e-3f) {
                outH = SampleHeight(tc, origin, wx, wz);
                hit = true;
            }
        });
        return hit;
    };

    float hC = 0.0f;
    if (!trySampleAt(worldX, worldZ, hC)) {
        return Vec3(0.0f, 1.0f, 0.0f);
    }
    const float eps = 0.5f;
    float hL = hC, hR = hC, hD = hC, hU = hC;
    (void)trySampleAt(worldX - eps, worldZ, hL);
    (void)trySampleAt(worldX + eps, worldZ, hR);
    (void)trySampleAt(worldX, worldZ - eps, hD);
    (void)trySampleAt(worldX, worldZ + eps, hU);
    return glm::normalize(Vec3(hL - hR, 2.0f * eps, hD - hU));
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
