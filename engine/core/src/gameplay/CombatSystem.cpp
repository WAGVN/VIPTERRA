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

inline std::uint64_t HashStrPair64(const std::string& a, const std::string& b) noexcept {
    constexpr std::uint64_t kOffset = 14695981039346656037ULL;
    constexpr std::uint64_t kPrime = 1099511628211ULL;
    std::uint64_t h = kOffset;
    for (unsigned char c : a) {
        h ^= static_cast<std::uint64_t>(c);
        h *= kPrime;
    }
    h ^= 0x1FULL;
    h *= kPrime;
    for (unsigned char c : b) {
        h ^= static_cast<std::uint64_t>(c);
        h *= kPrime;
    }
    return h;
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

std::uint64_t CombatSystem::MakeReactionKey(const std::string& aura, const std::string& trigger) noexcept {
    return HashStrPair64(aura, trigger);
}

void CombatSystem::RegisterReaction(TagReactionDef def) {
    if (def.auraTag.empty() || def.triggerTag.empty()) return;
    const std::uint64_t key = MakeReactionKey(def.auraTag, def.triggerTag);
    m_reactions[key] = std::move(def);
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
    return ApplyStatusEffectInternal(world, target, effect, eventBus, outBonusDamage, nullptr);
}

std::string CombatSystem::ApplyStatusEffectInternal(
    World& world,
    Entity target,
    const StatusEffectInstance& effect,
    EventBus* eventBus,
    float* outBonusDamage,
    float* outMultiplier
) {
    if (!world.IsAlive(target)) return {};
    auto* sec = &world.GetOrAddComponent<StatusEffectComponent>(target);

    // 1. 检查新施加标签是否与现有附着构成元素/状态反应（先值拷贝定义，Publish 后重验实体与组件指针）
    std::string triggeredName;
    if (!effect.tag.empty() && !m_reactions.empty()) {
        for (auto it = sec->effects.begin(); it != sec->effects.end(); ++it) {
            if (it->tag.empty() || it->tag == effect.tag) continue;
            const std::uint64_t key = MakeReactionKey(it->tag, effect.tag);
            auto rIt = m_reactions.find(key);
            if (rIt == m_reactions.end()) continue;

            const TagReactionDef rDef = rIt->second;
            if (rDef.auraTag != it->tag || rDef.triggerTag != effect.tag) continue;

            if (auto icdIt = sec->icdTimers.find(rDef.name); icdIt != sec->icdTimers.end() && icdIt->second > 0.0f) {
                continue;
            }

            sec->icdTimers[rDef.name] = rDef.icdSeconds;
            it->gaugeUnits -= rDef.auraGaugeCost;
            const std::string auraUsed = it->tag;
            if (it->gaugeUnits <= 0.0f) {
                if (auto* attr = world.GetComponent<AttributeSetComponent>(target)) {
                    attr->RemoveModifiersBySource("status:" + it->id);
                }
                sec->effects.erase(it);
            }

            if (outBonusDamage) *outBonusDamage = rDef.bonusFlatDamage;
            if (outMultiplier) *outMultiplier = rDef.damageMultiplier;
            triggeredName = rDef.name;
            if (eventBus) {
                eventBus->Publish(TagReactionEvent{
                    target, effect.sourceEntity, rDef.name, auraUsed, effect.tag, rDef.bonusFlatDamage
                });
                if (!world.IsAlive(target)) return triggeredName;
                sec = world.GetComponent<StatusEffectComponent>(target);
                if (!sec) return triggeredName;
            }
            if (!rDef.applyResultTag.empty() && rDef.resultDuration > 0.0f) {
                const std::string resId = rDef.name + "_" + rDef.applyResultTag;
                bool refreshed = false;
                for (auto& existing : sec->effects) {
                    if (existing.id == resId) {
                        existing.duration = std::max(existing.duration, rDef.resultDuration);
                        existing.remaining = std::max(existing.remaining, rDef.resultDuration);
                        existing.gaugeUnits = std::max(existing.gaugeUnits, 1.0f);
                        refreshed = true;
                        break;
                    }
                }
                if (!refreshed) {
                    StatusEffectInstance resEff;
                    resEff.id = resId;
                    resEff.tag = rDef.applyResultTag;
                    resEff.duration = rDef.resultDuration;
                    resEff.remaining = rDef.resultDuration;
                    resEff.gaugeUnits = 1.0f;
                    sec->effects.push_back(std::move(resEff));
                }
            }
            if (rDef.consumeTrigger) {
                return triggeredName;
            }
            break;
        }
    }

    // 2. 刷新或堆叠状态效果
    for (auto& existing : sec->effects) {
        if (existing.id == effect.id) {
            existing.remaining = std::max(existing.remaining, effect.duration);
            existing.stacks = std::min(existing.maxStacks, existing.stacks + effect.stacks);
            existing.gaugeUnits = std::max(existing.gaugeUnits, effect.gaugeUnits);
            return triggeredName;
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
    sec->effects.push_back(std::move(copy));
    return triggeredName;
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
    const float safeRawDamage = (std::isfinite(req.rawDamage) && req.rawDamage > 0.0f) ? req.rawDamage : 0.0f;
    ev.rawDamage = safeRawDamage;
    ev.elementTag = req.elementTag;
    if (!world.IsAlive(req.target)) return ev;

    auto* attr = world.GetComponent<AttributeSetComponent>(req.target);
    if (attr && attr->invulnerableTimer > 0.0f && !req.ignoreInvulnerable) {
        return ev;
    }

    // 1. 单次触发元素/标签反应并同步取回增幅倍率与附加伤害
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
        ev.reactionTriggered = ApplyStatusEffectInternal(
            world, req.target, probe, eventBus, &reactionBonus, &reactionMult
        );
        if (!world.IsAlive(req.target)) return ev;
        attr = world.GetComponent<AttributeSetComponent>(req.target);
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

    const float safeMult = std::isfinite(reactionMult) ? std::max(0.0f, reactionMult) : 1.0f;
    const float safeBonus = std::isfinite(reactionBonus) ? std::max(0.0f, reactionBonus) : 0.0f;
    float dmg = safeRawDamage * safeMult * (ev.isCrit ? std::max(1.0f, critDmg) : 1.0f) + safeBonus;
    if (attr && !req.ignoreDefense) {
        const float def = std::max(0.0f, attr->GetValue("DEF", 0.0f));
        const float reduction = 100.0f / (100.0f + def);
        dmg *= reduction;
    }
    dmg = std::isfinite(dmg) ? std::max(0.0f, dmg) : 0.0f;

    // 3. 护盾吸收与扣血
    if (attr) {
        if (!std::isfinite(attr->shieldAmount) || attr->shieldAmount < 0.0f) {
            attr->shieldAmount = 0.0f;
        }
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
    if (!std::isfinite(deltaTime) || deltaTime <= 0.0f) return;

    if (auto* attrPool = world.GetPool<AttributeSetComponent>()) {
        const auto& entities = attrPool->Entities();
        auto& attrs = attrPool->Data();
        for (std::size_t i = 0; i < entities.size(); ++i) {
            if (!world.IsAlive(entities[i])) continue;
            auto& attr = attrs[i];
            if (attr.invulnerableTimer > 0.0f) {
                attr.invulnerableTimer = std::max(0.0f, attr.invulnerableTimer - deltaTime);
            }
            for (auto it = attr.modifiers.begin(); it != attr.modifiers.end(); ) {
                if (it->remainingTime >= 0.0f) {
                    it->remainingTime -= deltaTime;
                    if (it->remainingTime <= 0.0f) {
                        it = attr.modifiers.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }
    }

    if (auto* secPool = world.GetPool<StatusEffectComponent>()) {
        const std::vector<Entity> entities = secPool->Entities();
        std::vector<DamageRequest> pendingDots;
        for (Entity e : entities) {
            if (!world.IsAlive(e)) continue;
            auto* sec = world.GetComponent<StatusEffectComponent>(e);
            if (!sec) continue;
            for (auto it = sec->icdTimers.begin(); it != sec->icdTimers.end(); ) {
                it->second -= deltaTime;
                if (it->second <= 0.0f) {
                    it = sec->icdTimers.erase(it);
                } else {
                    ++it;
                }
            }
            pendingDots.clear();
            for (auto it = sec->effects.begin(); it != sec->effects.end(); ) {
                it->remaining -= deltaTime;
                if (it->tickInterval > 0.0f && it->tickDamage > 0.0f) {
                    const float interval = std::max(0.01f, it->tickInterval);
                    it->tickTimer += deltaTime;
                    int ticks = 0;
                    while (it->tickTimer >= interval && ticks < 8) {
                        it->tickTimer -= interval;
                        ++ticks;
                        DamageRequest dot;
                        dot.target = e;
                        dot.attacker = it->sourceEntity;
                        dot.rawDamage = it->tickDamage * static_cast<float>(std::max(1, it->stacks));
                        dot.ignoreDefense = true;
                        dot.ignoreInvulnerable = true;
                        pendingDots.push_back(dot);
                    }
                    if (it->tickTimer >= interval) {
                        it->tickTimer = std::fmod(it->tickTimer, interval);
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
            for (const DamageRequest& dot : pendingDots) {
                if (!world.IsAlive(e)) break;
                ApplyDamage(world, dot, nullptr, eventBus);
            }
        }
    }
}

} // namespace vipterra
