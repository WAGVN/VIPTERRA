#pragma once
/**
 * @file ComponentPool.h
 * @brief 基于稀疏集合（Sparse Set）的连续内存组件池
 * @details
 *  原理：
 *   - m_sparse[entity.index] 存储组件在 m_dense 中的下标，实现 O(1) 随机查询/增删；
 *   - m_dense 与 m_entities 紧密连续排列，遍历缓存友好；
 *   - 删除时执行“与末尾元素交换后弹出（Swap-and-Pop）”，保持内存紧凑且 O(1) 完成；
 *   - 维护 m_structureVersion，供物理/渲染等缓存精确感知组件池结构变更；
 *   - 提供 Clone / CloneEmpty / CopyToPool，支撑 World 二进制级内存快照与预制体模板实例化。
 */

#include "vipterra/ecs/Entity.h"

#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace vipterra {

/// 组件池抽象基类，便于 World 在销毁实体与创建内存快照时统一操作所有组件池
class IComponentPool {
public:
    virtual ~IComponentPool() = default;
    virtual bool Has(Entity entity) const = 0;
    virtual void Remove(Entity entity) = 0;
    virtual void Clear() = 0;
    virtual std::size_t Size() const = 0;
    virtual std::uint64_t StructureVersion() const noexcept = 0;
    virtual void EnsureStructureVersionAbove(std::uint64_t minVersion) noexcept = 0;
    virtual std::unique_ptr<IComponentPool> Clone() const = 0;
    virtual std::unique_ptr<IComponentPool> CloneEmpty() const = 0;
    virtual void CopyToPool(Entity src, IComponentPool& dstPool, Entity dst) const = 0;
};

template <typename T>
class ComponentPool final : public IComponentPool {
public:
    static constexpr std::uint32_t kInvalidSlot = std::numeric_limits<std::uint32_t>::max();

    bool Has(Entity entity) const override {
        if (entity.IsNull() || entity.index >= m_sparse.size()) return false;
        const std::uint32_t slot = m_sparse[entity.index];
        return slot != kInvalidSlot && m_entities[slot] == entity;
    }

    template <typename... Args>
    T& Emplace(Entity entity, Args&&... args) {
        assert(!entity.IsNull());
        if (entity.index < m_sparse.size()) {
            const std::uint32_t slot = m_sparse[entity.index];
            if (slot != kInvalidSlot && m_entities[slot] == entity) {
                T& existing = m_dense[slot];
                existing = T(std::forward<Args>(args)...);
                ++m_structureVersion;
                return existing;
            }
        } else {
            m_sparse.resize(static_cast<std::size_t>(entity.index) + 1, kInvalidSlot);
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(m_dense.size());
        m_sparse[entity.index] = slot;
        m_entities.push_back(entity);
        m_dense.emplace_back(std::forward<Args>(args)...);
        ++m_structureVersion;
        return m_dense.back();
    }

    T* Get(Entity entity) {
        if (entity.IsNull() || entity.index >= m_sparse.size()) return nullptr;
        const std::uint32_t slot = m_sparse[entity.index];
        if (slot == kInvalidSlot || m_entities[slot] != entity) return nullptr;
        return &m_dense[slot];
    }

    const T* Get(Entity entity) const {
        if (entity.IsNull() || entity.index >= m_sparse.size()) return nullptr;
        const std::uint32_t slot = m_sparse[entity.index];
        if (slot == kInvalidSlot || m_entities[slot] != entity) return nullptr;
        return &m_dense[slot];
    }

    void Remove(Entity entity) override {
        if (entity.IsNull() || entity.index >= m_sparse.size()) return;
        const std::uint32_t removeSlot = m_sparse[entity.index];
        if (removeSlot == kInvalidSlot || m_entities[removeSlot] != entity) return;

        const std::uint32_t lastSlot = static_cast<std::uint32_t>(m_dense.size() - 1);
        if (removeSlot != lastSlot) {
            // 将末尾元素搬迁到被删位置，并更新稀疏表中对应实体的下标
            m_dense[removeSlot] = std::move(m_dense[lastSlot]);
            m_entities[removeSlot] = m_entities[lastSlot];
            m_sparse[m_entities[removeSlot].index] = removeSlot;
        }

        m_dense.pop_back();
        m_entities.pop_back();
        m_sparse[entity.index] = kInvalidSlot;
        ++m_structureVersion;
    }

    void Clear() override {
        if (!m_sparse.empty() || !m_entities.empty() || !m_dense.empty()) {
            ++m_structureVersion;
        }
        m_sparse.clear();
        m_entities.clear();
        m_dense.clear();
    }

    std::size_t Size() const override { return m_dense.size(); }
    std::uint64_t StructureVersion() const noexcept override { return m_structureVersion; }
    void EnsureStructureVersionAbove(std::uint64_t minVersion) noexcept override {
        if (m_structureVersion <= minVersion) {
            m_structureVersion = minVersion + 1u;
        }
    }

    std::unique_ptr<IComponentPool> Clone() const override {
        auto copy = std::make_unique<ComponentPool<T>>();
        copy->m_sparse = m_sparse;
        copy->m_entities = m_entities;
        copy->m_dense = m_dense;
        copy->m_structureVersion = m_structureVersion;
        return copy;
    }

    std::unique_ptr<IComponentPool> CloneEmpty() const override {
        return std::make_unique<ComponentPool<T>>();
    }

    void CopyToPool(Entity src, IComponentPool& dstPool, Entity dst) const override {
        const T* srcVal = Get(src);
        if (!srcVal) return;
        T copy(*srcVal);
        auto& typedDst = static_cast<ComponentPool<T>&>(dstPool);
        typedDst.Emplace(dst, std::move(copy));
    }

    const std::vector<Entity>& Entities() const noexcept { return m_entities; }
    std::vector<T>& Data() noexcept { return m_dense; }
    const std::vector<T>& Data() const noexcept { return m_dense; }

private:
    std::vector<std::uint32_t> m_sparse;
    std::vector<Entity> m_entities;
    std::vector<T> m_dense;
    std::uint64_t m_structureVersion = 1;
};

} // namespace vipterra
