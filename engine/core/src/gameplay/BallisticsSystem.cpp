/**
 * @file BallisticsSystem.cpp
 * @brief 自适应单弦检测物理弹道、投掷物反弹爆炸与安全区缩圈系统实现
 */

#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/ecs/TransformSystem.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

void PlayZoneState::StartShrink(const Vec2& newTargetCenter, float newTargetRadius, float durationSec, float dps) {
    currentRadius = std::max(0.0f, currentRadius);
    startCenter = currentCenter;
    startRadius = currentRadius;
    targetCenter = newTargetCenter;
    targetRadius = std::max(0.0f, newTargetRadius);
    shrinkDuration = std::max(0.1f, durationSec);
    elapsed = 0.0f;
    damagePerSecond = std::max(0.0f, dps);
    active = true;
}

void PlayZoneState::Update(float dt) {
    if (!active || !std::isfinite(dt) || dt <= 0.0f) return;
    if (shrinkDuration <= 1e-4f) {
        elapsed = shrinkDuration;
        currentCenter = targetCenter;
        currentRadius = std::max(0.0f, targetRadius);
        return;
    }
    elapsed = std::min(shrinkDuration, elapsed + dt);
    const float t = std::clamp(elapsed / shrinkDuration, 0.0f, 1.0f);
    currentCenter = glm::mix(startCenter, targetCenter, t);
    currentRadius = std::max(0.0f, startRadius + (targetRadius - startRadius) * t);
}

bool PlayZoneState::IsInside(const Vec3& worldPos) const noexcept {
    const Vec2 d(worldPos.x - currentCenter.x, worldPos.z - currentCenter.y);
    return glm::dot(d, d) <= currentRadius * currentRadius;
}

float PlayZoneState::DistanceToEdge(const Vec3& worldPos) const noexcept {
    const Vec2 d(worldPos.x - currentCenter.x, worldPos.z - currentCenter.y);
    return currentRadius - glm::length(d);
}

float PlayZoneState::ComputeTickDamage(const Vec3& worldPos, float dt) const noexcept {
    if (!active || dt <= 0.0f || IsInside(worldPos)) return 0.0f;
    return damagePerSecond * dt;
}

BallisticsSystem::BallisticsSystem() {
    m_hitboxMultipliers["Head"]  = 2.5f;
    m_hitboxMultipliers["Torso"] = 1.0f;
    m_hitboxMultipliers["Limb"]  = 0.5f;
}

void BallisticsSystem::SetHitboxMultiplier(const std::string& tag, float multiplier) {
    m_hitboxMultipliers[tag] = std::max(0.0f, multiplier);
}

float BallisticsSystem::GetHitboxMultiplier(const std::string& tag) const {
    if (tag.empty()) return 1.0f;
    if (auto it = m_hitboxMultipliers.find(tag); it != m_hitboxMultipliers.end()) {
        return it->second;
    }
    return 1.0f;
}

std::uint32_t BallisticsSystem::SpawnProjectile(const ProjectileDesc& desc) {
    ActiveProjectile p;
    p.id = m_nextId++;
    p.desc = desc;
    p.position = desc.origin;
    const float dLen = glm::length(desc.direction);
    const Vec3 dir = (dLen > 1e-6f) ? (desc.direction / dLen) : Vec3(0.0f, 0.0f, -1.0f);
    p.velocity = dir * std::max(0.0f, desc.muzzleSpeed);
    p.bouncesRemaining = std::max(0, desc.maxBounces);
    m_projectiles.push_back(std::move(p));
    return p.id;
}

void BallisticsSystem::PushHitEvent(ProjectileHitEvent ev, std::vector<ProjectileHitEvent>* deferredPublish) {
    if (m_pendingHits.size() >= kMaxPendingHits) {
        m_pendingHits.pop_front();
        ++m_droppedHitCount;
    }
    if (deferredPublish) {
        deferredPublish->push_back(ev);
    }
    m_pendingHits.push_back(std::move(ev));
}

void BallisticsSystem::TriggerExplosion(
    const ActiveProjectile& proj,
    const Vec3& center,
    World& world,
    PhysicsWorld& physics,
    std::vector<ProjectileHitEvent>* deferredPublish
) {
    const float radius = std::max(0.1f, proj.desc.explosionRadius);
    const std::vector<Entity> nearby = physics.OverlapSphere(center, radius, proj.desc.collisionMask);
    bool publishedAny = false;
    for (Entity target : nearby) {
        if (!world.IsAlive(target) || target == proj.desc.instigator) continue;
        if (const auto* col = world.GetComponent<ColliderComponent>(target); col && col->isTrigger) {
            continue;
        }
        const auto* tf = world.GetComponent<TransformComponent>(target);
        if (!tf) continue;
        const Vec3 tPos = tf->dirty
            ? Vec3(TransformSystem::ComputeWorldMatrix(world, target)[3])
            : tf->GetWorldPosition();
        const Vec3 delta = tPos - center;
        const float dist = glm::length(delta);
        if (dist > radius) continue;

        const float falloff = std::clamp(1.0f - (dist / radius), 0.0f, 1.0f);
        const Vec3 dir = (dist > 1e-4f) ? (delta / dist) : Vec3(0.0f, 1.0f, 0.0f);
        if (proj.desc.explosionImpulse > 0.0f) {
            const Vec3 imp = (dir + Vec3(0.0f, 0.35f, 0.0f)) * (proj.desc.explosionImpulse * falloff);
            if (const auto* cc = world.GetComponent<CharacterControllerComponent>(target)) {
                physics.ApplyCharacterKnockback(world, target, imp / std::max(10.0f, cc->mass));
            } else {
                physics.AddImpulse(target, imp);
            }
        }

        ProjectileHitEvent ev;
        ev.projectileId = proj.id;
        ev.hitEntity = target;
        ev.instigator = proj.desc.instigator;
        ev.hitPoint = center;
        ev.hitNormal = -dir;
        ev.velocity = proj.velocity;
        ev.hitboxTag = "Explosion";
        ev.rawDamage = proj.desc.baseDamage;
        ev.finalDamage = proj.desc.baseDamage * falloff;
        ev.travelDistance = proj.travelDistance;
        ev.exploded = true;
        PushHitEvent(std::move(ev), deferredPublish);
        publishedAny = true;
    }

    if (!publishedAny) {
        ProjectileHitEvent ev;
        ev.projectileId = proj.id;
        ev.instigator = proj.desc.instigator;
        ev.hitPoint = center;
        ev.exploded = true;
        PushHitEvent(std::move(ev), deferredPublish);
    }
}

void BallisticsSystem::Update(World& world, PhysicsWorld& physics, EventBus* eventBus, float deltaTime) {
    m_traces.clear();
    if (!std::isfinite(deltaTime)) return;
    deltaTime = std::clamp(deltaTime, 0.0f, 0.25f);
    m_playZone.Update(deltaTime);
    if (deltaTime <= 0.0f || m_projectiles.empty()) return;

    const Vec3 gravity = physics.GetGravity();
    constexpr float kMaxSubStepDt = 1.0f / 240.0f;
    constexpr float kMaxChordError = 0.01f;
    std::vector<ProjectileHitEvent> framePublish;

    auto resolveImpact = [&](ActiveProjectile& proj, const RaycastHit& hit) -> bool {
        proj.travelDistance += hit.distance;
        if (proj.bouncesRemaining > 0) {
            --proj.bouncesRemaining;
            const float nLen2 = glm::length2(hit.normal);
            const Vec3 n = (nLen2 > 1e-8f) ? (hit.normal / std::sqrt(nLen2)) : Vec3(0.0f, 1.0f, 0.0f);
            proj.position = hit.point + n * 0.02f;
            proj.velocity = glm::reflect(proj.velocity, n) * std::clamp(proj.desc.bounciness, 0.0f, 0.95f);
            return false; // 反弹存活
        }
        if (proj.desc.isExplosive) {
            TriggerExplosion(proj, hit.point, world, physics, eventBus ? &framePublish : nullptr);
        } else {
            const float mult = GetHitboxMultiplier(hit.hitboxTag);
            ProjectileHitEvent ev;
            ev.projectileId = proj.id;
            ev.hitEntity = hit.entity;
            ev.instigator = proj.desc.instigator;
            ev.hitPoint = hit.point;
            ev.hitNormal = hit.normal;
            ev.velocity = proj.velocity;
            ev.hitboxTag = hit.hitboxTag;
            ev.rawDamage = proj.desc.baseDamage;
            ev.finalDamage = proj.desc.baseDamage * mult;
            ev.travelDistance = proj.travelDistance;
            ev.wasHeadshot = (hit.hitboxTag == "Head");
            ev.exploded = false;
            PushHitEvent(std::move(ev), eventBus ? &framePublish : nullptr);

            if (!hit.entity.IsNull()) {
                physics.AddImpulse(hit.entity, proj.velocity * proj.desc.mass);
            }
        }
        return true; // 命中销毁
    };

    for (std::size_t idx = 0; idx < m_projectiles.size();) {
        ActiveProjectile& proj = m_projectiles[idx];
        const Vec3 frameStart = proj.position;
        const Vec3 savedVel = proj.velocity;
        const float savedAge = proj.age;
        const float savedTravel = proj.travelDistance;

        const int subSteps = std::clamp(static_cast<int>(std::ceil(deltaTime / kMaxSubStepDt)), 1, 16);
        const float subDt = deltaTime / static_cast<float>(subSteps);

        // 先用纯算术子步积分整帧曲线（隐式阻力积分防高初速/大阻力数值反转），计算弦偏离误差
        bool expiredInFrame = false;
        Vec3 simPos = proj.position;
        Vec3 simVel = proj.velocity;
        Vec3 midPos = simPos;
        const int midIdx = subSteps / 2;
        float simAge = proj.age;
        float simPathDist = 0.0f;
        for (int s = 0; s < subSteps; ++s) {
            if (simAge + subDt >= proj.desc.maxLifetime) {
                expiredInFrame = true;
                break;
            }
            simAge += subDt;
            simVel += gravity * (proj.desc.gravityScale * subDt);
            const float dragK = std::max(0.0f, proj.desc.airDrag) * glm::length(simVel) * subDt;
            simVel /= (1.0f + dragK);
            const Vec3 stepVec = simVel * subDt;
            simPos += stepVec;
            simPathDist += glm::length(stepVec);
            if (s + 1 == midIdx) {
                midPos = simPos;
            }
        }

        bool dead = false;
        bool needSubStepRaycast = expiredInFrame;
        if (!expiredInFrame) {
            const Vec3 chord = simPos - frameStart;
            const float chordDist = glm::length(chord);
            const Vec3 chordMid = (frameStart + simPos) * 0.5f;
            const float chordErr = (subSteps > 1) ? glm::length(midPos - chordMid) : 0.0f;

            if (chordErr <= kMaxChordError) {
                if (chordDist > 1e-6f) {
                    const RaycastHit chordHit = physics.Raycast(
                        frameStart, chord / chordDist, chordDist, true,
                        proj.desc.collisionMask, proj.desc.instigator
                    );
                    if (!chordHit.hit) {
                        // 单弦未命中：直接接受算术积分终态，将最多 16 次射线降为 1 次
                        proj.position = simPos;
                        proj.velocity = simVel;
                        proj.age = simAge;
                        proj.travelDistance = savedTravel + simPathDist;
                    } else if (proj.bouncesRemaining > 0 || chordErr > 0.002f) {
                        // 命中且存在反弹或明显下坠时回退子步精确求解命中与反弹后半程
                        needSubStepRaycast = true;
                    } else {
                        proj.velocity = simVel;
                        proj.age = simAge;
                        dead = resolveImpact(proj, chordHit);
                    }
                } else {
                    proj.position = simPos;
                    proj.velocity = simVel;
                    proj.age = simAge;
                }
            } else {
                needSubStepRaycast = true;
            }
        }

        if (needSubStepRaycast) {
            proj.position = frameStart;
            proj.velocity = savedVel;
            proj.age = savedAge;
            proj.travelDistance = savedTravel;

            for (int s = 0; s < subSteps; ++s) {
                proj.age += subDt;
                if (proj.age >= proj.desc.maxLifetime) {
                    if (proj.desc.isExplosive && proj.desc.fuseExplodeOnTimeout) {
                        TriggerExplosion(proj, proj.position, world, physics, eventBus ? &framePublish : nullptr);
                    }
                    dead = true;
                    break;
                }

                proj.velocity += gravity * (proj.desc.gravityScale * subDt);
                const float dragK = std::max(0.0f, proj.desc.airDrag) * glm::length(proj.velocity) * subDt;
                proj.velocity /= (1.0f + dragK);

                const Vec3 stepVec = proj.velocity * subDt;
                const float stepDist = glm::length(stepVec);
                if (stepDist > 1e-6f) {
                    const RaycastHit hit = physics.Raycast(
                        proj.position, stepVec / stepDist, stepDist, true,
                        proj.desc.collisionMask, proj.desc.instigator
                    );
                    if (hit.hit) {
                        if (resolveImpact(proj, hit)) {
                            dead = true;
                            break;
                        }
                        continue;
                    }
                }

                proj.position += stepVec;
                proj.travelDistance += stepDist;
            }
        }

        if (dead) {
            m_projectiles[idx] = std::move(m_projectiles.back());
            m_projectiles.pop_back();
        } else {
            m_traces.push_back({proj.id, frameStart, proj.position, proj.velocity});
            ++idx;
        }
    }

    // 统一在弹道主循环外派发事件，防止订阅者回调内部 SpawnProjectile/Clear 使迭代失效
    if (eventBus && !framePublish.empty()) {
        for (const ProjectileHitEvent& ev : framePublish) {
            eventBus->Publish(ev);
        }
    }
}

void BallisticsSystem::Clear() {
    m_projectiles.clear();
    m_traces.clear();
    m_pendingHits.clear();
}

void BallisticsSystem::ShiftOrigin(const Vec3& shiftDelta) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    for (auto& p : m_projectiles) {
        p.position -= shiftDelta;
        p.desc.origin -= shiftDelta;
    }
    for (auto& tr : m_traces) {
        tr.prevPos -= shiftDelta;
        tr.curPos -= shiftDelta;
    }
    for (auto& ev : m_pendingHits) {
        ev.hitPoint -= shiftDelta;
    }
    const Vec2 d2(shiftDelta.x, shiftDelta.z);
    m_playZone.currentCenter -= d2;
    m_playZone.startCenter -= d2;
    m_playZone.targetCenter -= d2;
}

std::vector<ProjectileHitEvent> BallisticsSystem::DrainHitEvents() {
    std::vector<ProjectileHitEvent> out;
    out.reserve(m_pendingHits.size());
    out.assign(m_pendingHits.begin(), m_pendingHits.end());
    m_pendingHits.clear();
    return out;
}

} // namespace vipterra
