#pragma once
/**
 * @file CombatSystem.h
 * @brief 通用 ARPG / 沙盒战斗、属性、状态效果与元素/标签反应矩阵系统
 */

#include "vipterra/core/EventBus.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

class PhysicsWorld;

/// 属性修饰器（用于装备、圣遗物、药水、附魔与元素共鸣加成）
struct AttributeModifier {
    std::string sourceId;
    std::string attributeName;
    float addValue = 0.0f;
    float mulPercent = 0.0f; // 0.25 表示 +25%
    float remainingTime = -1.0f; // < 0 表示永久直到主动移除
};

/// 通用实体属性集组件（HP/ATK/DEF/Stamina/Energy/CritRate/Hunger/Armor 等）
struct AttributeSetComponent {
    std::unordered_map<std::string, float> baseValues;
    std::vector<AttributeModifier> modifiers;
    float shieldAmount = 0.0f;
    float invulnerableTimer = 0.0f;

    void SetBase(const std::string& name, float value) { baseValues[name] = value; }
    float GetBase(const std::string& name, float fallback = 0.0f) const {
        auto it = baseValues.find(name);
        return (it != baseValues.end()) ? it->second : fallback;
    }
    float GetValue(const std::string& name, float fallback = 0.0f) const;
    void AddModifier(AttributeModifier mod);
    void RemoveModifiersBySource(const std::string& sourceId);
};

/// 状态/元素附着条目（支持层数叠加、元素量衰减、定期跳字与内置属性修饰）
struct StatusEffectInstance {
    std::string id;
    std::string tag; // 例如 "Pyro", "Hydro", "Poison", "Burning"
    float duration = 5.0f;
    float remaining = 5.0f;
    int stacks = 1;
    int maxStacks = 1;
    float gaugeUnits = 1.0f;
    float tickInterval = 0.0f; // > 0 时按间隔触发 tickDamage
    float tickTimer = 0.0f;
    float tickDamage = 0.0f;
    Entity sourceEntity = Entity::Null();
    std::vector<AttributeModifier> modifiers;
};

struct StatusEffectComponent {
    std::vector<StatusEffectInstance> effects;
    std::unordered_map<std::string, float> icdTimers; // 反应/附着内部冷却计时器
};

/// 数据驱动标签反应定义（支持倍率增幅、剧变附加伤害、控制时长与能量消耗）
struct TagReactionDef {
    std::string name;
    std::string auraTag;
    std::string triggerTag;
    float damageMultiplier = 1.0f; // 增幅反应乘区（如蒸发 1.5x / 2.0x）
    float bonusFlatDamage = 0.0f;  // 剧变反应附加伤害
    float auraGaugeCost = 0.5f;
    float icdSeconds = 0.5f;
    std::string applyResultTag;    // 可选：触发后施加新状态（如 Frozen / Stunned）
    float resultDuration = 0.0f;
    bool consumeTrigger = true;
};

/// 伤害请求与结算结果
struct DamageRequest {
    Entity target = Entity::Null();
    Entity attacker = Entity::Null();
    float rawDamage = 10.0f;
    std::string elementTag; // 例如 "Physical", "Pyro", "Hydro", "Magic"
    float gaugeUnits = 1.0f;
    float critRateOverride = -1.0f;
    float critDamageMult = 1.5f;
    bool ignoreDefense = false;
    bool ignoreInvulnerable = false;
    Vec3 knockbackImpulse{0.0f};
    float hitstopSeconds = 0.0f;
};

struct DamageEvent {
    Entity target = Entity::Null();
    Entity attacker = Entity::Null();
    float rawDamage = 0.0f;
    float finalDamage = 0.0f;
    float absorbedByShield = 0.0f;
    bool isCrit = false;
    bool killed = false;
    std::string elementTag;
    std::string reactionTriggered;
};

struct TagReactionEvent {
    Entity target = Entity::Null();
    Entity attacker = Entity::Null();
    std::string reactionName;
    std::string auraTag;
    std::string triggerTag;
    float bonusDamage = 0.0f;
};

class CombatSystem {
public:
    void RegisterReaction(TagReactionDef def);
    void ClearReactions();

    /// 施加带元素/状态标签的效果（同时检测是否触发反应）
    std::string ApplyStatusEffect(
        World& world,
        Entity target,
        const StatusEffectInstance& effect,
        EventBus* eventBus = nullptr,
        float* outBonusDamage = nullptr
    );

    /// 统一伤害结算（无敌帧 -> 元素反应 -> 暴击/防御 -> 护盾吸收 -> 扣血 -> 顿帧与击退）
    DamageEvent ApplyDamage(
        World& world,
        const DamageRequest& req,
        PhysicsWorld* physics = nullptr,
        EventBus* eventBus = nullptr
    );

    /// 每帧推进状态衰减、定期伤害、无敌帧与修饰器有效期
    void Update(World& world, float deltaTime, EventBus* eventBus = nullptr);

private:
    static std::uint64_t MakeReactionKey(const std::string& aura, const std::string& trigger) noexcept;

    std::string ApplyStatusEffectInternal(
        World& world,
        Entity target,
        const StatusEffectInstance& effect,
        EventBus* eventBus,
        float* outBonusDamage,
        float* outMultiplier
    );

    std::unordered_map<std::uint64_t, TagReactionDef> m_reactions;
    std::uint32_t m_rngState = 0x51A7F321u;
};

} // namespace vipterra
