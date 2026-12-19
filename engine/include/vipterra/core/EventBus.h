#pragma once
/**
 * @file EventBus.h
 * @brief 类型安全的轻量级发布-订阅事件总线
 * @details 用于物理碰撞、窗口调整、场景切换等跨子系统解耦通信
 */

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace vipterra {

using EventSubscriptionId = std::uint64_t;

class EventBus {
public:
    /// 订阅指定类型事件，返回订阅 ID 用于精准取消
    template <typename TEvent>
    EventSubscriptionId Subscribe(std::function<void(const TEvent&)> handler) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::type_index key(typeid(TEvent));
        const EventSubscriptionId id = m_nextId++;
        m_handlers[key].push_back({
            id,
            [fn = std::move(handler)](const void* evt) {
                fn(*static_cast<const TEvent*>(evt));
            }
        });
        return id;
    }

    /// 取消订阅
    template <typename TEvent>
    void Unsubscribe(EventSubscriptionId id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::type_index key(typeid(TEvent));
        auto it = m_handlers.find(key);
        if (it == m_handlers.end()) return;
        auto& list = it->second;
        list.erase(
            std::remove_if(list.begin(), list.end(), [id](const Entry& e) { return e.id == id; }),
            list.end()
        );
    }

    /// 同步发布事件（复制回调列表后再调用，避免回调内增删订阅导致迭代器失效）
    template <typename TEvent>
    void Publish(const TEvent& event) const {
        std::vector<Entry> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::type_index key(typeid(TEvent));
            auto it = m_handlers.find(key);
            if (it == m_handlers.end()) return;
            snapshot = it->second;
        }
        for (const auto& entry : snapshot) {
            entry.callback(&event);
        }
    }

    /// 清空全部订阅
    void Clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_handlers.clear();
    }

private:
    struct Entry {
        EventSubscriptionId id = 0;
        std::function<void(const void*)> callback;
    };

    mutable std::mutex m_mutex;
    std::uint64_t m_nextId = 1;
    std::unordered_map<std::type_index, std::vector<Entry>> m_handlers;
};

} // namespace vipterra
