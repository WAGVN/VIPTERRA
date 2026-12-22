#pragma once
/**
 * @file AiSystem.h
 * @brief 通用模块化 AI 决策框架（黑板 Blackboard + 行为树 BehaviorTree + 视听感知/仇恨/牵引/日程）
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace vipterra {

using BlackboardValue = std::variant<float, int, bool, std::string, Vec3, Entity>;

/// AI 记忆黑板（线程安全设计留于主线程，支持泛型读写）
class Blackboard {
public:
    template <typename T>
    void Set(const std::string& key, T value) {
        m_data[key] = BlackboardValue(std::move(value));
    }

    template <typename T>
    T Get(const std::string& key, const T& fallback = T{}) const {
        auto it = m_data.find(key);
        if (it == m_data.end()) return fallback;
        if (const auto* ptr = std::get_if<T>(&it->second)) return *ptr;
        return fallback;
    }

    bool Has(const std::string& key) const { return m_data.find(key) != m_data.end(); }
    void Remove(const std::string& key) { m_data.erase(key); }
    void Clear() { m_data.clear(); }

private:
    std::unordered_map<std::string, BlackboardValue> m_data;
};

enum class BtStatus : std::uint8_t {
    Success = 0,
    Failure = 1,
    Running = 2
};

class BtNode {
public:
    virtual ~BtNode() = default;
    virtual BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) = 0;
    virtual void Reset() {}
};

class BtSequence : public BtNode {
public:
    explicit BtSequence(std::vector<std::shared_ptr<BtNode>> children = {}) : m_children(std::move(children)) {}
    void AddChild(std::shared_ptr<BtNode> node) { m_children.push_back(std::move(node)); }
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset() override;
private:
    std::vector<std::shared_ptr<BtNode>> m_children;
    std::size_t m_cursor = 0;
};

class BtSelector : public BtNode {
public:
    explicit BtSelector(std::vector<std::shared_ptr<BtNode>> children = {}) : m_children(std::move(children)) {}
    void AddChild(std::shared_ptr<BtNode> node) { m_children.push_back(std::move(node)); }
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset() override;
private:
    std::vector<std::shared_ptr<BtNode>> m_children;
    std::size_t m_cursor = 0;
};

class BtInverter : public BtNode {
public:
    explicit BtInverter(std::shared_ptr<BtNode> child) : m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
private:
    std::shared_ptr<BtNode> m_child;
};

class BtCooldown : public BtNode {
public:
    BtCooldown(float cooldownSec, std::shared_ptr<BtNode> child)
        : m_cooldownSec(cooldownSec), m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
private:
    float m_cooldownSec = 1.0f;
    float m_remaining = 0.0f;
    std::shared_ptr<BtNode> m_child;
};

class BtCondition : public BtNode {
public:
    using Fn = std::function<bool(World&, Entity, Blackboard&)>;
    explicit BtCondition(Fn fn) : m_fn(std::move(fn)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float) override {
        return (m_fn && m_fn(world, self, bb)) ? BtStatus::Success : BtStatus::Failure;
    }
private:
    Fn m_fn;
};

class BtAction : public BtNode {
public:
    using Fn = std::function<BtStatus(World&, Entity, Blackboard&, float)>;
    explicit BtAction(Fn fn) : m_fn(std::move(fn)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override {
        return m_fn ? m_fn(world, self, bb, deltaTime) : BtStatus::Failure;
    }
private:
    Fn m_fn;
};

/// AI 感知、仇恨表、牵引与日程组件
struct AiPerceptionComponent {
    float sightRange = 18.0f;
    float sightFovDeg = 120.0f;
    float hearingRange = 8.0f;
    float leashDistance = 30.0f;
    Vec3 homePosition{0.0f};
    bool hasHome = false;
    std::string targetTag = "Player";
    std::string activeScheduleRole;
    std::string currentScheduleActivity;

    std::unordered_map<std::uint64_t, float> threatTable;
    std::vector<Entity> visibleEntities;
    Entity primaryTarget = Entity::Null();
    bool outOfLeash = false;

    void AddThreat(Entity source, float amount) {
        if (source.IsNull()) return;
        threatTable[source.Pack()] += amount;
    }

    Entity GetHighestThreatTarget(const World& world) const {
        Entity best = Entity::Null();
        float bestVal = 0.0f;
        for (const auto& kv : threatTable) {
            const Entity e = Entity::Unpack(kv.first);
            if (world.IsAlive(e) && kv.second > bestVal) {
                bestVal = kv.second;
                best = e;
            }
        }
        return best;
    }
};

/// 日程活动条目（用于 MC 村民 Brain 日程与 NPC 昼夜作息）
struct AiScheduleEntry {
    float startTime01 = 0.0f;
    float endTime01 = 1.0f;
    std::string activity;
};

class AiSystem {
public:
    void RegisterSchedule(const std::string& role, std::vector<AiScheduleEntry> entries);
    std::string QueryScheduleActivity(const std::string& role, float timeOfDay01) const;

    void AttachBehaviorTree(Entity entity, std::shared_ptr<BtNode> root);
    void DetachBehaviorTree(Entity entity);
    Blackboard& GetBlackboard(Entity entity);

    /// 每帧更新感知视锥、仇恨衰减、领地牵引与行为树执行
    void Update(World& world, float deltaTime, float timeOfDay01 = 0.25f);
    void Clear();

private:
    struct AgentRuntime {
        Blackboard blackboard;
        std::shared_ptr<BtNode> root;
    };

    std::unordered_map<std::uint64_t, AgentRuntime> m_agents;
    std::unordered_map<std::string, std::vector<AiScheduleEntry>> m_schedules;
};

} // namespace vipterra
