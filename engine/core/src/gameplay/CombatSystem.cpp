/**
 * @file CombatSystem.cpp
 * @brief 通用 ARPG / 沙盒战斗、属性、状态效果与元素/标签反应矩阵实现
 */

#include "vipterra/gameplay/CombatSystem.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>

namespace vipterra {
namespace {

inline float NextCombatRand01(std::uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<float>(state & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

} // namespace

float AttributeSetComponent::GetValue(const std::string& name, float fallback) const {
    auto it = baseValues.find(name);
    if (it == baseValues.end() && modifiers.empty()) return fallback;
    float base = (it != baseValues.end()) ? it->second : fallback;
    float addSum = 0.0f;
    float mulSum = 0.0f;
    for (const auto& m : modifiers) {
        if (m.attributeName == name) {
            addSum += m.addValue;
            mulSum += m.mulPercent;
        }
    }
    return (base + addSum) * std::max(0.0f, 1.0f + mulSum);
}

void AttributeSetComponent::AddModifier(AttributeModifier mod) {
    modifiers.push_back(std::move(mod));
}

void AttributeSetComponent::RemoveModifiersBySource(const std::string& sourceId) {
    modifiers.erase(
        std::remove_if(modifiers.begin(), modifiers.end(),
                       [&](const AttributeModifier& m) { return m.sourceId == sourceId; }),
        modifiers.end()
    );
}

std::string CombatSystem::MakeReactionKey(const std::string& aura, const std::string& trigger) {
    return aura + "->" + trigger;
}

void CombatSystem::RegisterReaction(TagReactionDef def) {
    if (def.auraTag.empty() || def.triggerTag.empty()) return;
    m_reactions[MakeReactionKey(def.auraTag, def.triggerTag)] = std::move(def);
}

void CombatSystem::ClearReactions() {
    m_reactions.clear();
}

std::string CombatSystem::ApplyStatusEffect(
    World& world,
    Entity target,
    const StatusEffectInstance& effect,
    EventBus* eventBus,
    float* outBonusDamage
) {
    if (!world.IsAlive(target)) return {};
    auto& sec = world.GetOrAddComponent<StatusEffectComponent>(target);

    // 1. 先检查新施加标签是否与现有附着构成元素/状态反应
    if (!effect.tag.empty()) {
        for (auto it = sec.effects.begin(); it != sec.effects.end(); ++it) {
            if (it->tag.empty() || it->tag == effect.tag) continue;
            const std::string key = MakeReactionKey(it->tag, effect.tag);
            auto rIt = m_reactions.find(key);
            if (rIt == m_reactions.end()) continue;

            const TagReactionDef& rDef = rIt->second;
            const std::string icdKey = "rx:" + rDef.name;
            if (auto icdIt = sec.icdTimers.find(icdKey); icdIt != sec.icdTimers.end() && icdIt->second > 0.0f) {
                continue;
            }

            // 触发反应：消耗附着能量、记录 ICD、发布事件
            sec.icdTimers[icdKey] = rDef.icdSeconds;
            it->gaugeUnits -= rDef.auraGaugeCost;
            const std::string auraUsed = it->tag;
            if (it->gaugeUnits <= 0.0f) {
                if (auto* attr = world.GetComponent<AttributeSetComponent>(target)) {
                    attr->RemoveModifiersBySource("status:" + it->id);
                }
                sec.effects.erase(it);
            }

            if (outBonusDamage) *outBonusDamage = rDef.bonusFlatDamage;
            if (eventBus) {
                eventBus->Publish(TagReactionEvent{
                    target, effect.sourceEntity, rDef.name, auraUsed, effect.tag, rDef.bonusFlatDamage
                });
            }
            if (!rDef.applyResultTag.empty() && rDef.resultDuration > 0.0f) {
                StatusEffectInstance resEff;
                resEff.id = rDef.name + "_" + rDef.applyResultTag;
                resEff.tag = rDef.applyResultTag;
                resEff.duration = rDef.resultDuration;
                resEff.remaining = rDef.resultDuration;
                resEff.gaugeUnits = 1.0f;
                sec.effects.push_back(std::move(resEff));
            }
            if (rDef.consumeTrigger) {
                return rDef.name;
            }
            break;
        }
    }

    // 2. 刷新或堆叠状态效果
    for (auto& existing : sec.effects) {
        if (existing.id == effect.id) {
            existing.remaining = std::max(existing.remaining, effect.duration);
            existing.stacks = std::min(existing.maxStacks, existing.stacks + effect.stacks);
            existing.gaugeUnits = std::max(existing.gaugeUnits, effect.gaugeUnits);
            return {};
        }
    }

    StatusEffectInstance copy = effect;
    if (copy.remaining <= 0.0f) copy.remaining = copy.duration;
    if (auto* attr = world.GetComponent<AttributeSetComponent>(target)) {
        for (auto m : copy.modifiers) {
            m.sourceId = "status:" + copy.id;
            attr->AddModifier(std::move(m));
        }
    }
    sec.effects.push_back(std::move(copy));
    return {};
}

DamageEvent CombatSystem::ApplyDamage(
    World& world,
    const DamageRequest& req,
    PhysicsWorld* physics,
    EventBus* eventBus
) {
    DamageEvent ev;
    ev.target = req.target;
    ev.attacker = req.attacker;
    ev.rawDamage = req.rawDamage;
    ev.elementTag = req.elementTag;
    if (!world.IsAlive(req.target)) return ev;

    auto* attr = world.GetComponent<AttributeSetComponent>(req.target);
    if (attr && attr->invulnerableTimer > 0.0f && !req.ignoreInvulnerable) {
        return ev;
    }

    // 1. 若携带元素/属性标签，尝试先触发标签反应获取增幅倍率与附加伤害
    float reactionMult = 1.0f;
    float reactionBonus = 0.0f;
    if (!req.elementTag.empty() && req.elementTag != "Physical") {
        StatusEffectInstance probe;
        probe.id = "elem_" + req.elementTag;
        probe.tag = req.elementTag;
        probe.duration = 8.0f;
        probe.remaining = 8.0f;
        probe.gaugeUnits = req.gaugeUnits;
        probe.sourceEntity = req.attacker;

        // 预先查表确认是否有倍率增幅反应
        if (const auto* sec = world.GetComponent<StatusEffectComponent>(req.target)) {
            for (const auto& existing : sec->effects) {
                auto rIt = m_reactions.find(MakeReactionKey(existing.tag, req.elementTag));
                if (rIt != m_reactions.end()) {
                    const std::string icdKey = "rx:" + rIt->second.name;
                    auto icdIt = sec->icdTimers.find(icdKey);
                    if (icdIt == sec->icdTimers.end() || icdIt->second <= 0.0f) {
                        reactionMult = rIt->second.damageMultiplier;
                        break;
                    }
                }
            }
        }
        ev.reactionTriggered = ApplyStatusEffect(world, req.target, probe, eventBus, &reactionBonus);
    }

    // 2. 暴击与防御/护甲减免
    float critRate = req.critRateOverride;
    float critDmg = req.critDamageMult;
    if (critRate < 0.0f && world.IsAlive(req.attacker)) {
        if (const auto* attAttr = world.GetComponent<AttributeSetComponent>(req.attacker)) {
            critRate = attAttr->GetValue("CritRate", 0.05f);
            critDmg = attAttr->GetValue("CritDmg", 1.5f);
        }
    }
    if (critRate > 0.0f && NextCombatRand01(m_rngState) < std::clamp(critRate, 0.0f, 1.0f)) {
        ev.isCrit = true;
    }

    float dmg = req.rawDamage * reactionMult * (ev.isCrit ? std::max(1.0f, critDmg) : 1.0f) + reactionBonus;
    if (attr && !req.ignoreDefense) {
        const float def = std::max(0.0f, attr->GetValue("DEF", 0.0f));
        const float reduction = 100.0f / (100.0f + def);
        dmg *= reduction;
    }
    dmg = std::max(0.0f, dmg);

    // 3. 护盾吸收与扣血
    if (attr) {
        if (attr->shieldAmount > 0.0f) {
            const float absorbed = std::min(attr->shieldAmount, dmg);
            attr->shieldAmount -= absorbed;
            dmg -= absorbed;
            ev.absorbedByShield = absorbed;
        }
        const float curHp = attr->GetBase("HP", 100.0f);
        const float nextHp = std::max(0.0f, curHp - dmg);
        attr->SetBase("HP", nextHp);
        ev.killed = (curHp > 0.0f && nextHp <= 0.0f);
    }
    ev.finalDamage = dmg;

    // 4. 顿帧与击退
    if (req.hitstopSeconds > 0.0f) {
        if (auto* anim = world.GetComponent<AnimatorComponent>(req.target)) {
            anim->hitstopTimer = std::max(anim->hitstopTimer, req.hitstopSeconds);
        }
        if (world.IsAlive(req.attacker)) {
            if (auto* attAnim = world.GetComponent<AnimatorComponent>(req.attacker)) {
                attAnim->hitstopTimer = std::max(attAnim->hitstopTimer, req.hitstopSeconds);
            }
        }
    }
    if (physics && glm::length2(req.knockbackImpulse) > 1e-6f) {
        if (world.HasComponent<CharacterControllerComponent>(req.target)) {
            physics->ApplyCharacterKnockback(world, req.target, req.knockbackImpulse);
        } else if (world.HasComponent<RigidBodyComponent>(req.target)) {
            physics->AddImpulse(req.target, req.knockbackImpulse);
        }
    }

    if (eventBus) {
        eventBus->Publish(ev);
    }
    return ev;
}

void CombatSystem::Update(World& world, float deltaTime, EventBus* eventBus) {
    if (deltaTime <= 0.0f) return;

    for (Entity e : world.View<AttributeSetComponent>()) {
        auto* attr = world.GetComponent<AttributeSetComponent>(e);
        if (attr->invulnerableTimer > 0.0f) {
            attr->invulnerableTimer = std::max(0.0f, attr->invulnerableTimer - deltaTime);
        }
        for (auto it = attr->modifiers.begin(); it != attr->modifiers.end(); ) {
            if (it->remainingTime >= 0.0f) {
                it->remainingTime -= deltaTime;
                if (it->remainingTime <= 0.0f) {
                    it = attr->modifiers.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }

    for (Entity e : world.View<StatusEffectComponent>()) {
        auto* sec = world.GetComponent<StatusEffectComponent>(e);
        for (auto& kv : sec->icdTimers) {
            kv.second = std::max(0.0f, kv.second - deltaTime);
        }
        for (auto it = sec->effects.begin(); it != sec->effects.end(); ) {
            it->remaining -= deltaTime;
            if (it->tickInterval > 0.0f && it->tickDamage > 0.0f) {
                it->tickTimer += deltaTime;
                while (it->tickTimer >= it->tickInterval) {
                    it->tickTimer -= it->tickInterval;
                    DamageRequest dot;
                    dot.target = e;
                    dot.attacker = it->sourceEntity;
                    dot.rawDamage = it->tickDamage * static_cast<float>(it->stacks);
                    dot.ignoreDefense = true;
                    dot.ignoreInvulnerable = true;
                    ApplyDamage(world, dot, nullptr, eventBus);
                }
            }
            if (it->remaining <= 0.0f) {
                if (auto* attr = world.GetComponent<AttributeSetComponent>(e)) {
                    attr->RemoveModifiersBySource("status:" + it->id);
                }
                it = sec->effects.erase(it);
            } else {
                ++it;
            }
        }
    }
}

} // namespace vipterra
