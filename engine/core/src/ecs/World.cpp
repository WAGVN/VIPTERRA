/**
 * @file World.cpp
 * @brief ECS 世界容器实现
 */

#include "vipterra/ecs/World.h"

#include <algorithm>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace vipterra {

namespace {
const std::vector<Entity> kEmptyChildren;

std::size_t CountTrailingZeroBits64(std::uint64_t mask) noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    unsigned long bitIndex = 0;
    _BitScanForward64(&bitIndex, mask);
    return static_cast<std::size_t>(bitIndex);
#elif defined(__GNUC__) || defined(__clang__)
    return static_cast<std::size_t>(__builtin_ctzll(mask));
#else
    std::size_t idx = 0;
    while ((mask & 1ULL) == 0ULL) {
        mask >>= 1;
        ++idx;
    }
    return idx;
#endif
}
} // namespace

World::World() {
    m_slots.reserve(256);
    m_aliveEntities.reserve(256);
}

Entity World::CreateEntity(const std::string& name, Uuid forcedUuid) {
    std::uint32_t idx = Entity::kInvalidIndex;
    std::uint32_t gen = 1;

    const std::uint32_t alivePos = static_cast<std::uint32_t>(m_aliveEntities.size());
    if (!m_freeIndices.empty()) {
        idx = m_freeIndices.back();
        m_freeIndices.pop_back();
        auto& slot = m_slots[idx];
        gen = slot.generation;
        slot.alivePos = alivePos;
        slot.componentMask = 0;
        slot.alive = true;
    } else {
        idx = static_cast<std::uint32_t>(m_slots.size());
        m_slots.push_back(SlotRecord{1, alivePos, 0, true});
        gen = 1;
    }

    Entity e{idx, gen};
    m_aliveEntities.push_back(e);

    // 所有实体默认拥有 Tag、Transform 与 Hierarchy 组件，确保编辑器与场景树一致
    TagComponent tag;
    tag.name = name;
    tag.uuid = forcedUuid.IsValid() ? forcedUuid : Uuid::Generate();
    AddComponent<TagComponent>(e, std::move(tag));
    AddComponent<TransformComponent>(e);
    AddComponent<HierarchyComponent>(e);

    return e;
}

void World::DestroyEntity(Entity entity, bool recursive) {
    if (!IsAlive(entity)) return;

    // 1. 先断开与父节点的关联并处理子节点
    if (auto* hier = GetComponent<HierarchyComponent>(entity)) {
        const Entity parent = hier->parent;
        if (IsAlive(parent)) {
            if (auto* parentHier = GetComponent<HierarchyComponent>(parent)) {
                auto& ch = parentHier->children;
                ch.erase(std::remove(ch.begin(), ch.end(), entity), ch.end());
            }
        }

        if (!hier->children.empty()) {
            const std::vector<Entity> childrenCopy = hier->children;
            hier->children.clear();
            hier->parent = Entity::Null();

            if (recursive) {
                for (Entity child : childrenCopy) {
                    DestroyEntity(child, true);
                }
            } else {
                for (Entity child : childrenCopy) {
                    if (auto* childHier = GetComponent<HierarchyComponent>(child)) {
                        childHier->parent = Entity::Null();
                    }
                    if (auto* childTf = GetComponent<TransformComponent>(child)) {
                        childTf->InvalidateLocalCache();
                    }
                }
            }
        } else {
            hier->parent = Entity::Null();
        }
    }

    if (!IsAlive(entity)) return;

    // 2. 维护 UUID 快速索引
    if (const auto* tag = GetComponent<TagComponent>(entity)) {
        if (tag->uuid.IsValid()) {
            auto it = m_uuidIndex.find(tag->uuid);
            if (it != m_uuidIndex.end() && it->second == entity) {
                m_uuidIndex.erase(it);
            }
        }
    }

    // 3. 按 componentMask 置位仅从该实体实际拥有的组件池移除
    std::uint64_t mask = m_slots[entity.index].componentMask;
    while (mask != 0) {
        const std::size_t typeId = CountTrailingZeroBits64(mask);
        if (typeId < m_pools.size() && m_pools[typeId]) {
            m_pools[typeId]->Remove(entity);
        }
        mask &= (mask - 1);
    }
    for (auto& kv : m_overflowPools) {
        if (kv.second) {
            kv.second->Remove(entity);
        }
    }

    // 4. O(1) Swap-and-Pop 移除存活实体数组并回收槽位
    auto& slot = m_slots[entity.index];
    const std::uint32_t removePos = slot.alivePos;
    const std::uint32_t lastPos = static_cast<std::uint32_t>(m_aliveEntities.size() - 1);
    if (removePos < m_aliveEntities.size() && m_aliveEntities[removePos] == entity) {
        if (removePos != lastPos) {
            const Entity moved = m_aliveEntities[lastPos];
            m_aliveEntities[removePos] = moved;
            m_slots[moved.index].alivePos = removePos;
        }
        m_aliveEntities.pop_back();
    }

    slot.alive = false;
    slot.alivePos = SlotRecord::kInvalidAlivePos;
    slot.componentMask = 0;
    ++slot.generation;
    if (slot.generation == 0u) slot.generation = 1u;
    m_freeIndices.push_back(entity.index);

    BumpVersion();
}

bool World::IsAlive(Entity entity) const noexcept {
    if (entity.IsNull() || entity.index >= m_slots.size()) return false;
    const auto& slot = m_slots[entity.index];
    return slot.alive && slot.generation == entity.generation;
}

Entity World::FindEntityByName(const std::string& name) const {
    const auto* tagPool = FindPool<TagComponent>();
    if (!tagPool) return Entity::Null();
    const auto& entities = tagPool->Entities();
    const auto& tags = tagPool->Data();
    for (std::size_t i = 0; i < entities.size(); ++i) {
        if (IsAlive(entities[i]) && tags[i].name == name) {
            return entities[i];
        }
    }
    return Entity::Null();
}

Entity World::FindEntityByUuid(Uuid uuid) const {
    if (!uuid.IsValid()) return Entity::Null();
    auto it = m_uuidIndex.find(uuid);
    if (it != m_uuidIndex.end()) {
        const Entity candidate = it->second;
        if (IsAlive(candidate)) {
            if (const auto* tag = GetComponent<TagComponent>(candidate)) {
                if (tag->uuid == uuid) {
                    return candidate;
                }
            }
        }
    }

    // 兜底：防止外部代码直接修改 tag->uuid 而未通知索引
    const auto* tagPool = FindPool<TagComponent>();
    if (!tagPool) return Entity::Null();
    const auto& entities = tagPool->Entities();
    const auto& tags = tagPool->Data();
    for (std::size_t i = 0; i < entities.size(); ++i) {
        if (IsAlive(entities[i]) && tags[i].uuid == uuid) {
            return entities[i];
        }
    }
    return Entity::Null();
}

void World::SetEntityUuid(Entity entity, Uuid uuid) {
    if (!IsAlive(entity)) return;
    auto* tag = GetComponent<TagComponent>(entity);
    if (!tag) return;
    if (tag->uuid.IsValid()) {
        auto it = m_uuidIndex.find(tag->uuid);
        if (it != m_uuidIndex.end() && it->second == entity) {
            m_uuidIndex.erase(it);
        }
    }
    tag->uuid = uuid;
    if (uuid.IsValid()) {
        m_uuidIndex[uuid] = entity;
    }
}

Entity World::GetPrimaryCamera() const {
    Entity fallback = Entity::Null();
    const auto* camPool = FindPool<CameraComponent>();
    if (!camPool) return fallback;
    const auto& entities = camPool->Entities();
    const auto& cams = camPool->Data();
    for (std::size_t i = 0; i < entities.size(); ++i) {
        if (!IsAlive(entities[i])) continue;
        if (cams[i].isPrimary) return entities[i];
        if (fallback.IsNull()) fallback = entities[i];
    }
    return fallback;
}

bool World::IsDescendantOf(Entity candidate, Entity ancestor) const {
    Entity curr = candidate;
    std::size_t guard = 0;
    while (IsAlive(curr) && guard++ < m_slots.size()) {
        const Entity parent = GetParent(curr);
        if (parent == ancestor) return true;
        curr = parent;
    }
    return false;
}

bool World::SetParent(Entity child, Entity newParent) {
    if (!IsAlive(child)) return false;
    if (!newParent.IsNull() && !IsAlive(newParent)) return false;
    if (child == newParent) return false;
    if (!newParent.IsNull() && IsDescendantOf(newParent, child)) return false;

    auto& childHier = GetOrAddComponent<HierarchyComponent>(child);
    if (childHier.parent == newParent) return true;

    if (IsAlive(childHier.parent)) {
        if (auto* oldParentHier = GetComponent<HierarchyComponent>(childHier.parent)) {
            auto& ch = oldParentHier->children;
            ch.erase(std::remove(ch.begin(), ch.end(), child), ch.end());
        }
    }

    childHier.parent = newParent;

    if (!newParent.IsNull()) {
        auto& newParentHier = GetOrAddComponent<HierarchyComponent>(newParent);
        auto& ch = newParentHier.children;
        if (std::find(ch.begin(), ch.end(), child) == ch.end()) {
            ch.push_back(child);
        }
    }

    if (auto* tf = GetComponent<TransformComponent>(child)) {
        tf->dirty = true;
    }
    BumpVersion();
    return true;
}

Entity World::GetParent(Entity entity) const {
    if (const auto* hier = GetComponent<HierarchyComponent>(entity)) {
        return IsAlive(hier->parent) ? hier->parent : Entity::Null();
    }
    return Entity::Null();
}

std::vector<Entity> World::GetChildren(Entity entity) const {
    if (const auto* hier = GetComponent<HierarchyComponent>(entity)) {
        std::vector<Entity> alive;
        alive.reserve(hier->children.size());
        for (Entity c : hier->children) {
            if (IsAlive(c)) alive.push_back(c);
        }
        return alive;
    }
    return {};
}

const std::vector<Entity>& World::GetChildrenRaw(Entity entity) const noexcept {
    if (const auto* hier = GetComponent<HierarchyComponent>(entity)) {
        return hier->children;
    }
    return kEmptyChildren;
}

World::WorldSnapshot World::CreateSnapshot() const {
    WorldSnapshot snap;
    snap.slots = m_slots;
    snap.freeIndices = m_freeIndices;
    snap.aliveEntities = m_aliveEntities;
    snap.uuidIndex = m_uuidIndex;
    snap.version = m_version;
    snap.pools.resize(m_pools.size());
    for (std::size_t i = 0; i < m_pools.size(); ++i) {
        if (m_pools[i]) {
            snap.pools[i] = m_pools[i]->Clone();
        }
    }
    return snap;
}

void World::RestoreSnapshot(const WorldSnapshot& snapshot) {
    std::vector<std::uint64_t> prevVersions(m_pools.size(), 0u);
    for (std::size_t i = 0; i < m_pools.size(); ++i) {
        if (m_pools[i]) prevVersions[i] = m_pools[i]->StructureVersion();
    }

    m_slots = snapshot.slots;
    m_freeIndices = snapshot.freeIndices;
    m_aliveEntities = snapshot.aliveEntities;
    m_uuidIndex = snapshot.uuidIndex;
    m_version = std::max(m_version, snapshot.version) + 1u;

    m_pools.clear();
    m_activePools.clear();
    m_overflowPools.clear();
    m_pools.resize(snapshot.pools.size());
    for (std::size_t i = 0; i < snapshot.pools.size(); ++i) {
        if (snapshot.pools[i]) {
            m_pools[i] = snapshot.pools[i]->Clone();
            if (i < prevVersions.size()) {
                m_pools[i]->EnsureStructureVersionAbove(prevVersions[i]);
            }
            IComponentPool* raw = m_pools[i].get();
            m_activePools.emplace_back(i, raw);
            if (i >= 64) {
                m_overflowPools.emplace_back(i, raw);
            }
        }
    }
    BumpVersion();
}

void World::RestoreSnapshotMove(WorldSnapshot&& snapshot) {
    std::vector<std::uint64_t> prevVersions(m_pools.size(), 0u);
    for (std::size_t i = 0; i < m_pools.size(); ++i) {
        if (m_pools[i]) prevVersions[i] = m_pools[i]->StructureVersion();
    }

    m_slots = std::move(snapshot.slots);
    m_freeIndices = std::move(snapshot.freeIndices);
    m_aliveEntities = std::move(snapshot.aliveEntities);
    m_uuidIndex = std::move(snapshot.uuidIndex);
    m_version = std::max(m_version, snapshot.version) + 1u;

    m_pools.clear();
    m_activePools.clear();
    m_overflowPools.clear();
    m_pools.resize(snapshot.pools.size());
    for (std::size_t i = 0; i < snapshot.pools.size(); ++i) {
        if (snapshot.pools[i]) {
            m_pools[i] = std::move(snapshot.pools[i]);
            if (i < prevVersions.size()) {
                m_pools[i]->EnsureStructureVersionAbove(prevVersions[i]);
            }
            IComponentPool* raw = m_pools[i].get();
            m_activePools.emplace_back(i, raw);
            if (i >= 64) {
                m_overflowPools.emplace_back(i, raw);
            }
        }
    }
    snapshot.pools.clear();
    BumpVersion();
}

void World::CopyEntityFrom(const World& srcWorld, Entity src, Entity dst, bool preserveDstTag) {
    if (!srcWorld.IsAlive(src) || !IsAlive(dst)) return;

    const std::size_t tagTypeId = ComponentTypeRegistry::Id<TagComponent>();
    const std::size_t hierTypeId = ComponentTypeRegistry::Id<HierarchyComponent>();

    auto copyPoolEntry = [&](std::size_t typeId, const IComponentPool* srcPool) {
        if (!srcPool || typeId == hierTypeId || typeId == tagTypeId) return;

        if (typeId >= m_pools.size()) {
            m_pools.resize(typeId + 1);
        }
        if (!m_pools[typeId]) {
            m_pools[typeId] = srcPool->CloneEmpty();
            IComponentPool* raw = m_pools[typeId].get();
            m_activePools.emplace_back(typeId, raw);
            if (typeId >= 64) {
                m_overflowPools.emplace_back(typeId, raw);
            }
        }
        srcPool->CopyToPool(src, *m_pools[typeId], dst);
        if (typeId < 64) {
            m_slots[dst.index].componentMask |= (std::uint64_t(1) << typeId);
        }
    };

    std::uint64_t mask = srcWorld.m_slots[src.index].componentMask;
    while (mask != 0) {
        const std::size_t typeId = CountTrailingZeroBits64(mask);
        if (typeId < srcWorld.m_pools.size() && srcWorld.m_pools[typeId]) {
            copyPoolEntry(typeId, srcWorld.m_pools[typeId].get());
        }
        mask &= (mask - 1);
    }
    for (const auto& kv : srcWorld.m_overflowPools) {
        if (kv.second && kv.second->Has(src)) {
            copyPoolEntry(kv.first, kv.second);
        }
    }

    if (!preserveDstTag) {
        if (const auto* srcTag = srcWorld.GetComponent<TagComponent>(src)) {
            if (auto* dstTag = GetComponent<TagComponent>(dst)) {
                dstTag->name = srcTag->name;
                dstTag->tag = srcTag->tag;
                dstTag->active = srcTag->active;
            }
        }
    }
    if (auto* tf = GetComponent<TransformComponent>(dst)) {
        tf->InvalidateLocalCache();
    }
    BumpVersion();
}

void World::Clear() {
    for (auto& kv : m_activePools) {
        if (kv.second) {
            kv.second->Clear();
        }
    }
    m_slots.clear();
    m_freeIndices.clear();
    m_aliveEntities.clear();
    m_uuidIndex.clear();
    BumpVersion();
}

} // namespace vipterra
