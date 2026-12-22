/**
 * @file WorldStreamer.cpp
 * @brief 开放世界分区流式加载与大世界浮点原点偏移实现
 */

#include "vipterra/world/WorldStreamer.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"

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
    m_enabled = true;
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

    // 1. 卸载超出滞回半径的区块及其托管实体
    for (auto it = m_loadedCells.begin(); it != m_loadedCells.end(); ) {
        const int dx = std::abs(it->second.cx - center.x);
        const int dz = std::abs(it->second.cz - center.y);
        if (dx > m_unloadRadius || dz > m_unloadRadius) {
            if (m_onUnload) m_onUnload(it->second.cx, it->second.cz);
            for (Entity e : it->second.entities) {
                if (world.IsAlive(e)) world.DestroyEntity(e, true);
            }
            it = m_loadedCells.erase(it);
        } else {
            ++it;
        }
    }

    // 2. 按每帧加载预算由近及远流式加载缺失区块
    struct PendingCell {
        int cx = 0;
        int cz = 0;
        int distSq = 0;
    };
    std::vector<PendingCell> pending;
    for (int dz = -m_loadRadius; dz <= m_loadRadius; ++dz) {
        for (int dx = -m_loadRadius; dx <= m_loadRadius; ++dx) {
            const int cx = center.x + dx;
            const int cz = center.y + dz;
            if (!IsCellLoaded(cx, cz)) {
                pending.push_back({cx, cz, dx * dx + dz * dz});
            }
        }
    }
    std::sort(pending.begin(), pending.end(), [](const PendingCell& a, const PendingCell& b) {
        return a.distSq < b.distSq;
    });

    int loadedThisFrame = 0;
    for (const auto& cell : pending) {
        if (loadedThisFrame >= m_maxLoadsPerFrame) break;
        const std::uint64_t key = PackCellKey(cell.cx, cell.cz);
        LoadedCell lc;
        lc.cx = cell.cx;
        lc.cz = cell.cz;

        if (auto pIt = m_cellPrefabs.find(key); pIt != m_cellPrefabs.end() && !pIt->second.empty()) {
            const Vec3 cellOrigin(
                static_cast<float>(cell.cx) * m_cellSize - static_cast<float>(m_originOffset.x),
                -static_cast<float>(m_originOffset.y),
                static_cast<float>(cell.cz) * m_cellSize - static_cast<float>(m_originOffset.z)
            );
            Entity inst = SceneSerializer::InstantiatePrefab(world, pIt->second, cellOrigin);
            if (!inst.IsNull()) lc.entities.push_back(inst);
        }
        if (m_onLoad) {
            m_onLoad(cell.cx, cell.cz, lc.entities);
        }
        m_loadedCells.emplace(key, std::move(lc));
        ++loadedThisFrame;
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
}

void WorldStreamer::ShiftWorldOrigin(World& world, const Vec3& shiftDelta, PhysicsWorld* physics) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    m_originOffset += glm::dvec3(shiftDelta);

    for (Entity e : world.GetAliveEntities()) {
        if (!world.GetParent(e).IsNull()) continue; // 子节点随父节点自动平移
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
        physics->SyncBodies(world);
    }
}

} // namespace vipterra
