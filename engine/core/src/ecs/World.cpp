/**
 * @file World.cpp
 * @brief ECS 世界容器实现
 */

#include "vipterra/ecs/World.h"

#include <algorithm>

namespace vipterra {

World::World() {
    // 预分配基础槽位，避免频繁扩容
    m_slots.reserve(256);
    m_aliveEntities.reserve(256);
}

Entity World::CreateEntity(const std::string& name, Uuid forcedUuid) {
    std::uint32_t idx = Entity::kInvalidIndex;
    std::uint32_t gen = 1;

    if (!m_freeIndices.empty()) {
        idx = m_freeIndices.back();
        m_freeIndices.pop_back();
        gen = m_slots[idx].generation;
        m_slots[idx].alive = true;
    } else {
        idx = static_cast<std::uint32_t>(m_slots.size());
        m_slots.push_back(SlotRecord{1, true});
        gen = 1;
    }

    Entity e{idx, gen};
    m_aliveEntities.push_back(e);

    // 所有实体默认拥有 Tag 与 Transform 组件，确保编辑器与场景树一致
    TagComponent tag;
    tag.name = name;
    tag.uuid = forcedUuid.IsValid() ? forcedUuid : Uuid::Generate();
    AddComponent<TagComponent>(e, std::move(tag));
    AddComponent<TransformComponent>(e);
    AddComponent<HierarchyComponent>(e);

    BumpVersion();
    return e;
}

void World::DestroyEntity(Entity entity, bool recursive) {
    if (!IsAlive(entity)) return;

    // 1. 先断开与父节点的关联
    if (auto* hier = GetComponent<HierarchyComponent>(entity)) {
        const Entity parent = hier->parent;
        if (IsAlive(parent)) {
            if (auto* parentHier = GetComponent<HierarchyComponent>(parent)) {
                auto& ch = parentHier->children;
                ch.erase(std::remove(ch.begin(), ch.end(), entity), ch.end());
            }
        }

        // 复制子节点列表，避免递归销毁修改原容器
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
            }
        }
    }

    // 2. 从全部组件池移除该实体数据
    for (auto& kv : m_pools) {
        kv.second->Remove(entity);
    }

    // 3. 递增代数并回收槽位（旧句柄从此失效）
    m_slots[entity.index].alive = false;
    ++m_slots[entity.index].generation;
    m_freeIndices.push_back(entity.index);

    m_aliveEntities.erase(
        std::remove(m_aliveEntities.begin(), m_aliveEntities.end(), entity),
        m_aliveEntities.end()
    );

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
    // 禁止把父节点挂到自身子孙之下，防止层级成环
    if (!newParent.IsNull() && IsDescendantOf(newParent, child)) return false;

    auto& childHier = GetOrAddComponent<HierarchyComponent>(child);
    if (childHier.parent == newParent) return true;

    // 移除旧父节点关联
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

void World::Clear() {
    for (auto& kv : m_pools) {
        kv.second->Clear();
    }
    m_slots.clear();
    m_freeIndices.clear();
    m_aliveEntities.clear();
    BumpVersion();
}

} // namespace vipterra
