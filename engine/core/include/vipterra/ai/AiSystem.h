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

class PhysicsWorld;
class BtNode;

using BlackboardValue = std::variant<float, int, bool, std::string, Vec3, Entity>;

/// 行为树节点每实体运行期状态（消除共享节点上的可变游标/冷却互相踩踏）
struct BtRuntimeState {
    struct NodeMem {
        const BtNode* node = nullptr;
        std::size_t cursor = 0;
        double readyAtTime = -1.0;
        float fallbackRemaining = 0.0f;
        std::uint32_t counter = 0;
        float timer = 0.0f;
    };

    double elapsedTime = 0.0;
    bool drivenByAiSystem = false;
    std::vector<NodeMem> slots;

    NodeMem& GetOrCreate(const BtNode* n) {
        for (auto& s : slots) {
            if (s.node == n) return s;
        }
        slots.push_back({n, 0u, -1.0, 0.0f});
        return slots.back();
    }

    void ResetNode(const BtNode* n) {
        for (auto& s : slots) {
            if (s.node == n) {
                s.cursor = 0u;
                s.readyAtTime = -1.0;
                s.fallbackRemaining = 0.0f;
                s.counter = 0u;
                s.timer = 0.0f;
                return;
            }
        }
    }

    void Clear() {
        elapsedTime = 0.0;
        drivenByAiSystem = false;
        slots.clear();
    }
};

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
    void Clear() { m_data.clear(); m_btState.Clear(); }

    void ShiftOrigin(const Vec3& shiftDelta) {
        for (auto& kv : m_data) {
            if (auto* v = std::get_if<Vec3>(&kv.second)) {
                *v -= shiftDelta;
            }
        }
    }

    BtRuntimeState& GetBtState() noexcept { return m_btState; }
    const BtRuntimeState& GetBtState() const noexcept { return m_btState; }

private:
    std::unordered_map<std::string, BlackboardValue> m_data;
    BtRuntimeState m_btState;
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
    virtual void Reset(Blackboard& bb) const { bb.GetBtState().ResetNode(this); }
};

class BtSequence : public BtNode {
public:
    explicit BtSequence(std::vector<std::shared_ptr<BtNode>> children = {}) : m_children(std::move(children)) {}
    void AddChild(std::shared_ptr<BtNode> node) { m_children.push_back(std::move(node)); }
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    std::vector<std::shared_ptr<BtNode>> m_children;
};

class BtSelector : public BtNode {
public:
    explicit BtSelector(std::vector<std::shared_ptr<BtNode>> children = {}) : m_children(std::move(children)) {}
    void AddChild(std::shared_ptr<BtNode> node) { m_children.push_back(std::move(node)); }
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    std::vector<std::shared_ptr<BtNode>> m_children;
};

class BtInverter : public BtNode {
public:
    explicit BtInverter(std::shared_ptr<BtNode> child) : m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    std::shared_ptr<BtNode> m_child;
};

class BtCooldown : public BtNode {
public:
    BtCooldown(float cooldownSec, std::shared_ptr<BtNode> child)
        : m_cooldownSec(cooldownSec), m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    float m_cooldownSec = 1.0f;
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

/// 并行组合节点（RequireAll 全部成功才成功；RequireOne 任一成功即成功）
class BtParallel : public BtNode {
public:
    enum class Policy : std::uint8_t { RequireAll = 0, RequireOne = 1 };
    explicit BtParallel(Policy policy = Policy::RequireAll, std::vector<std::shared_ptr<BtNode>> children = {})
        : m_policy(policy), m_children(std::move(children)) {}
    void AddChild(std::shared_ptr<BtNode> node) { m_children.push_back(std::move(node)); }
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    Policy m_policy = Policy::RequireAll;
    std::vector<std::shared_ptr<BtNode>> m_children;
};

/// 重复装饰器节点（repeatCount == 0 表示无限重复直至失败）
class BtRepeater : public BtNode {
public:
    BtRepeater(std::uint32_t repeatCount, std::shared_ptr<BtNode> child)
        : m_repeatCount(repeatCount), m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    std::uint32_t m_repeatCount = 1u;
    std::shared_ptr<BtNode> m_child;
};

/// 超时装饰器节点（子节点连续 Running 超过 timeoutSec 秒则返回 Failure）
class BtTimeout : public BtNode {
public:
    BtTimeout(float timeoutSec, std::shared_ptr<BtNode> child)
        : m_timeoutSec(timeoutSec), m_child(std::move(child)) {}
    BtStatus Tick(World& world, Entity self, Blackboard& bb, float deltaTime) override;
    void Reset(Blackboard& bb) const override;
private:
    float m_timeoutSec = 1.0f;
    std::shared_ptr<BtNode> m_child;
};

/// AI 感知、仇恨表、牵引与日程组件
struct AiPerceptionComponent {
    float sightRange = 18.0f;
    float sightFovDeg = 120.0f;
    float hearingRange = 8.0f;
    float leashDistance = 30.0f;
    Vec3 homePosition{0.0f};
    bool hasHome = false;
    bool requireLineOfSight = false;
    std::string targetTag = "Player";
    std::string activeScheduleRole;
    std::string currentScheduleActivity;
    float perceptionInterval = 0.0f; // >0 时按固定间隔分帧感知扫描（0=每帧全扫）
    float perceptionAccum = 0.0f;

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
    void AppendScheduleEntry(const std::string& role, AiScheduleEntry entry);
    std::string QueryScheduleActivity(const std::string& role, float timeOfDay01) const;

    void AttachBehaviorTree(Entity entity, std::shared_ptr<BtNode> root);
    void DetachBehaviorTree(Entity entity);
    Blackboard& GetBlackboard(Entity entity);

    /// 发射声音刺激事件（在 hearingRange 与 radius 交集内的 AI 将警觉并记录 lastHeardPos）
    void EmitSoundStimulus(const Vec3& worldPos, float radius, Entity source = Entity::Null());

    /// 每帧更新增量空间索引、视听感知（含可选物理视线遮挡）、仇恨衰减、领地牵引与行为树执行
    void Update(World& world, float deltaTime, float timeOfDay01 = 0.25f, const PhysicsWorld* physics = nullptr);
    void ShiftOrigin(World& world, const Vec3& shiftDelta);
    void Clear();

private:
    struct AgentRuntime {
        Blackboard blackboard;
        std::shared_ptr<BtNode> root;
    };

    struct SoundStimulus {
        Vec3 pos{0.0f};
        float radius = 10.0f;
        Entity source = Entity::Null();
    };

    struct SpatialEntry {
        Entity entity = Entity::Null();
        Vec3 pos{0.0f};
        std::string tag;
        std::uint64_t cellKey = 0;
    };

    std::unordered_map<std::uint64_t, AgentRuntime> m_agents;
    std::unordered_map<std::string, std::vector<AiScheduleEntry>> m_schedules;
    std::vector<SoundStimulus> m_soundStimuli;
    std::unordered_map<std::uint64_t, SpatialEntry> m_spatialEntries;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> m_spatialCells;
    std::vector<std::uint64_t> m_agentKeyScratch;
};

} // namespace vipterra
