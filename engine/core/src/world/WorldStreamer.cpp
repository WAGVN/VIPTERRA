/**
 * @file WorldStreamer.cpp
 * @brief 开放世界分区流式加载与全局大世界浮点原点偏移实现
 */

#include "vipterra/world/WorldStreamer.h"
#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

std::uint64_t WorldStreamer::PackCellKey(int cx, int cz) noexcept {
    const std::uint64_t ux = static_cast<std::uint32_t>(cx);
    const std::uint64_t uz = static_cast<std::uint32_t>(cz);
    return (ux << 32) | uz;
}

IVec2 WorldStreamer::WorldToCell(const Vec3& pos) const noexcept {
    const double inv = 1.0 / static_cast<double>(std::max(1.0f, m_cellSize));
    const double wx = static_cast<double>(pos.x) + m_originOffset.x;
    const double wz = static_cast<double>(pos.z) + m_originOffset.z;
    return IVec2(static_cast<int>(std::floor(wx * inv)), static_cast<int>(std::floor(wz * inv)));
}

void WorldStreamer::Configure(float cellSize, int loadRadius, int unloadRadius, int maxLoadsPerFrame) {
    m_cellSize = std::max(4.0f, cellSize);
    m_loadRadius = std::max(0, loadRadius);
    m_unloadRadius = std::max(m_loadRadius + 1, unloadRadius);
    m_maxLoadsPerFrame = std::max(1, maxLoadsPerFrame);
    m_queueDirty = true;
    m_enabled = true;
}

void WorldStreamer::SetStreamShape(StreamShape shape) noexcept {
    if (m_streamShape != shape) {
        m_streamShape = shape;
        m_queueDirty = true;
    }
}

void WorldStreamer::BindCellPrefab(int cx, int cz, const std::string& prefabPath) {
    m_cellPrefabs[PackCellKey(cx, cz)] = prefabPath;
    m_enabled = true;
}

void WorldStreamer::SetCellCallbacks(CellLoadCallback onLoad, CellUnloadCallback onUnload) {
    m_onLoad = std::move(onLoad);
    m_onUnload = std::move(onUnload);
    if (m_onLoad || m_onUnload) m_enabled = true;
}

bool WorldStreamer::IsCellLoaded(int cx, int cz) const {
    return m_loadedCells.find(PackCellKey(cx, cz)) != m_loadedCells.end();
}

void WorldStreamer::Update(World& world, const Vec3& viewerPos) {
    if (!m_enabled) return;
    const IVec2 center = WorldToCell(viewerPos);
    const bool centerMoved = !m_hasLastCenter || (center != m_lastCenter);

    // 观察者仍处同一分区且待加载队列已排空时零开销直接返回
    if (!centerMoved && !m_queueDirty && m_queueCursor >= m_pendingQueue.size()) {
        return;
    }

    if (centerMoved || m_queueDirty) {
        m_lastCenter = center;
        m_hasLastCenter = true;

        // 1. 卸载超出滞回半径的区块及其托管实体
        for (auto it = m_loadedCells.begin(); it != m_loadedCells.end(); ) {
            const int dx = std::abs(it->second.cx - center.x);
            const int dz = std::abs(it->second.cz - center.y);
            bool unload = (dx > m_unloadRadius || dz > m_unloadRadius);
            if (!unload && m_streamShape == StreamShape::Circle) {
                unload = (dx * dx + dz * dz) > (m_unloadRadius * m_unloadRadius);
            }
            if (unload) {
                if (m_onUnload) m_onUnload(it->second.cx, it->second.cz);
                for (Entity e : it->second.entities) {
                    if (world.IsAlive(e)) world.DestroyEntity(e, true);
                }
                it = m_loadedCells.erase(it);
            } else {
                ++it;
            }
        }

        // 2. 重建待加载分区队列并按距离排序
        m_pendingQueue.clear();
        m_queueCursor = 0;
        const int rSqLim = m_loadRadius * m_loadRadius;
        for (int dz = -m_loadRadius; dz <= m_loadRadius; ++dz) {
            for (int dx = -m_loadRadius; dx <= m_loadRadius; ++dx) {
                const int dSq = dx * dx + dz * dz;
                if (m_streamShape == StreamShape::Circle && dSq > rSqLim) continue;
                const int cx = center.x + dx;
                const int cz = center.y + dz;
                if (!IsCellLoaded(cx, cz)) {
                    m_pendingQueue.push_back({cx, cz, dSq});
                }
            }
        }
        std::sort(m_pendingQueue.begin(), m_pendingQueue.end(), [](const PendingCell& a, const PendingCell& b) {
            return a.distSq < b.distSq;
        });
        m_queueDirty = false;
    }

    // 3. 按帧预算从队列增量实例化（Prefab 延后至本帧末统一单次 Refresh 矩阵）
    int loadedThisFrame = 0;
    bool spawnedPrefab = false;
    while (m_queueCursor < m_pendingQueue.size() && loadedThisFrame < m_maxLoadsPerFrame) {
        const PendingCell cell = m_pendingQueue[m_queueCursor++];
        if (IsCellLoaded(cell.cx, cell.cz)) continue;

        const std::uint64_t key = PackCellKey(cell.cx, cell.cz);
        LoadedCell lc;
        lc.cx = cell.cx;
        lc.cz = cell.cz;

        if (auto pIt = m_cellPrefabs.find(key); pIt != m_cellPrefabs.end() && !pIt->second.empty()) {
            const Vec3 cellOrigin(
                static_cast<float>(static_cast<double>(cell.cx) * static_cast<double>(m_cellSize) - m_originOffset.x),
                static_cast<float>(-m_originOffset.y),
                static_cast<float>(static_cast<double>(cell.cz) * static_cast<double>(m_cellSize) - m_originOffset.z)
            );
            Entity inst = SceneSerializer::InstantiatePrefab(
                world, pIt->second, cellOrigin, std::nullopt, std::string{}, false
            );
            if (!inst.IsNull()) {
                lc.entities.push_back(inst);
                spawnedPrefab = true;
            }
        }
        if (m_onLoad) {
            m_onLoad(cell.cx, cell.cz, lc.entities);
        }
        m_loadedCells.emplace(key, std::move(lc));
        ++loadedThisFrame;
    }
    if (spawnedPrefab) {
        TransformSystem::UpdateAll(world);
    }
}

void WorldStreamer::Clear(World* world) {
    if (world) {
        for (auto& kv : m_loadedCells) {
            if (m_onUnload) m_onUnload(kv.second.cx, kv.second.cz);
            for (Entity e : kv.second.entities) {
                if (world->IsAlive(e)) world->DestroyEntity(e, true);
            }
        }
    }
    m_loadedCells.clear();
    m_pendingQueue.clear();
    m_queueCursor = 0;
    m_hasLastCenter = false;
    m_queueDirty = true;
}

void WorldStreamer::ShiftWorldOrigin(
    World& world,
    const Vec3& shiftDelta,
    PhysicsWorld* physics,
    const WorldShiftTargets* targets
) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    m_originOffset += glm::dvec3(shiftDelta);

    for (Entity e : world.GetAliveEntities()) {
        if (!world.GetParent(e).IsNull()) continue;
        if (auto* tf = world.GetComponent<TransformComponent>(e)) {
            tf->position -= shiftDelta;
            tf->dirty = true;
            if (physics) {
                if (world.HasComponent<CharacterControllerComponent>(e)) {
                    physics->TeleportCharacter(world, e, tf->position);
                } else if (world.HasComponent<RigidBodyComponent>(e)) {
                    physics->InvalidateBody(e);
                }
            }
        }
    }
    TransformSystem::UpdateAll(world);

    if (physics) {
        physics->ShiftOrigin(shiftDelta);
        physics->SyncBodies(world);
    }
    CameraSystem::ShiftOrigin(world, shiftDelta);
    if (targets) {
        if (targets->voxels) {
            targets->voxels->SetWorldOriginOffset(
                Vec3(static_cast<float>(m_originOffset.x), static_cast<float>(m_originOffset.y), static_cast<float>(m_originOffset.z)),
                &world
            );
        }
        if (targets->ai) targets->ai->ShiftOrigin(world, shiftDelta);
        if (targets->navigation) targets->navigation->ShiftOrigin(world, shiftDelta);
        if (targets->ballistics) targets->ballistics->ShiftOrigin(shiftDelta);
        if (targets->particles) targets->particles->ShiftOrigin(shiftDelta);
    }
}

} // namespace vipterra
