/**
 * @file WorldStreamer.cpp
 * @brief 开放世界分区流式加载与全局大世界浮点原点偏移实现
 */

#include "vipterra/world/WorldStreamer.h"
#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <future>
#include <mutex>
#include <unordered_set>

namespace vipterra {

namespace {

class DiskCellStateStore final : public ICellStateStore {
public:
    explicit DiskCellStateStore(std::string dir) : m_dir(std::move(dir)) {}

    bool SaveCellState(int cx, int cz, const std::vector<std::uint8_t>& data) override {
        if (m_dir.empty()) return false;
        const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                                  static_cast<std::uint32_t>(cz);
        const std::string path = m_dir + "/cell_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vcell";
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writeCache[key] = data;
        m_pending.erase(
            std::remove_if(m_pending.begin(), m_pending.end(),
                [](const std::future<Result>& f) {
                    return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                }),
            m_pending.end()
        );
        m_pending.push_back(SaveSystem::SaveBinaryAsync(path, 1u, data));
        return true;
    }

    bool LoadCellState(int cx, int cz, std::vector<std::uint8_t>& outData) override {
        if (m_dir.empty()) return false;
        const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                                  static_cast<std::uint32_t>(cz);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (auto it = m_writeCache.find(key); it != m_writeCache.end()) {
                outData = it->second;
                return true;
            }
        }
        const std::string path = m_dir + "/cell_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vcell";
        std::uint32_t ver = 0;
        return SaveSystem::LoadBinary(path, ver, outData).ok;
    }

    void Flush() override {
        std::vector<std::future<Result>> futs;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            futs.swap(m_pending);
        }
        for (auto& f : futs) {
            if (f.valid()) (void)f.get();
        }
    }

private:
    std::string m_dir;
    std::mutex m_mutex;
    std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> m_writeCache;
    std::vector<std::future<Result>> m_pending;
};

Vec3 ComputeCellOrigin(int cx, int cz, float cellSize, const glm::dvec3& originOffset) noexcept {
    return Vec3(
        static_cast<float>(static_cast<double>(cx) * static_cast<double>(cellSize) - originOffset.x),
        static_cast<float>(-originOffset.y),
        static_cast<float>(static_cast<double>(cz) * static_cast<double>(cellSize) - originOffset.z)
    );
}

std::vector<std::uint8_t> SerializeCellEntities(
    const World& world,
    int cx,
    int cz,
    float cellSize,
    const glm::dvec3& originOffset,
    const std::vector<Entity>& rootEntities
) {
    const Vec3 origin = ComputeCellOrigin(cx, cz, cellSize, originOffset);
    std::vector<Entity> all;
    std::function<void(Entity)> collect = [&](Entity e) {
        if (!world.IsAlive(e)) return;
        all.push_back(e);
        for (Entity c : world.GetChildrenRaw(e)) {
            collect(c);
        }
    };
    for (Entity r : rootEntities) collect(r);

    nlohmann::json root;
    root["format"] = "vipterra.cell";
    root["version"] = 1;
    root["cx"] = cx;
    root["cz"] = cz;
    nlohmann::json arr = nlohmann::json::array();
    for (Entity e : all) {
        nlohmann::json ej = SceneSerializer::SerializeEntity(world, e);
        // 根实体存储相对于 cellOrigin 的局部偏移，消除原点平移对持久化坐标的影响
        if (world.GetParent(e).IsNull()) {
            if (const auto* tf = world.GetComponent<TransformComponent>(e)) {
                const Vec3 rel = tf->position - origin;
                ej["components"]["Transform"]["position"] = {rel.x, rel.y, rel.z};
            }
        }
        arr.push_back(std::move(ej));
    }
    root["entities"] = std::move(arr);
    const std::string text = root.dump();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

bool DeserializeCellEntities(
    World& world,
    const std::vector<std::uint8_t>& bytes,
    const Vec3& cellOrigin,
    std::vector<Entity>& outEntities
) {
    try {
        const nlohmann::json root = nlohmann::json::parse(bytes.begin(), bytes.end());
        if (!root.is_object() || !root.contains("entities") || !root["entities"].is_array()) return false;

        std::unordered_map<Uuid, Entity> uuidToEntity;
        std::vector<std::pair<Entity, Uuid>> pendingParents;
        std::vector<Entity> created;

        for (const auto& ej : root["entities"]) {
            const std::string name = ej.value("name", "Entity");
            const std::string uuidStr = ej.value("uuid", "");
            const Uuid forcedUuid = uuidStr.empty() ? Uuid::Generate() : Uuid::FromHexString(uuidStr);
            Entity e = world.CreateEntity(name, forcedUuid);
            uuidToEntity[forcedUuid] = e;
            created.push_back(e);

            if (ej.contains("components") && ej["components"].is_object()) {
                for (const auto& [compName, compVal] : ej["components"].items()) {
                    SceneSerializer::ApplyComponentJson(world, e, compName, compVal);
                }
            }
            const std::string parentUuidStr = ej.value("parentUuid", "");
            if (!parentUuidStr.empty()) {
                const Uuid pUuid = Uuid::FromHexString(parentUuidStr);
                if (pUuid.IsValid()) pendingParents.emplace_back(e, pUuid);
            } else if (auto* tf = world.GetComponent<TransformComponent>(e)) {
                tf->position += cellOrigin;
                tf->InvalidateLocalCache();
            }
        }

        for (const auto& [child, pUuid] : pendingParents) {
            if (auto it = uuidToEntity.find(pUuid); it != uuidToEntity.end()) {
                world.SetParent(child, it->second);
            }
        }
        for (Entity e : created) {
            if (auto* ba = world.GetComponent<BoneAttachmentComponent>(e); ba && ba->targetUuid.IsValid()) {
                if (auto it = uuidToEntity.find(ba->targetUuid); it != uuidToEntity.end()) ba->targetEntity = it->second;
            }
            if (auto* rig = world.GetComponent<CameraRigComponent>(e); rig && rig->targetUuid.IsValid()) {
                if (auto it = uuidToEntity.find(rig->targetUuid); it != uuidToEntity.end()) rig->targetEntity = it->second;
            }
            if (auto* sl = world.GetComponent<SkeletonLinkComponent>(e); sl && sl->animatorUuid.IsValid()) {
                if (auto it = uuidToEntity.find(sl->animatorUuid); it != uuidToEntity.end()) sl->animatorEntity = it->second;
            }
        }
        outEntities.insert(outEntities.end(), created.begin(), created.end());
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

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

void WorldStreamer::BindCellPrefetchAssets(int cx, int cz, std::vector<std::string> gltfPaths, std::vector<std::string> texPaths) {
    m_cellPrefetch[PackCellKey(cx, cz)] = CellPrefetchEntry{std::move(gltfPaths), std::move(texPaths)};
}

void WorldStreamer::CleanupUnloadedCellResources(
    World& world,
    const std::vector<std::string>& candidateMeshes,
    const std::vector<std::string>& candidateTextures
) {
    if ((!m_assets && !m_renderer) || (candidateMeshes.empty() && candidateTextures.empty())) return;

    std::unordered_set<std::string> activeMeshes;
    std::unordered_set<std::string> activeTextures;
    auto recordMaterial = [&](const PbrMaterialData& mat) {
        if (!mat.baseColorTexture.empty()) activeTextures.insert(mat.baseColorTexture);
        if (!mat.normalTexture.empty()) activeTextures.insert(mat.normalTexture);
        if (!mat.metallicRoughnessTexture.empty()) activeTextures.insert(mat.metallicRoughnessTexture);
        if (!mat.occlusionTexture.empty()) activeTextures.insert(mat.occlusionTexture);
        if (!mat.emissiveTexture.empty()) activeTextures.insert(mat.emissiveTexture);
    };
    world.ForEach<MeshRendererComponent>([&](Entity, const MeshRendererComponent& mr) {
        if (!mr.meshPath.empty()) activeMeshes.insert(mr.meshPath);
        recordMaterial(mr.material);
    });
    world.ForEach<InstancedMeshComponent>([&](Entity, const InstancedMeshComponent& ic) {
        if (!ic.meshPath.empty()) activeMeshes.insert(ic.meshPath);
        recordMaterial(ic.material);
    });

    for (const std::string& m : candidateMeshes) {
        if (m.empty() || m.rfind("builtin://", 0) == 0 || activeMeshes.count(m) > 0) continue;
        if (m_renderer) m_renderer->InvalidateMesh(m);
        if (m_assets) m_assets->UnregisterMesh(m);
    }
    for (const std::string& t : candidateTextures) {
        if (t.empty() || t.rfind("ui://", 0) == 0 || t.rfind("voxel://", 0) == 0 || activeTextures.count(t) > 0) continue;
        if (m_renderer) m_renderer->InvalidateTexture(t);
        if (m_assets) m_assets->UnregisterTexture(t);
    }
    if (m_assets && m_assets->GetTotalCpuBytes() > (192ull * 1024ull * 1024ull)) {
        m_assets->EvictUnused(192ull * 1024ull * 1024ull);
    }
}

void WorldStreamer::PrefetchNextQueuedCells() {
    if (!m_assets) return;
    const std::size_t limit = std::min<std::size_t>(m_pendingQueue.size(), m_queueCursor + 2u);
    for (std::size_t i = m_queueCursor; i < limit; ++i) {
        const auto& cell = m_pendingQueue[i];
        auto it = m_cellPrefetch.find(PackCellKey(cell.cx, cell.cz));
        if (it == m_cellPrefetch.end()) continue;
        for (const auto& gp : it->second.gltfPaths) {
            if (!gp.empty()) (void)m_assets->PrefetchGltfAsync(gp);
        }
        for (const auto& tp : it->second.texPaths) {
            if (!tp.empty()) (void)m_assets->PrefetchTextureAsync(tp, true);
        }
    }
}

void WorldStreamer::SetCellCallbacks(CellLoadCallback onLoad, CellUnloadCallback onUnload) {
    m_onLoad = std::move(onLoad);
    m_onUnload = std::move(onUnload);
    if (m_onLoad || m_onUnload) m_enabled = true;
}

void WorldStreamer::SetCellStateStore(std::shared_ptr<ICellStateStore> store) {
    m_cellStore = std::move(store);
}

void WorldStreamer::SetPersistenceDirectory(const std::string& dirPath) {
    m_persistenceDir = dirPath;
    if (dirPath.empty()) {
        m_cellStore.reset();
    } else {
        m_cellStore = std::make_shared<DiskCellStateStore>(dirPath);
    }
}

void WorldStreamer::FlushPersistence(World* world) {
    if (!m_cellStore) return;
    if (world) {
        for (const auto& kv : m_loadedCells) {
            auto bytes = SerializeCellEntities(*world, kv.second.cx, kv.second.cz, m_cellSize, m_originOffset, kv.second.entities);
            m_lastPersistBytes = bytes.size();
            m_cellStore->SaveCellState(kv.second.cx, kv.second.cz, bytes);
        }
    }
    m_cellStore->Flush();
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

        // 1. 卸载超出滞回半径的区块及其托管实体，并回收不再被引用的渲染/资产缓存
        std::vector<std::string> unloadedMeshes;
        std::vector<std::string> unloadedTextures;
        auto collectEntityResources = [&](Entity root) {
            std::function<void(Entity)> walk = [&](Entity cur) {
                if (!world.IsAlive(cur)) return;
                if (const auto* mr = world.GetComponent<MeshRendererComponent>(cur)) {
                    if (!mr->meshPath.empty()) unloadedMeshes.push_back(mr->meshPath);
                    if (!mr->material.baseColorTexture.empty()) unloadedTextures.push_back(mr->material.baseColorTexture);
                    if (!mr->material.normalTexture.empty()) unloadedTextures.push_back(mr->material.normalTexture);
                    if (!mr->material.metallicRoughnessTexture.empty()) unloadedTextures.push_back(mr->material.metallicRoughnessTexture);
                    if (!mr->material.occlusionTexture.empty()) unloadedTextures.push_back(mr->material.occlusionTexture);
                    if (!mr->material.emissiveTexture.empty()) unloadedTextures.push_back(mr->material.emissiveTexture);
                }
                if (const auto* ic = world.GetComponent<InstancedMeshComponent>(cur)) {
                    if (!ic->meshPath.empty()) unloadedMeshes.push_back(ic->meshPath);
                }
                for (Entity child : world.GetChildrenRaw(cur)) walk(child);
            };
            walk(root);
        };

        for (auto it = m_loadedCells.begin(); it != m_loadedCells.end(); ) {
            const int dx = std::abs(it->second.cx - center.x);
            const int dz = std::abs(it->second.cz - center.y);
            bool unload = (dx > m_unloadRadius || dz > m_unloadRadius);
            if (!unload && m_streamShape == StreamShape::Circle) {
                unload = (dx * dx + dz * dz) > (m_unloadRadius * m_unloadRadius);
            }
            if (unload) {
                if (m_cellStore) {
                    auto bytes = SerializeCellEntities(world, it->second.cx, it->second.cz, m_cellSize, m_originOffset, it->second.entities);
                    m_lastPersistBytes = bytes.size();
                    m_cellStore->SaveCellState(it->second.cx, it->second.cz, bytes);
                }
                if (m_onUnload) m_onUnload(it->second.cx, it->second.cz);
                for (Entity e : it->second.entities) {
                    collectEntityResources(e);
                    if (world.IsAlive(e)) world.DestroyEntity(e, true);
                }
                it = m_loadedCells.erase(it);
            } else {
                ++it;
            }
        }
        CleanupUnloadedCellResources(world, unloadedMeshes, unloadedTextures);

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

        const Vec3 cellOrigin = ComputeCellOrigin(cell.cx, cell.cz, m_cellSize, m_originOffset);
        std::vector<std::uint8_t> savedBytes;
        const bool hasSavedState = m_cellStore && m_cellStore->LoadCellState(cell.cx, cell.cz, savedBytes);
        if (hasSavedState) {
            if (DeserializeCellEntities(world, savedBytes, cellOrigin, lc.entities)) {
                spawnedPrefab = true;
            }
        } else {
            if (auto pIt = m_cellPrefabs.find(key); pIt != m_cellPrefabs.end() && !pIt->second.empty()) {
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
        }
        m_loadedCells.emplace(key, std::move(lc));
        ++loadedThisFrame;
    }
    if (spawnedPrefab) {
        TransformSystem::UpdateAll(world);
    }
    PrefetchNextQueuedCells();
}

void WorldStreamer::Clear(World* world) {
    if (world) {
        FlushPersistence(world);
        std::vector<std::string> unloadedMeshes;
        std::vector<std::string> unloadedTextures;
        for (auto& kv : m_loadedCells) {
            if (m_onUnload) m_onUnload(kv.second.cx, kv.second.cz);
            for (Entity e : kv.second.entities) {
                if (const auto* mr = world->GetComponent<MeshRendererComponent>(e)) {
                    if (!mr->meshPath.empty()) unloadedMeshes.push_back(mr->meshPath);
                    if (!mr->material.baseColorTexture.empty()) unloadedTextures.push_back(mr->material.baseColorTexture);
                }
                if (world->IsAlive(e)) world->DestroyEntity(e, true);
            }
        }
        CleanupUnloadedCellResources(*world, unloadedMeshes, unloadedTextures);
    }
    m_loadedCells.clear();
    m_pendingQueue.clear();
    m_queueCursor = 0;
    m_hasLastCenter = false;
    m_queueDirty = true;
}

void WorldStreamer::RegisterOriginListener(IWorldOriginAware* listener) {
    if (!listener) return;
    if (std::find(m_originListeners.begin(), m_originListeners.end(), listener) == m_originListeners.end()) {
        m_originListeners.push_back(listener);
    }
}

void WorldStreamer::UnregisterOriginListener(IWorldOriginAware* listener) {
    m_originListeners.erase(
        std::remove(m_originListeners.begin(), m_originListeners.end(), listener),
        m_originListeners.end()
    );
}

void WorldStreamer::AddOriginShiftCallback(std::function<void(const Vec3&, const glm::dvec3&)> cb) {
    if (cb) m_originCallbacks.push_back(std::move(cb));
}

void WorldStreamer::ShiftWorldOrigin(
    World& world,
    const Vec3& shiftDelta,
    PhysicsWorld* physics,
    const WorldShiftTargets* targets
) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    m_originOffset += glm::dvec3(shiftDelta);

    // 仅平移根实体局部位置；CharacterController 与刚体由 physics->ShiftOrigin 统一原地平移，避免双重偏移与速度丢失
    for (Entity e : world.GetAliveEntities()) {
        if (!world.GetParent(e).IsNull()) continue;
        if (auto* tf = world.GetComponent<TransformComponent>(e)) {
            tf->position -= shiftDelta;
            tf->InvalidateLocalCache();
        }
    }
    world.ForEach<AnimatorComponent>([&](Entity, AnimatorComponent& anim) {
        if (anim.lookAtEnabled) {
            anim.lookAtWorldTarget -= shiftDelta;
        }
    });

    if (targets && targets->voxels) {
        targets->voxels->SetWorldOriginOffsetD(m_originOffset, &world);
    }

    TransformSystem::UpdateAll(world);

    if (physics) {
        physics->ShiftOrigin(shiftDelta);
        physics->SyncBodies(world);
    }
    CameraSystem::ShiftOrigin(world, shiftDelta);
    if (targets) {
        if (targets->ai) targets->ai->ShiftOrigin(world, shiftDelta);
        if (targets->navigation) targets->navigation->ShiftOrigin(world, shiftDelta);
        if (targets->navGrid) targets->navGrid->ShiftOrigin(shiftDelta);
        if (targets->ballistics) targets->ballistics->ShiftOrigin(shiftDelta);
        if (targets->particles) targets->particles->ShiftOrigin(shiftDelta);
        if (targets->renderer) targets->renderer->OnWorldOriginShifted(shiftDelta, m_originOffset);
    }
    for (IWorldOriginAware* listener : m_originListeners) {
        if (listener) listener->OnWorldOriginShifted(shiftDelta, m_originOffset);
    }
    for (const auto& cb : m_originCallbacks) {
        if (cb) cb(shiftDelta, m_originOffset);
    }
}

} // namespace vipterra
