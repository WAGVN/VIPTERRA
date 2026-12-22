#pragma once
/**
 * @file World.h
 * @brief ECS 世界容器：管理实体生命周期、组件池、父子层级与类型安全 View 查询
 */

#include "vipterra/ecs/ComponentPool.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/Entity.h"

#include <memory>
#include <string>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace vipterra {

class World {
public:
    World();
    ~World() = default;

    // 禁止拷贝（组件池包含多态指针），允许移动
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    World(World&&) noexcept = default;
    World& operator=(World&&) noexcept = default;

    /// 创建新实体（默认附加 TagComponent 与 TransformComponent）
    Entity CreateEntity(const std::string& name = "Entity", Uuid forcedUuid = Uuid{});

    /// 销毁实体（默认递归销毁全部子节点）
    void DestroyEntity(Entity entity, bool recursive = true);

    /// 检查实体句柄是否仍然存活
    bool IsAlive(Entity entity) const noexcept;

    /// 通过名称或 UUID 查找实体
    Entity FindEntityByName(const std::string& name) const;
    Entity FindEntityByUuid(Uuid uuid) const;

    /// 获取当前所有存活实体列表
    const std::vector<Entity>& GetAliveEntities() const noexcept { return m_aliveEntities; }

    /// 获取当前主相机实体
    Entity GetPrimaryCamera() const;

    /// 设置父子关系（自动防止成环并维护旧父节点 children 列表）
    bool SetParent(Entity child, Entity newParent);
    Entity GetParent(Entity entity) const;
    std::vector<Entity> GetChildren(Entity entity) const;
    bool IsDescendantOf(Entity candidate, Entity ancestor) const;

    /// 添加或替换组件
    template <typename T, typename... Args>
    T& AddComponent(Entity entity, Args&&... args) {
        assert(IsAlive(entity));
        return GetOrCreatePool<T>().Emplace(entity, std::forward<Args>(args)...);
    }

    /// 判断是否包含组件
    template <typename T>
    bool HasComponent(Entity entity) const {
        if (!IsAlive(entity)) return false;
        const auto* pool = FindPool<T>();
        return pool && pool->Has(entity);
    }

    /// 获取组件指针（不存在返回 nullptr）
    template <typename T>
    T* GetComponent(Entity entity) {
        if (!IsAlive(entity)) return nullptr;
        auto* pool = FindPool<T>();
        return pool ? pool->Get(entity) : nullptr;
    }

    template <typename T>
    const T* GetComponent(Entity entity) const {
        if (!IsAlive(entity)) return nullptr;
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
        if (auto* pool = FindPool<T>()) {
            pool->Remove(entity);
        }
    }

    /// 遍历同时拥有指定组件集合的所有实体（回调签名：void(Entity, T1&, T2&, ...)）
    template <typename TFirst, typename... TRest, typename Fn>
    void Each(Fn&& fn) {
        auto* firstPool = FindPool<TFirst>();
        if (!firstPool) return;
        // 拷贝实体快照，允许回调内部安全地创建或销毁实体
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

    /// 收集同时拥有指定组件的实体集合
    template <typename TFirst, typename... TRest>
    std::vector<Entity> View() const {
        std::vector<Entity> result;
        const auto* firstPool = FindPool<TFirst>();
        if (!firstPool) return result;
        for (Entity e : firstPool->Entities()) {
            if (IsAlive(e) && (HasComponent<TRest>(e) && ...)) {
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

    /// 清空世界内所有实体与组件
    void Clear();

    /// 递增版本号，供物理/渲染缓存检测场景变更
    std::uint64_t GetVersion() const noexcept { return m_version; }
    void BumpVersion() noexcept { ++m_version; }

private:
    template <typename T>
    ComponentPool<T>& GetOrCreatePool() {
        const std::type_index key(typeid(T));
        auto it = m_pools.find(key);
        if (it == m_pools.end()) {
            auto pool = std::make_unique<ComponentPool<T>>();
            auto* raw = pool.get();
            m_pools.emplace(key, std::move(pool));
            return *raw;
        }
        return *static_cast<ComponentPool<T>*>(it->second.get());
    }

    template <typename T>
    ComponentPool<T>* FindPool() {
        const std::type_index key(typeid(T));
        auto it = m_pools.find(key);
        return it == m_pools.end() ? nullptr : static_cast<ComponentPool<T>*>(it->second.get());
    }

    template <typename T>
    const ComponentPool<T>* FindPool() const {
        const std::type_index key(typeid(T));
        auto it = m_pools.find(key);
        return it == m_pools.end() ? nullptr : static_cast<const ComponentPool<T>*>(it->second.get());
    }

    struct SlotRecord {
        std::uint32_t generation = 1;
        bool alive = false;
    };

    std::vector<SlotRecord> m_slots;
    std::vector<std::uint32_t> m_freeIndices;
    std::vector<Entity> m_aliveEntities;
    std::unordered_map<std::type_index, std::unique_ptr<IComponentPool>> m_pools;
    std::uint64_t m_version = 1;
};

} // namespace vipterra
