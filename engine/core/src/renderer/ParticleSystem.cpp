/**
 * @file ParticleSystem.cpp
 * @brief GPU 公告牌序列帧粒子系统实现
 */

#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/ecs/TransformSystem.h"

#include <algorithm>
#include <cmath>

namespace vipterra {
namespace {

inline float NextRand01(std::uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<float>(state & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

inline float NextRandSigned(std::uint32_t& state) noexcept {
    return NextRand01(state) * 2.0f - 1.0f;
}

} // namespace

void ParticleSystem::EmitBurst(World& world, Entity entity, std::uint32_t count) {
    if (auto* pe = world.GetComponent<ParticleEmitterComponent>(entity)) {
        pe->pendingBurst += count;
    }
}

void ParticleSystem::Update(World& world, float deltaTime) {
    // 清理失效实体池
    for (auto it = m_emitters.begin(); it != m_emitters.end();) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<ParticleEmitterComponent>(e)) {
            it = m_emitters.erase(it);
        } else {
            ++it;
        }
    }

    if (deltaTime <= 0.0f) return;
    TransformSystem::UpdateAll(world);

    for (Entity e : world.View<TransformComponent, ParticleEmitterComponent>()) {
        const auto* tf = world.GetComponent<TransformComponent>(e);
        auto* pe = world.GetComponent<ParticleEmitterComponent>(e);
        auto& pool = m_emitters[e.Pack()];
        if (pool.rngState == 0) pool.rngState = static_cast<std::uint32_t>(e.Pack() | 1u);

        // 1. 运动与寿命推进
        for (std::size_t i = 0; i < pool.particles.size();) {
            auto& p = pool.particles[i];
            p.age += deltaTime;
            if (p.age >= p.lifetime) {
                pool.particles[i] = pool.particles.back();
                pool.particles.pop_back();
                continue;
            }
            p.velocity += pe->acceleration * deltaTime;
            p.velocity *= std::max(0.0f, 1.0f - pe->drag * deltaTime);
            p.position += p.velocity * deltaTime;
            ++i;
        }

        // 2. 新粒子生成（爆发 + 持续速率）
        std::uint32_t toSpawn = pe->pendingBurst;
        pe->pendingBurst = 0;
        if (pe->playing && pe->spawnRate > 0.0f) {
            pool.spawnAccumulator += pe->spawnRate * deltaTime;
            const std::uint32_t rateCount = static_cast<std::uint32_t>(pool.spawnAccumulator);
            pool.spawnAccumulator -= static_cast<float>(rateCount);
            toSpawn += rateCount;
            if (!pe->loop) pe->playing = false;
        }

        const Vec3 emitterOrigin = tf->GetWorldPosition();
        const std::size_t cap = std::max<std::uint32_t>(1u, pe->maxParticles);
        for (std::uint32_t s = 0; s < toSpawn && pool.particles.size() < cap; ++s) {
            ParticleInstance p;
            p.position = emitterOrigin + Vec3(
                NextRandSigned(pool.rngState) * pe->spawnBoxExtents.x,
                NextRandSigned(pool.rngState) * pe->spawnBoxExtents.y,
                NextRandSigned(pool.rngState) * pe->spawnBoxExtents.z
            );
            p.velocity = pe->initialVelocity + Vec3(
                NextRandSigned(pool.rngState) * pe->velocitySpread.x,
                NextRandSigned(pool.rngState) * pe->velocitySpread.y,
                NextRandSigned(pool.rngState) * pe->velocitySpread.z
            );
            const float lo = std::max(0.05f, pe->minLifetime);
            const float hi = std::max(lo, pe->maxLifetime);
            p.lifetime = lo + (hi - lo) * NextRand01(pool.rngState);
            p.age = 0.0f;
            pool.particles.push_back(p);
        }
    }
}

void ParticleSystem::BuildRenderBatches(
    const World& world,
    const Vec3& camRight,
    const Vec3& camUp,
    std::vector<ParticleDrawBatch>& outBatches
) const {
    outBatches.clear();
    for (Entity e : world.View<TransformComponent, ParticleEmitterComponent>()) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        const auto* pe = world.GetComponent<ParticleEmitterComponent>(e);
        auto it = m_emitters.find(e.Pack());
        if (it == m_emitters.end() || it->second.particles.empty()) continue;

        ParticleDrawBatch batch;
        batch.texturePath = pe->texturePath;
        batch.additive = pe->additive;
        batch.vertices.reserve(it->second.particles.size() * 6);

        const int cols = std::max(1, pe->atlasCols);
        const int rows = std::max(1, pe->atlasRows);
        const int totalFrames = cols * rows;
        const float invCols = 1.0f / static_cast<float>(cols);
        const float invRows = 1.0f / static_cast<float>(rows);

        for (const auto& p : it->second.particles) {
            const float t = std::clamp(p.age / std::max(p.lifetime, 1e-4f), 0.0f, 1.0f);
            const float halfSize = (pe->startSize + (pe->endSize - pe->startSize) * t) * 0.5f;
            const Vec4 color = glm::mix(pe->startColor, pe->endColor, t);

            const int frame = std::min(totalFrames - 1, static_cast<int>(t * static_cast<float>(totalFrames)));
            const int fx = frame % cols;
            const int fy = frame / cols;
            const Vec2 uv0(fx * invCols, fy * invRows);
            const Vec2 uv1((fx + 1) * invCols, (fy + 1) * invRows);

            const Vec3 r = camRight * halfSize;
            const Vec3 u = camUp * halfSize;

            const Vec3 pBL = p.position - r - u;
            const Vec3 pBR = p.position + r - u;
            const Vec3 pTR = p.position + r + u;
            const Vec3 pTL = p.position - r + u;

            batch.vertices.push_back({pBL, {uv0.x, uv1.y}, color});
            batch.vertices.push_back({pBR, {uv1.x, uv1.y}, color});
            batch.vertices.push_back({pTR, {uv1.x, uv0.y}, color});

            batch.vertices.push_back({pBL, {uv0.x, uv1.y}, color});
            batch.vertices.push_back({pTR, {uv1.x, uv0.y}, color});
            batch.vertices.push_back({pTL, {uv0.x, uv0.y}, color});
        }
        outBatches.push_back(std::move(batch));
    }
}

void ParticleSystem::Clear() {
    m_emitters.clear();
}

std::size_t ParticleSystem::GetActiveParticleCount() const {
    std::size_t total = 0;
    for (const auto& kv : m_emitters) {
        total += kv.second.particles.size();
    }
    return total;
}

} // namespace vipterra
