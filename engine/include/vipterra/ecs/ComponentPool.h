#pragma once
/**
 * @file ComponentPool.h
 * @brief 基于稀疏集合（Sparse Set）的连续内存组件池
 * @details
 *  原理：
 *   - m_sparse[entity.index] 存储组件在 m_dense 中的下标，实现 O(1) 随机查询/增删；
 *   - m_dense 与 m_entities 紧密连续排列，遍历缓存友好；
 *   - 删除时执行“与末尾元素交换后弹出（Swap-and-Pop）”，保持内存紧凑且 O(1) 完成。
 */

#include "vipterra/ecs/Entity.h"

#include <cassert>
#include <cstdint>
#include <limits>
#include <vector>

namespace vipterra {

/// 组件池抽象基类，便于 World 在销毁实体时统一清理所有组件
class IComponentPool {
public:
    virtual ~IComponentPool() = default;
    virtual bool Has(Entity entity) const = 0;
    virtual void Remove(Entity entity) = 0;
    virtual void Clear() = 0;
    virtual std::size_t Size() const = 0;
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
        if (Has(entity)) {
            T& existing = m_dense[m_sparse[entity.index]];
            existing = T(std::forward<Args>(args)...);
            return existing;
        }
        if (entity.index >= m_sparse.size()) {
            m_sparse.resize(static_cast<std::size_t>(entity.index) + 1, kInvalidSlot);
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(m_dense.size());
        m_sparse[entity.index] = slot;
        m_entities.push_back(entity);
        m_dense.emplace_back(std::forward<Args>(args)...);
        return m_dense.back();
    }

    T* Get(Entity entity) {
        if (!Has(entity)) return nullptr;
        return &m_dense[m_sparse[entity.index]];
    }

    const T* Get(Entity entity) const {
        if (!Has(entity)) return nullptr;
        return &m_dense[m_sparse[entity.index]];
    }

    void Remove(Entity entity) override {
        if (!Has(entity)) return;
        const std::uint32_t removeSlot = m_sparse[entity.index];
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
    }

    void Clear() override {
        m_sparse.clear();
        m_entities.clear();
        m_dense.clear();
    }

    std::size_t Size() const override { return m_dense.size(); }

    const std::vector<Entity>& Entities() const noexcept { return m_entities; }
    std::vector<T>& Data() noexcept { return m_dense; }
    const std::vector<T>& Data() const noexcept { return m_dense; }

private:
    std::vector<std::uint32_t> m_sparse;
    std::vector<Entity> m_entities;
    std::vector<T> m_dense;
};

} // namespace vipterra
