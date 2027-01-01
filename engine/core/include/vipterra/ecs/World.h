#pragma once
/**
 * @file World.h
 * @brief ECS 世界容器：管理实体生命周期、组件池、父子层级、O(1) UUID 索引与内存快照
 * @details
 *  性能优化设计：
 *   - ComponentTypeRegistry::Id<T>() 为每类组件分配唯一整数下标，O(1) 定位 m_pools；
 *   - SlotRecord 记录 alivePos 与 componentMask，DestroyEntity 无需全池扫与线性擦除，实现 O(K_comp) 销毁；
 *   - m_uuidIndex 提供 O(1) FindEntityByUuid（含绕过接口直接修改 TagComponent::uuid 时的安全校验回退）；
 *   - View/ForEach 自动选取最小组件池驱动外层循环；GetChildrenRaw 零分配返回子节点引用；
 *   - CreateSnapshot / RestoreSnapshot 与 CopyEntityFrom 支持零 JSON 内存级 PlayMode 回滚与预制体实例化。
 */

#include "vipterra/ecs/ComponentPool.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/Entity.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vipterra {

namespace detail {
inline std::size_t NextComponentTypeId() noexcept {
    static std::atomic<std::size_t> s_counter{0};
    return s_counter.fetch_add(1, std::memory_order_relaxed);
}
} // namespace detail

struct ComponentTypeRegistry {
    template <typename T>
    static std::size_t Id() noexcept {
        static const std::size_t s_id = detail::NextComponentTypeId();
        return s_id;
    }
};

class World {
public:
    struct SlotRecord {
        static constexpr std::uint32_t kInvalidAlivePos = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t generation = 1;
        std::uint32_t alivePos = kInvalidAlivePos;
        std::uint64_t componentMask = 0;
        bool alive = false;
    };

    /// 进程内零 JSON 内存级场景快照（保留全部 Entity 句柄与代数值）
    struct WorldSnapshot {
        std::vector<SlotRecord> slots;
        std::vector<std::uint32_t> freeIndices;
        std::vector<Entity> aliveEntities;
        std::vector<std::unique_ptr<IComponentPool>> pools;
        std::unordered_map<Uuid, Entity> uuidIndex;
        std::uint64_t version = 1;
    };

    World();
    ~World() = default;

    // 禁止隐式拷贝（组件池含多态指针），允许移动；显式复制请用 CreateSnapshot / RestoreSnapshot
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    World(World&&) noexcept = default;
    World& operator=(World&&) noexcept = default;

    /// 创建新实体（默认附加 TagComponent、TransformComponent 与 HierarchyComponent）
    Entity CreateEntity(const std::string& name = "Entity", Uuid forcedUuid = Uuid{});

    /// 销毁实体（默认递归销毁全部子节点）
    void DestroyEntity(Entity entity, bool recursive = true);

    /// 检查实体句柄是否仍然存活
    bool IsAlive(Entity entity) const noexcept;

    /// 通过名称或 UUID 查找实体
    Entity FindEntityByName(const std::string& name) const;
    Entity FindEntityByUuid(Uuid uuid) const;

    /// 显式更新实体 UUID 并维护索引（反序列化或实例化预制体时使用）
    void SetEntityUuid(Entity entity, Uuid uuid);

    /// 获取当前所有存活实体列表
    const std::vector<Entity>& GetAliveEntities() const noexcept { return m_aliveEntities; }

    /// 获取当前主相机实体
    Entity GetPrimaryCamera() const;

    /// 设置父子关系（自动防止成环并维护旧父节点 children 列表）
    bool SetParent(Entity child, Entity newParent);
    Entity GetParent(Entity entity) const;
    std::vector<Entity> GetChildren(Entity entity) const;
    const std::vector<Entity>& GetChildrenRaw(Entity entity) const noexcept;
    bool IsDescendantOf(Entity candidate, Entity ancestor) const;

    /// 添加或替换组件
    template <typename T, typename... Args>
    T& AddComponent(Entity entity, Args&&... args) {
        assert(IsAlive(entity));
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        auto& pool = GetOrCreatePoolById<T>(typeId);
        if constexpr (std::is_same_v<T, TagComponent>) {
            if (const auto* oldTag = pool.Get(entity)) {
                if (oldTag->uuid.IsValid()) {
                    auto it = m_uuidIndex.find(oldTag->uuid);
                    if (it != m_uuidIndex.end() && it->second == entity) {
                        m_uuidIndex.erase(it);
                    }
                }
            }
        }
        T& comp = pool.Emplace(entity, std::forward<Args>(args)...);
        if (typeId < 64) {
            m_slots[entity.index].componentMask |= (std::uint64_t(1) << typeId);
        }
        if constexpr (std::is_same_v<T, TagComponent>) {
            if (comp.uuid.IsValid()) {
                m_uuidIndex[comp.uuid] = entity;
            }
        }
        BumpVersion();
        return comp;
    }

    /// 判断是否包含组件
    template <typename T>
    bool HasComponent(Entity entity) const {
        if (!IsAlive(entity)) return false;
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        if (typeId < 64 && (m_slots[entity.index].componentMask & (std::uint64_t(1) << typeId)) == 0) {
            return false;
        }
        const auto* pool = FindPool<T>();
        return pool && pool->Has(entity);
    }

    /// 获取组件指针（不存在返回 nullptr）
    template <typename T>
    T* GetComponent(Entity entity) {
        if (!IsAlive(entity)) return nullptr;
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        if (typeId < 64 && (m_slots[entity.index].componentMask & (std::uint64_t(1) << typeId)) == 0) {
            return nullptr;
        }
        auto* pool = FindPool<T>();
        return pool ? pool->Get(entity) : nullptr;
    }

    template <typename T>
    const T* GetComponent(Entity entity) const {
        if (!IsAlive(entity)) return nullptr;
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        if (typeId < 64 && (m_slots[entity.index].componentMask & (std::uint64_t(1) << typeId)) == 0) {
            return nullptr;
        }
        const auto* pool = FindPool<T>();
        return pool ? pool->Get(entity) : nullptr;
    }

    /// 获取或创建组件
    template <typename T>
    T& GetOrAddComponent(Entity entity) {
        if (auto* existing = GetComponent<T>(entity)) {
            return *existing;
        }
        return AddComponent<T>(entity);
    }

    /// 移除组件
    template <typename T>
    void RemoveComponent(Entity entity) {
        if (!IsAlive(entity)) return;
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        if (typeId < 64 && (m_slots[entity.index].componentMask & (std::uint64_t(1) << typeId)) == 0) {
            return;
        }
        if (auto* pool = FindPool<T>()) {
            if constexpr (std::is_same_v<T, TagComponent>) {
                if (const auto* tag = pool->Get(entity)) {
                    if (tag->uuid.IsValid()) {
                        auto it = m_uuidIndex.find(tag->uuid);
                        if (it != m_uuidIndex.end() && it->second == entity) {
                            m_uuidIndex.erase(it);
                        }
                    }
                }
            }
            if constexpr (std::is_same_v<T, HierarchyComponent>) {
                if (auto* hier = pool->Get(entity)) {
                    if (IsAlive(hier->parent)) {
                        if (auto* parentHier = pool->Get(hier->parent)) {
                            auto& ch = parentHier->children;
                            ch.erase(std::remove(ch.begin(), ch.end(), entity), ch.end());
                        }
                    }
                    const std::vector<Entity> childrenCopy = hier->children;
                    for (Entity child : childrenCopy) {
                        if (IsAlive(child)) {
                            if (auto* childHier = pool->Get(child)) {
                                childHier->parent = Entity::Null();
                            }
                            if (auto* childTf = GetComponent<TransformComponent>(child)) {
                                childTf->InvalidateLocalCache();
                            }
                        }
                    }
                }
            }
            pool->Remove(entity);
            if (typeId < 64) {
                m_slots[entity.index].componentMask &= ~(std::uint64_t(1) << typeId);
            }
            BumpVersion();
        }
    }

    /// 直接暴露底层连续组件池供内部热循环遍历（只读或读写）
    template <typename T>
    ComponentPool<T>* GetPool() noexcept {
        return FindPool<T>();
    }

    template <typename T>
    const ComponentPool<T>* GetPool() const noexcept {
        return FindPool<T>();
    }

    /// 查询某组件池的结构变更版本号（用于物理同步等系统门控）
    template <typename T>
    std::uint64_t GetPoolStructureVersion() const noexcept {
        const auto* pool = FindPool<T>();
        return pool ? pool->StructureVersion() : 0;
    }

    /// 安全遍历同时拥有指定组件的实体（拷贝快照，允许回调中增删实体）
    template <typename TFirst, typename... TRest, typename Fn>
    void Each(Fn&& fn) {
        auto* firstPool = FindPool<TFirst>();
        if (!firstPool) return;
        const std::vector<Entity> snapshot = firstPool->Entities();
        for (Entity e : snapshot) {
            if (!IsAlive(e)) continue;
            TFirst* firstComp = firstPool->Get(e);
            if (!firstComp) continue;
            if ((HasComponent<TRest>(e) && ...)) {
                fn(e, *firstComp, *GetComponent<TRest>(e)...);
            }
        }
    }

    /// 零堆分配热路径遍历：自动以最小组件池驱动外层循环（回调不得销毁/增删所涉组件池）
    template <typename TFirst, typename... TRest, typename Fn>
    void ForEach(Fn&& fn) {
        auto* p0 = FindPool<TFirst>();
        if (!p0 || p0->Size() == 0) return;
        auto restPools = std::make_tuple(FindPool<TRest>()...);
        if (( (std::get<ComponentPool<TRest>*>(restPools) == nullptr ||
               std::get<ComponentPool<TRest>*>(restPools)->Size() == 0) || ... )) {
            return;
        }

        // 选择最小组件池作为驱动实体序列
        const std::vector<Entity>* driverEntities = &p0->Entities();
        std::size_t minSize = p0->Size();
        auto pickMin = [&](auto* pool) {
            if (pool->Size() < minSize) {
                minSize = pool->Size();
                driverEntities = &pool->Entities();
            }
        };
        (pickMin(std::get<ComponentPool<TRest>*>(restPools)), ...);

        for (Entity e : *driverEntities) {
            TFirst* c0 = p0->Get(e);
            if (!c0) continue;
            auto ptrTuple = std::make_tuple(std::get<ComponentPool<TRest>*>(restPools)->Get(e)...);
            if (((std::get<TRest*>(ptrTuple) != nullptr) && ...)) {
                fn(e, *c0, *std::get<TRest*>(ptrTuple)...);
            }
        }
    }

    /// 零堆分配只读热路径遍历（const 重载，自动以最小组件池驱动外层循环）
    template <typename TFirst, typename... TRest, typename Fn>
    void ForEach(Fn&& fn) const {
        const auto* p0 = FindPool<TFirst>();
        if (!p0 || p0->Size() == 0) return;
        auto restPools = std::make_tuple(FindPool<TRest>()...);
        if (( (std::get<const ComponentPool<TRest>*>(restPools) == nullptr ||
               std::get<const ComponentPool<TRest>*>(restPools)->Size() == 0) || ... )) {
            return;
        }

        const std::vector<Entity>* driverEntities = &p0->Entities();
        std::size_t minSize = p0->Size();
        auto pickMin = [&](const auto* pool) {
            if (pool->Size() < minSize) {
                minSize = pool->Size();
                driverEntities = &pool->Entities();
            }
        };
        (pickMin(std::get<const ComponentPool<TRest>*>(restPools)), ...);

        for (Entity e : *driverEntities) {
            const TFirst* c0 = p0->Get(e);
            if (!c0) continue;
            auto ptrTuple = std::make_tuple(std::get<const ComponentPool<TRest>*>(restPools)->Get(e)...);
            if (((std::get<const TRest*>(ptrTuple) != nullptr) && ...)) {
                fn(e, *c0, *std::get<const TRest*>(ptrTuple)...);
            }
        }
    }

    /// 收集同时拥有指定组件的实体集合（自动选择最小池驱动并预分配容量）
    template <typename TFirst, typename... TRest>
    std::vector<Entity> View() const {
        std::vector<Entity> result;
        const auto* p0 = FindPool<TFirst>();
        if (!p0 || p0->Size() == 0) return result;
        auto restPools = std::make_tuple(FindPool<TRest>()...);
        if (( (std::get<const ComponentPool<TRest>*>(restPools) == nullptr ||
               std::get<const ComponentPool<TRest>*>(restPools)->Size() == 0) || ... )) {
            return result;
        }

        const std::vector<Entity>* driverEntities = &p0->Entities();
        std::size_t minSize = p0->Size();
        auto pickMin = [&](const auto* pool) {
            if (pool->Size() < minSize) {
                minSize = pool->Size();
                driverEntities = &pool->Entities();
            }
        };
        (pickMin(std::get<const ComponentPool<TRest>*>(restPools)), ...);

        result.reserve(minSize);
        for (Entity e : *driverEntities) {
            if (!IsAlive(e)) continue;
            if (!p0->Has(e)) continue;
            if ((std::get<const ComponentPool<TRest>*>(restPools)->Has(e) && ...)) {
                result.push_back(e);
            }
        }
        return result;
    }

    /// 获取某个组件池当前大小
    template <typename T>
    std::size_t ComponentCount() const {
        const auto* pool = FindPool<T>();
        return pool ? pool->Size() : 0;
    }

    /// 创建 / 恢复零 JSON 内存级快照（支持移动语义免二次深拷贝）
    WorldSnapshot CreateSnapshot() const;
    void RestoreSnapshot(const WorldSnapshot& snapshot);
    void RestoreSnapshotMove(WorldSnapshot&& snapshot);

    /// 从源世界将单个实体的全部非层级组件复制到目标世界实体（用于预制体模板实例化）
    void CopyEntityFrom(const World& srcWorld, Entity src, Entity dst, bool preserveDstTag = true);

    /// 清空世界内所有实体与组件
    void Clear();

    /// 递增版本号，供物理/渲染缓存检测场景变更
    std::uint64_t GetVersion() const noexcept { return m_version; }
    void BumpVersion() noexcept { ++m_version; }

private:
    template <typename T>
    ComponentPool<T>& GetOrCreatePoolById(std::size_t typeId) {
        if (typeId >= m_pools.size()) {
            m_pools.resize(typeId + 1);
        }
        if (!m_pools[typeId]) {
            auto pool = std::make_unique<ComponentPool<T>>();
            IComponentPool* raw = pool.get();
            m_pools[typeId] = std::move(pool);
            m_activePools.emplace_back(typeId, raw);
            if (typeId >= 64) {
                m_overflowPools.emplace_back(typeId, raw);
            }
        }
        return *static_cast<ComponentPool<T>*>(m_pools[typeId].get());
    }

    template <typename T>
    ComponentPool<T>* FindPool() noexcept {
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        return (typeId < m_pools.size()) ? static_cast<ComponentPool<T>*>(m_pools[typeId].get()) : nullptr;
    }

    template <typename T>
    const ComponentPool<T>* FindPool() const noexcept {
        const std::size_t typeId = ComponentTypeRegistry::Id<T>();
        return (typeId < m_pools.size()) ? static_cast<const ComponentPool<T>*>(m_pools[typeId].get()) : nullptr;
    }

    std::vector<SlotRecord> m_slots;
    std::vector<std::uint32_t> m_freeIndices;
    std::vector<Entity> m_aliveEntities;
    std::vector<std::unique_ptr<IComponentPool>> m_pools;
    std::vector<std::pair<std::size_t, IComponentPool*>> m_activePools;
    std::vector<std::pair<std::size_t, IComponentPool*>> m_overflowPools;
    mutable std::unordered_map<Uuid, Entity> m_uuidIndex;
    std::uint64_t m_version = 1;
};

} // namespace vipterra
