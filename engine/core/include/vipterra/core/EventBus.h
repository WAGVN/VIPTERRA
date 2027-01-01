#pragma once
/**
 * @file EventBus.h
 * @brief 类型安全的轻量级发布-订阅事件总线
 * @details
 *  性能优化设计：
 *   - 使用进程唯一递增 EventTypeId<TEvent>() 将派发查找从 unordered_map 降为 O(1) vector 下标；
 *   - 订阅列表采用写时复制（COW）std::shared_ptr<const std::vector<Entry>>，Publish 仅浅拷贝共享指针；
 *   - 维护 m_totalSubscribers 原子计数，无任何订阅者时 Publish 零锁直接早退；
 *   - 提供 PublishBatch 在物理多接触事件等批量场景下仅获取一次快照。
 */

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace vipterra {

using EventSubscriptionId = std::uint64_t;

namespace detail {
inline std::size_t NextEventTypeId() noexcept {
    static std::atomic<std::size_t> s_counter{0};
    return s_counter.fetch_add(1, std::memory_order_relaxed);
}

template <typename TEvent>
std::size_t EventTypeId() noexcept {
    static const std::size_t s_id = NextEventTypeId();
    return s_id;
}
} // namespace detail

class EventBus {
public:
    /// 订阅指定类型事件，返回订阅 ID 用于精准取消
    template <typename TEvent>
    EventSubscriptionId Subscribe(std::function<void(const TEvent&)> handler) {
        if (!handler) return 0;
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::size_t typeId = detail::EventTypeId<TEvent>();
        if (typeId >= m_slots.size()) {
            m_slots.resize(typeId + 1);
        }
        auto& listPtr = m_slots[typeId];
        auto nextList = listPtr
            ? std::make_shared<std::vector<Entry>>(*listPtr)
            : std::make_shared<std::vector<Entry>>();

        const EventSubscriptionId id = m_nextId++;
        nextList->push_back({
            id,
            [fn = std::move(handler)](const void* evt) {
                fn(*static_cast<const TEvent*>(evt));
            }
        });
        listPtr = std::move(nextList);
        m_totalSubscribers.fetch_add(1, std::memory_order_release);
        return id;
    }

    /// 取消订阅
    template <typename TEvent>
    void Unsubscribe(EventSubscriptionId id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::size_t typeId = detail::EventTypeId<TEvent>();
        if (typeId >= m_slots.size() || !m_slots[typeId]) return;

        const auto& oldList = *m_slots[typeId];
        auto nextList = std::make_shared<std::vector<Entry>>();
        nextList->reserve(oldList.size());
        std::size_t removed = 0;
        for (const auto& entry : oldList) {
            if (entry.id == id) {
                ++removed;
            } else {
                nextList->push_back(entry);
            }
        }
        if (removed == 0) return;

        m_slots[typeId] = nextList->empty() ? nullptr : std::move(nextList);
        m_totalSubscribers.fetch_sub(removed, std::memory_order_release);
    }

    /// 同步发布事件（写时复制只读快照保证回调内安全增删订阅且无堆拷贝）
    template <typename TEvent>
    void Publish(const TEvent& event) const {
        if (m_totalSubscribers.load(std::memory_order_acquire) == 0) return;

        std::shared_ptr<const std::vector<Entry>> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::size_t typeId = detail::EventTypeId<TEvent>();
            if (typeId < m_slots.size()) {
                snapshot = m_slots[typeId];
            }
        }
        if (!snapshot) return;
        for (const auto& entry : *snapshot) {
            entry.callback(&event);
        }
    }

    /// 批量发布同类型事件，仅加锁获取一次快照
    template <typename TEvent>
    void PublishBatch(const std::vector<TEvent>& events) const {
        if (events.empty() || m_totalSubscribers.load(std::memory_order_acquire) == 0) return;

        std::shared_ptr<const std::vector<Entry>> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::size_t typeId = detail::EventTypeId<TEvent>();
            if (typeId < m_slots.size()) {
                snapshot = m_slots[typeId];
            }
        }
        if (!snapshot) return;
        for (const auto& event : events) {
            for (const auto& entry : *snapshot) {
                entry.callback(&event);
            }
        }
    }

    /// 清空全部订阅
    void Clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_slots.clear();
        m_totalSubscribers.store(0, std::memory_order_release);
    }

private:
    struct Entry {
        EventSubscriptionId id = 0;
        std::function<void(const void*)> callback;
    };

    mutable std::mutex m_mutex;
    std::uint64_t m_nextId = 1;
    std::atomic<std::size_t> m_totalSubscribers{0};
    std::vector<std::shared_ptr<const std::vector<Entry>>> m_slots;
};

} // namespace vipterra
