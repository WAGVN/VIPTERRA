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
#include "vipterra/core/JobSystem.h"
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
#include <chrono>
#include <cmath>
#include <future>
#include <mutex>
#include <unordered_set>

namespace vipterra {

namespace {

class DiskCellStateStore final : public ICellStateStore {
public:
    explicit DiskCellStateStore(std::string dir) : m_dir(std::move(dir)) {}
    ~DiskCellStateStore() override { Flush(); }

    bool SaveCellState(int cx, int cz, const std::vector<std::uint8_t>& data) override {
        if (m_dir.empty()) return false;
        const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                                  static_cast<std::uint32_t>(cz);
        const std::string path = m_dir + "/cell_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vcell";
        std::shared_ptr<StoreState> state = m_state;
        std::uint64_t seq = 0;
        std::shared_ptr<std::mutex> keyMutex;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            seq = state->nextSeq++;
            state->writeCache[key] = CachedWrite{data, seq};
            auto& mtxPtr = state->keyWriteMutexes[key];
            if (!mtxPtr) mtxPtr = std::make_shared<std::mutex>();
            keyMutex = mtxPtr;
            m_pending.erase(
                std::remove_if(m_pending.begin(), m_pending.end(),
                    [](const std::future<Result>& f) {
                        return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                    }),
                m_pending.end()
            );
        }
        std::future<Result> fut = JobSystem::Instance().Submit(
            [state, keyMutex, key, seq, path, bytes = data]() -> Result {
                std::lock_guard<std::mutex> ioLock(*keyMutex);
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    auto it = state->writeCache.find(key);
                    if (it != state->writeCache.end() && it->second.seq > seq) {
                        // 已有更新序号等待或已落盘，跳过过期版本覆盖新数据
                        return Result::Ok();
                    }
                }
                Result res = SaveSystem::SaveBinary(path, 1u, bytes);
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    auto it = state->writeCache.find(key);
                    if (it != state->writeCache.end() && it->second.seq == seq) {
                        state->writeCache.erase(it);
                    }
                }
                return res;
            },
            JobPriority::Low
        );
        if (fut.valid()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            m_pending.push_back(std::move(fut));
        }
        return true;
    }

    bool LoadCellState(int cx, int cz, std::vector<std::uint8_t>& outData) override {
        if (m_dir.empty()) return false;
        const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
                                  static_cast<std::uint32_t>(cz);
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            if (auto it = m_state->writeCache.find(key); it != m_state->writeCache.end()) {
                outData = it->second.data;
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
            std::lock_guard<std::mutex> lock(m_state->mutex);
            futs.swap(m_pending);
        }
        for (auto& f : futs) {
            if (f.valid()) (void)f.get();
        }
    }

private:
    struct CachedWrite {
        std::vector<std::uint8_t> data;
        std::uint64_t seq = 0;
    };
    struct StoreState {
        std::mutex mutex;
        std::unordered_map<std::uint64_t, CachedWrite> writeCache;
        std::unordered_map<std::uint64_t, std::shared_ptr<std::mutex>> keyWriteMutexes;
        std::uint64_t nextSeq = 1;
    };

    std::string m_dir;
    std::shared_ptr<StoreState> m_state = std::make_shared<StoreState>();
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
    std::unordered_set<std::uint64_t> seen;
    std::function<void(Entity)> collect = [&](Entity e) {
        if (!world.IsAlive(e) || !seen.insert(e.Pack()).second) return;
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
        for (Entity e : created) {
            if (world.GetParent(e).IsNull()) {
                outEntities.push_back(e);
            }
        }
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
    const double cell = static_cast<double>(std::max(1.0f, m_cellSize));
    const double wx = static_cast<double>(pos.x) + m_originOffset.x;
    const double wz = static_cast<double>(pos.z) + m_originOffset.z;
    return IVec2(static_cast<int>(std::floor(wx / cell)), static_cast<int>(std::floor(wz / cell)));
}

void WorldStreamer::Configure(float cellSize, int loadRadius, int unloadRadius, int maxLoadsPerFrame) {
    m_cellSize = std::max(4.0f, cellSize);
    m_loadRadius = std::max(0, loadRadius);
    m_unloadRadius = std::max(m_loadRadius + 1, unloadRadius);
    m_maxLoadsPerFrame = std::max(1, maxLoadsPerFrame);
    m_budget.maxCellsPerFrame = m_maxLoadsPerFrame;
    m_queueDirty = true;
    m_enabled = true;
}

void WorldStreamer::SetStreamBudget(const StreamBudget& budget) noexcept {
    m_budget = budget;
    m_budget.maxTimeMs = std::max(0.1f, m_budget.maxTimeMs);
    m_budget.maxBytes = std::max<std::size_t>(1024u, m_budget.maxBytes);
    m_budget.maxEntities = std::max<std::uint32_t>(1u, m_budget.maxEntities);
    m_budget.maxCellsPerFrame = std::max(1, m_budget.maxCellsPerFrame);
    m_maxLoadsPerFrame = m_budget.maxCellsPerFrame;
    m_asyncLoading = true;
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
    m_queueDirty = true;
}

void WorldStreamer::BindCellHlod(
    int cx,
    int cz,
    const std::string& lod1MeshPath,
    const std::string& lod2MeshPath,
    float lod1RadiusCells,
    float lod2RadiusCells
) {
    const std::uint64_t key = PackCellKey(cx, cz);
    CellHlodBinding b;
    b.cx = cx;
    b.cz = cz;
    b.lod1MeshPath = lod1MeshPath;
    b.lod2MeshPath = lod2MeshPath;
    b.lod1RadiusCells = std::max(static_cast<float>(m_loadRadius), lod1RadiusCells);
    b.lod2RadiusCells = std::max(b.lod1RadiusCells, lod2RadiusCells);
    m_hlodBindings[key] = std::move(b);
    m_enabled = true;
    m_queueDirty = true;
}

void WorldStreamer::BindCellDataLayer(int cx, int cz, const std::string& layerName) {
    const std::uint64_t key = PackCellKey(cx, cz);
    if (layerName.empty()) {
        m_cellDataLayers.erase(key);
    } else {
        m_cellDataLayers[key] = layerName;
    }
    m_queueDirty = true;
}

void WorldStreamer::SetDataLayerEnabled(const std::string& layerName, bool enabled) {
    if (layerName.empty()) return;
    if (enabled) {
        if (m_disabledDataLayers.erase(layerName) > 0) {
            m_queueDirty = true;
        }
    } else {
        if (m_disabledDataLayers.insert(layerName).second) {
            m_queueDirty = true;
        }
    }
}

bool WorldStreamer::IsDataLayerEnabled(const std::string& layerName) const {
    if (layerName.empty()) return true;
    return m_disabledDataLayers.find(layerName) == m_disabledDataLayers.end();
}

bool WorldStreamer::IsCellAllowedByDataLayer(std::uint64_t key) const {
    auto it = m_cellDataLayers.find(key);
    if (it == m_cellDataLayers.end()) return true;
    return IsDataLayerEnabled(it->second);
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

void WorldStreamer::DestroyHlodProxy(World& world, std::uint64_t key) {
    auto it = m_hlodProxies.find(key);
    if (it == m_hlodProxies.end()) return;
    if (world.IsAlive(it->second.entity)) {
        world.DestroyEntity(it->second.entity, true);
    }
    m_hlodProxies.erase(it);
}

void WorldStreamer::UpdateHlodProxies(World& world, const IVec2& center) {
    if (m_hlodBindings.empty()) return;

    for (const auto& [key, binding] : m_hlodBindings) {
        if (IsCellLoaded(binding.cx, binding.cz) || !IsCellAllowedByDataLayer(key)) {
            DestroyHlodProxy(world, key);
            continue;
        }
        const float dx = static_cast<float>(std::abs(binding.cx - center.x));
        const float dz = static_cast<float>(std::abs(binding.cz - center.y));
        const float distCells = (m_streamShape == StreamShape::Circle)
            ? std::sqrt(dx * dx + dz * dz)
            : std::max(dx, dz);

        int desiredLevel = 0;
        std::string desiredMesh;
        if (distCells <= binding.lod1RadiusCells && !binding.lod1MeshPath.empty()) {
            desiredLevel = 1;
            desiredMesh = binding.lod1MeshPath;
        } else if (distCells <= binding.lod2RadiusCells && !binding.lod2MeshPath.empty()) {
            desiredLevel = 2;
            desiredMesh = binding.lod2MeshPath;
        }

        if (desiredLevel == 0) {
            DestroyHlodProxy(world, key);
            continue;
        }

        auto pIt = m_hlodProxies.find(key);
        if (pIt != m_hlodProxies.end()) {
            if (pIt->second.level == desiredLevel && world.IsAlive(pIt->second.entity)) {
                continue;
            }
            DestroyHlodProxy(world, key);
        }

        const std::string proxyName = "HLOD_L" + std::to_string(desiredLevel) + "_" +
                                      std::to_string(binding.cx) + "_" + std::to_string(binding.cz);
        Entity proxy = world.CreateEntity(proxyName);
        if (auto* tag = world.GetComponent<TagComponent>(proxy)) {
            tag->tag = (desiredLevel == 1) ? "HLOD_L1" : "HLOD_L2";
        }
        const Vec3 origin = ComputeCellOrigin(binding.cx, binding.cz, m_cellSize, m_originOffset);
        if (auto* tf = world.GetComponent<TransformComponent>(proxy)) {
            tf->position = origin + Vec3(m_cellSize * 0.5f, 0.0f, m_cellSize * 0.5f);
            tf->InvalidateLocalCache();
        }
        auto& mr = world.AddComponent<MeshRendererComponent>(proxy);
        mr.meshPath = desiredMesh;
        mr.castShadows = false;
        TransformSystem::UpdateSubtree(world, proxy);
        m_hlodProxies[key] = HlodProxyState{proxy, desiredLevel};
    }
}

void WorldStreamer::FlushAsyncLoads(World& world) {
    while (!m_asyncLoads.empty()) {
        for (auto it = m_asyncLoads.begin(); it != m_asyncLoads.end(); ) {
            if (!it->second.future.valid()) {
                it = m_asyncLoads.erase(it);
                continue;
            }
            const PreparedCellPayload payload = it->second.future.get();
            const std::uint64_t key = it->first;
            const bool cancelled = it->second.cancelled && it->second.cancelled->load(std::memory_order_acquire);
            it = m_asyncLoads.erase(it);
            if (cancelled || IsCellLoaded(payload.cx, payload.cz) || !IsCellAllowedByDataLayer(key)) {
                continue;
            }
            DestroyHlodProxy(world, key);
            LoadedCell lc;
            lc.cx = payload.cx;
            lc.cz = payload.cz;
            const Vec3 cellOrigin = ComputeCellOrigin(payload.cx, payload.cz, m_cellSize, m_originOffset);
            bool restored = false;
            if (payload.hasSavedState) {
                restored = DeserializeCellEntities(world, payload.savedBytes, cellOrigin, lc.entities);
            }
            if (!restored) {
                if (payload.hasPrefab || m_cellPrefabs.find(key) != m_cellPrefabs.end()) {
                    const std::string prefab = payload.hasPrefab ? payload.prefabPath : m_cellPrefabs.at(key);
                    if (!prefab.empty()) {
                        Entity inst = SceneSerializer::InstantiatePrefab(
                            world, prefab, cellOrigin, std::nullopt, std::string{}, false
                        );
                        if (!inst.IsNull()) lc.entities.push_back(inst);
                    }
                }
                if (m_onLoad) {
                    m_onLoad(payload.cx, payload.cz, lc.entities);
                }
            }
            m_loadedCells.emplace(key, std::move(lc));
        }
    }
    TransformSystem::UpdateAll(world);
}

void WorldStreamer::Update(World& world, const Vec3& viewerPos) {
    if (!m_enabled) return;
    m_cancelledAsyncLoads.erase(
        std::remove_if(m_cancelledAsyncLoads.begin(), m_cancelledAsyncLoads.end(),
            [](const std::future<PreparedCellPayload>& f) {
                return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            }),
        m_cancelledAsyncLoads.end()
    );
    const IVec2 center = WorldToCell(viewerPos);
    const bool centerMoved = !m_hasLastCenter || (center != m_lastCenter);

    // 观察者仍处同一分区且无待处理异步/同步任务时零开销直接返回
    if (!centerMoved && !m_queueDirty && m_queueCursor >= m_pendingQueue.size() && m_asyncLoads.empty()) {
        return;
    }

    if (centerMoved || m_queueDirty) {
        m_lastCenter = center;
        m_hasLastCenter = true;

        // 1. 卸载超出滞回半径或 DataLayer 已禁用的区块及其托管实体，并取消在途异步加载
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

        auto isBeyondUnload = [&](int cx, int cz) -> bool {
            const int dx = std::abs(cx - center.x);
            const int dz = std::abs(cz - center.y);
            if (dx > m_unloadRadius || dz > m_unloadRadius) return true;
            if (m_streamShape == StreamShape::Circle) {
                return (dx * dx + dz * dz) > (m_unloadRadius * m_unloadRadius);
            }
            return false;
        };

        for (auto it = m_asyncLoads.begin(); it != m_asyncLoads.end(); ) {
            if (isBeyondUnload(it->second.cx, it->second.cz) || !IsCellAllowedByDataLayer(it->first)) {
                if (it->second.cancelled) it->second.cancelled->store(true, std::memory_order_release);
                if (it->second.future.valid()) {
                    m_cancelledAsyncLoads.push_back(std::move(it->second.future));
                }
                it = m_asyncLoads.erase(it);
            } else {
                ++it;
            }
        }

        for (auto it = m_loadedCells.begin(); it != m_loadedCells.end(); ) {
            const bool unload = isBeyondUnload(it->second.cx, it->second.cz) || !IsCellAllowedByDataLayer(it->first);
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

        // 2. 重建待加载分区队列并按距离排序（跳过已禁用 DataLayer 与已在加载中的分区）
        m_pendingQueue.clear();
        m_queueCursor = 0;
        const int rSqLim = m_loadRadius * m_loadRadius;
        for (int dz = -m_loadRadius; dz <= m_loadRadius; ++dz) {
            for (int dx = -m_loadRadius; dx <= m_loadRadius; ++dx) {
                const int dSq = dx * dx + dz * dz;
                if (m_streamShape == StreamShape::Circle && dSq > rSqLim) continue;
                const int cx = center.x + dx;
                const int cz = center.y + dz;
                const std::uint64_t key = PackCellKey(cx, cz);
                if (!IsCellLoaded(cx, cz) && m_asyncLoads.find(key) == m_asyncLoads.end() && IsCellAllowedByDataLayer(key)) {
                    m_pendingQueue.push_back({cx, cz, dSq});
                }
            }
        }
        std::sort(m_pendingQueue.begin(), m_pendingQueue.end(), [](const PendingCell& a, const PendingCell& b) {
            return a.distSq < b.distSq;
        });
        m_queueDirty = false;
    }

    // 3. 派发在途异步 IO/持久化读取任务（按距离优先），同时受 StreamBudget 约束提交已完成任务
    const auto frameStart = std::chrono::steady_clock::now();
    int loadedThisFrame = 0;
    std::size_t bytesThisFrame = 0;
    std::uint32_t entitiesThisFrame = 0;
    bool spawnedPrefab = false;

    auto budgetRemaining = [&]() -> bool {
        if (loadedThisFrame == 0) return true; // 至少保证单帧最小推进
        if (loadedThisFrame >= m_budget.maxCellsPerFrame) return false;
        const float elapsedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - frameStart).count();
        if (elapsedMs >= m_budget.maxTimeMs) return false;
        if (bytesThisFrame >= m_budget.maxBytes) return false;
        if (entitiesThisFrame >= m_budget.maxEntities) return false;
        return true;
    };

    // 限制同时在途异步任务数，避免一次排空整个队列导致后续预取无法工作及并发 IO 过载
    const std::size_t maxAsyncInFlight = static_cast<std::size_t>(std::max(4, m_budget.maxCellsPerFrame * 2));
    while (m_queueCursor < m_pendingQueue.size()) {
        const PendingCell cell = m_pendingQueue[m_queueCursor];
        const std::uint64_t key = PackCellKey(cell.cx, cell.cz);
        if (IsCellLoaded(cell.cx, cell.cz) || m_asyncLoads.find(key) != m_asyncLoads.end() || !IsCellAllowedByDataLayer(key)) {
            ++m_queueCursor;
            continue;
        }
        auto pIt = m_cellPrefabs.find(key);
        const std::string prefabPath = (pIt != m_cellPrefabs.end()) ? pIt->second : std::string{};
        const bool needsAsyncIo = m_asyncLoading && ((m_cellStore != nullptr) || !prefabPath.empty());
        if (needsAsyncIo) {
            if (m_asyncLoads.size() >= maxAsyncInFlight) break;
            ++m_queueCursor;
            auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
            std::shared_ptr<ICellStateStore> store = m_cellStore;
            AsyncCellLoad task;
            task.cx = cell.cx;
            task.cz = cell.cz;
            task.distSq = cell.distSq;
            task.cancelled = cancelFlag;
            task.future = JobSystem::Instance().Submit([cx = cell.cx, cz = cell.cz, store, prefabPath, cancelFlag]() -> PreparedCellPayload {
                PreparedCellPayload payload;
                payload.cx = cx;
                payload.cz = cz;
                if (cancelFlag->load(std::memory_order_acquire)) return payload;
                if (store && store->LoadCellState(cx, cz, payload.savedBytes)) {
                    payload.hasSavedState = true;
                    payload.estimatedBytes = payload.savedBytes.size();
                    payload.estimatedEntities = 1u;
                } else if (!prefabPath.empty()) {
                    payload.prefabPath = prefabPath;
                    payload.hasPrefab = true;
                    (void)SceneSerializer::PrewarmPrefabCache(prefabPath, &payload.estimatedBytes, &payload.estimatedEntities);
                }
                return payload;
            });
            m_asyncLoads.emplace(key, std::move(task));
        } else {
            if (!budgetRemaining()) break;
            ++m_queueCursor;
            DestroyHlodProxy(world, key);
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
                bytesThisFrame += savedBytes.size();
            } else {
                if (!prefabPath.empty()) {
                    Entity inst = SceneSerializer::InstantiatePrefab(
                        world, prefabPath, cellOrigin, std::nullopt, std::string{}, false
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
            entitiesThisFrame += static_cast<std::uint32_t>(std::max<std::size_t>(1u, lc.entities.size()));
            m_loadedCells.emplace(key, std::move(lc));
            ++loadedThisFrame;
        }
    }

    // 主线程收集并提交已就绪的异步加载结果（严格遵守 StreamBudget）
    std::vector<std::uint64_t> readyKeys;
    for (const auto& [key, asyncTask] : m_asyncLoads) {
        if (asyncTask.future.valid() &&
            asyncTask.future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            readyKeys.push_back(key);
        }
    }
    std::sort(readyKeys.begin(), readyKeys.end(), [&](std::uint64_t a, std::uint64_t b) {
        return m_asyncLoads[a].distSq < m_asyncLoads[b].distSq;
    });

    for (std::uint64_t key : readyKeys) {
        if (!budgetRemaining()) break;
        auto it = m_asyncLoads.find(key);
        if (it == m_asyncLoads.end()) continue;
        PreparedCellPayload payload = it->second.future.get();
        const bool cancelled = it->second.cancelled && it->second.cancelled->load(std::memory_order_acquire);
        m_asyncLoads.erase(it);
        if (cancelled || IsCellLoaded(payload.cx, payload.cz) || !IsCellAllowedByDataLayer(key)) continue;

        DestroyHlodProxy(world, key);
        LoadedCell lc;
        lc.cx = payload.cx;
        lc.cz = payload.cz;
        const Vec3 cellOrigin = ComputeCellOrigin(payload.cx, payload.cz, m_cellSize, m_originOffset);
        bool restored = false;
        if (payload.hasSavedState) {
            if (DeserializeCellEntities(world, payload.savedBytes, cellOrigin, lc.entities)) {
                spawnedPrefab = true;
                restored = true;
            }
        }
        if (!restored) {
            std::string prefab = payload.hasPrefab ? payload.prefabPath : std::string{};
            if (prefab.empty()) {
                if (auto pfIt = m_cellPrefabs.find(key); pfIt != m_cellPrefabs.end()) {
                    prefab = pfIt->second;
                }
            }
            if (!prefab.empty()) {
                Entity inst = SceneSerializer::InstantiatePrefab(
                    world, prefab, cellOrigin, std::nullopt, std::string{}, false
                );
                if (!inst.IsNull()) {
                    lc.entities.push_back(inst);
                    spawnedPrefab = true;
                }
            }
            if (m_onLoad) {
                m_onLoad(payload.cx, payload.cz, lc.entities);
            }
        }
        bytesThisFrame += payload.estimatedBytes;
        const std::uint32_t actualCount = static_cast<std::uint32_t>(std::max<std::size_t>(1u, lc.entities.size()));
        entitiesThisFrame += std::max(payload.estimatedEntities, actualCount);
        m_loadedCells.emplace(key, std::move(lc));
        ++loadedThisFrame;
    }

    UpdateHlodProxies(world, center);
    if (spawnedPrefab) {
        TransformSystem::UpdateAll(world);
    }
    PrefetchNextQueuedCells();
}

void WorldStreamer::Clear(World* world) {
    for (auto& [key, asyncTask] : m_asyncLoads) {
        if (asyncTask.cancelled) asyncTask.cancelled->store(true, std::memory_order_release);
    }
    for (auto& [key, asyncTask] : m_asyncLoads) {
        if (asyncTask.future.valid()) asyncTask.future.wait();
    }
    m_asyncLoads.clear();
    for (auto& f : m_cancelledAsyncLoads) {
        if (f.valid()) f.wait();
    }
    m_cancelledAsyncLoads.clear();

    if (world) {
        FlushPersistence(world);
        std::vector<std::string> unloadedMeshes;
        std::vector<std::string> unloadedTextures;
        auto collectTree = [&](Entity root) {
            std::function<void(Entity)> walk = [&](Entity cur) {
                if (!world->IsAlive(cur)) return;
                if (const auto* mr = world->GetComponent<MeshRendererComponent>(cur)) {
                    if (!mr->meshPath.empty()) unloadedMeshes.push_back(mr->meshPath);
                    if (!mr->material.baseColorTexture.empty()) unloadedTextures.push_back(mr->material.baseColorTexture);
                    if (!mr->material.normalTexture.empty()) unloadedTextures.push_back(mr->material.normalTexture);
                    if (!mr->material.metallicRoughnessTexture.empty()) unloadedTextures.push_back(mr->material.metallicRoughnessTexture);
                    if (!mr->material.occlusionTexture.empty()) unloadedTextures.push_back(mr->material.occlusionTexture);
                    if (!mr->material.emissiveTexture.empty()) unloadedTextures.push_back(mr->material.emissiveTexture);
                }
                if (const auto* ic = world->GetComponent<InstancedMeshComponent>(cur)) {
                    if (!ic->meshPath.empty()) unloadedMeshes.push_back(ic->meshPath);
                }
                for (Entity child : world->GetChildrenRaw(cur)) walk(child);
            };
            walk(root);
        };
        for (auto& kv : m_loadedCells) {
            if (m_onUnload) m_onUnload(kv.second.cx, kv.second.cz);
            for (Entity e : kv.second.entities) {
                collectTree(e);
                if (world->IsAlive(e)) world->DestroyEntity(e, true);
            }
        }
        for (auto& kv : m_hlodProxies) {
            collectTree(kv.second.entity);
            if (world->IsAlive(kv.second.entity)) world->DestroyEntity(kv.second.entity, true);
        }
        CleanupUnloadedCellResources(*world, unloadedMeshes, unloadedTextures);
    }
    m_hlodProxies.clear();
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
