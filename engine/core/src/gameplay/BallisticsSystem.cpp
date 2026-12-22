/**
 * @file BallisticsSystem.cpp
 * @brief 物理弹道、手雷抛射爆炸与 PUBG 安全区缩圈系统实现
 */

#include "vipterra/gameplay/BallisticsSystem.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

void PlayZoneState::StartShrink(const Vec2& newTargetCenter, float newTargetRadius, float durationSec, float dps) {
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
    if (!active || dt <= 0.0f) return;
    elapsed = std::min(shrinkDuration, elapsed + dt);
    const float t = std::clamp(elapsed / shrinkDuration, 0.0f, 1.0f);
    currentCenter = glm::mix(startCenter, targetCenter, t);
    currentRadius = startRadius + (targetRadius - startRadius) * t;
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

void BallisticsSystem::TriggerExplosion(
    const ActiveProjectile& proj,
    const Vec3& center,
    World& world,
    PhysicsWorld& physics,
    EventBus* eventBus
) {
    const float radius = std::max(0.1f, proj.desc.explosionRadius);
    const std::vector<Entity> nearby = physics.OverlapSphere(center, radius);
    for (Entity target : nearby) {
        if (!world.IsAlive(target) || target == proj.desc.instigator) continue;
        const auto* tf = world.GetComponent<TransformComponent>(target);
        if (!tf) continue;
        const Vec3 tPos = tf->GetWorldPosition();
        const Vec3 delta = tPos - center;
        const float dist = glm::length(delta);
        if (dist > radius) continue;

        const float falloff = std::clamp(1.0f - (dist / radius), 0.0f, 1.0f);
        const Vec3 dir = (dist > 1e-4f) ? (delta / dist) : Vec3(0.0f, 1.0f, 0.0f);
        if (proj.desc.explosionImpulse > 0.0f) {
            physics.AddImpulse(target, (dir + Vec3(0.0f, 0.35f, 0.0f)) * (proj.desc.explosionImpulse * falloff));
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
        m_pendingHits.push_back(ev);
        if (eventBus) eventBus->Publish(ev);
    }

    if (nearby.empty()) {
        ProjectileHitEvent ev;
        ev.projectileId = proj.id;
        ev.instigator = proj.desc.instigator;
        ev.hitPoint = center;
        ev.exploded = true;
        m_pendingHits.push_back(ev);
        if (eventBus) eventBus->Publish(ev);
    }
}

void BallisticsSystem::Update(World& world, PhysicsWorld& physics, EventBus* eventBus, float deltaTime) {
    m_traces.clear();
    m_playZone.Update(deltaTime);
    if (deltaTime <= 0.0f) return;

    const Vec3 gravity = physics.GetGravity();
    constexpr float kMaxSubStepDt = 1.0f / 240.0f;

    for (std::size_t idx = 0; idx < m_projectiles.size();) {
        ActiveProjectile& proj = m_projectiles[idx];
        const Vec3 frameStart = proj.position;
        const int subSteps = std::clamp(static_cast<int>(std::ceil(deltaTime / kMaxSubStepDt)), 1, 16);
        const float subDt = deltaTime / static_cast<float>(subSteps);

        bool dead = false;
        for (int s = 0; s < subSteps; ++s) {
            proj.age += subDt;
            if (proj.age >= proj.desc.maxLifetime) {
                if (proj.desc.isExplosive && proj.desc.fuseExplodeOnTimeout) {
                    TriggerExplosion(proj, proj.position, world, physics, eventBus);
                }
                dead = true;
                break;
            }

            // 速度积分：重力下坠 + 二次空气阻力减速
            const float speed = glm::length(proj.velocity);
            const Vec3 accel = gravity * proj.desc.gravityScale - proj.velocity * (proj.desc.airDrag * speed);
            proj.velocity += accel * subDt;

            const Vec3 stepVec = proj.velocity * subDt;
            const float stepDist = glm::length(stepVec);
            if (stepDist > 1e-6f) {
                const RaycastHit hit = physics.Raycast(
                    proj.position, stepVec / stepDist, stepDist, true,
                    proj.desc.collisionMask, proj.desc.instigator
                );
                if (hit.hit) {
                    proj.travelDistance += hit.distance;
                    if (proj.bouncesRemaining > 0) {
                        --proj.bouncesRemaining;
                        const Vec3 n = glm::normalize(hit.normal);
                        proj.position = hit.point + n * 0.02f;
                        proj.velocity = glm::reflect(proj.velocity, n) * std::clamp(proj.desc.bounciness, 0.0f, 0.95f);
                        continue;
                    }
                    if (proj.desc.isExplosive) {
                        TriggerExplosion(proj, hit.point, world, physics, eventBus);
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
                        m_pendingHits.push_back(ev);
                        if (eventBus) eventBus->Publish(ev);

                        // 对受击动态目标施加微小动能冲量
                        if (!hit.entity.IsNull()) {
                            physics.AddImpulse(hit.entity, proj.velocity * proj.desc.mass);
                        }
                    }
                    dead = true;
                    break;
                }
            }

            proj.position += stepVec;
            proj.travelDistance += stepDist;
        }

        if (dead) {
            m_projectiles[idx] = std::move(m_projectiles.back());
            m_projectiles.pop_back();
        } else {
            m_traces.push_back({proj.id, frameStart, proj.position, proj.velocity});
            ++idx;
        }
    }
}

void BallisticsSystem::Clear() {
    m_projectiles.clear();
    m_traces.clear();
    m_pendingHits.clear();
}

std::vector<ProjectileHitEvent> BallisticsSystem::DrainHitEvents() {
    std::vector<ProjectileHitEvent> out;
    out.swap(m_pendingHits);
    return out;
}

} // namespace vipterra
