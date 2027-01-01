/**
 * @file ParticleSystem.cpp
 * @brief GPU 公告牌序列帧粒子与刀光拖尾（TrailRenderer）系统实现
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
    for (auto it = m_trails.begin(); it != m_trails.end();) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<TrailRendererComponent>(e)) {
            it = m_trails.erase(it);
        } else {
            ++it;
        }
    }

    if (deltaTime <= 0.0f) return;

    world.ForEach<TransformComponent, ParticleEmitterComponent>([&](Entity e, TransformComponent& tfComp, ParticleEmitterComponent& peComp) {
        const TransformComponent* tf = &tfComp;
        ParticleEmitterComponent* pe = &peComp;
        auto& pool = m_emitters[e.Pack()];
        if (pool.rngState == 0) pool.rngState = static_cast<std::uint32_t>(e.Pack() | 1u);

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

        std::uint32_t toSpawn = pe->pendingBurst;
        pe->pendingBurst = 0;
        if (pe->playing && pe->spawnRate > 0.0f) {
            pool.spawnAccumulator += pe->spawnRate * deltaTime;
            const std::uint32_t rateCount = static_cast<std::uint32_t>(pool.spawnAccumulator);
            if (rateCount > 0) {
                pool.spawnAccumulator -= static_cast<float>(rateCount);
                toSpawn += rateCount;
                if (!pe->loop) pe->playing = false;
            }
        }

        const Vec3 emitterOrigin = tf->GetWorldPosition();
        const std::size_t cap = std::max<std::uint32_t>(1u, pe->maxParticles);
        if (pool.particles.capacity() < cap) {
            pool.particles.reserve(cap);
        }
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
    });

    // 推进所有刀光/轨迹拖尾节点
    world.ForEach<TransformComponent, TrailRendererComponent>([&](Entity e, TransformComponent& tfComp, TrailRendererComponent& trComp) {
        const TransformComponent* tf = &tfComp;
        const TrailRendererComponent* tr = &trComp;
        auto& pool = m_trails[e.Pack()];

        for (std::size_t i = 0; i < pool.count; ++i) {
            pool.At(i).age += deltaTime;
        }
        const float maxLife = std::max(0.02f, tr->lifetime);
        while (pool.count > 0 && pool.At(pool.count - 1).age >= maxLife) {
            --pool.count;
        }

        if (tr->emitting) {
            const Vec3 curPos = tf->GetWorldPosition();
            const float minDistSq = tr->minVertexDistance * tr->minVertexDistance;
            if (pool.count == 0 || glm::length2(curPos - pool.At(0).position) >= minDistSq) {
                pool.PushFront({curPos, 0.0f});
            }
        }
    });
}

void ParticleSystem::BuildFlatRenderData(
    const World& world,
    const Vec3& camRight,
    const Vec3& camUp,
    std::vector<ParticleVertex>& outVertices,
    std::vector<ParticleDrawRange>& outRanges,
    const Vec3& camPos
) const {
    outVertices.clear();
    outRanges.clear();

    world.ForEach<TransformComponent, ParticleEmitterComponent>([&](Entity e, const TransformComponent&, const ParticleEmitterComponent& peComp) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        const auto* pe = &peComp;
        auto it = m_emitters.find(e.Pack());
        if (it == m_emitters.end() || it->second.particles.empty()) return;

        const std::uint32_t firstVertex = static_cast<std::uint32_t>(outVertices.size());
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

            outVertices.push_back({pBL, {uv0.x, uv1.y}, color});
            outVertices.push_back({pBR, {uv1.x, uv1.y}, color});
            outVertices.push_back({pTR, {uv1.x, uv0.y}, color});
            outVertices.push_back({pBL, {uv0.x, uv1.y}, color});
            outVertices.push_back({pTR, {uv1.x, uv0.y}, color});
            outVertices.push_back({pTL, {uv0.x, uv0.y}, color});
        }
        outRanges.push_back({pe->texturePath, pe->additive, false, firstVertex,
                             static_cast<std::uint32_t>(outVertices.size()) - firstVertex});
    });

    world.ForEach<TransformComponent, TrailRendererComponent>([&](Entity e, const TransformComponent&, const TrailRendererComponent& trComp) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        const auto* tr = &trComp;
        auto it = m_trails.find(e.Pack());
        if (it == m_trails.end() || it->second.count < 2) return;

        const auto& pool = it->second;
        const float maxLife = std::max(0.02f, tr->lifetime);
        const std::uint32_t firstVertex = static_cast<std::uint32_t>(outVertices.size());

        auto computeSide = [&](std::size_t idx) -> Vec3 {
            Vec3 tangent(0.0f, 0.0f, -1.0f);
            if (idx == 0) tangent = pool.At(0).position - pool.At(1).position;
            else if (idx + 1 == pool.count) tangent = pool.At(idx - 1).position - pool.At(idx).position;
            else tangent = pool.At(idx - 1).position - pool.At(idx + 1).position;
            if (glm::length2(tangent) < 1e-8f) tangent = camUp;
            Vec3 toCam = camPos - pool.At(idx).position;
            if (glm::length2(toCam) < 1e-6f) toCam = glm::cross(camRight, camUp);
            Vec3 side = glm::cross(tangent, toCam);
            if (glm::length2(side) < 1e-8f) side = camRight;
            return glm::normalize(side);
        };

        for (std::size_t i = 0; i + 1 < pool.count; ++i) {
            const float t0 = std::clamp(pool.At(i).age / maxLife, 0.0f, 1.0f);
            const float t1 = std::clamp(pool.At(i + 1).age / maxLife, 0.0f, 1.0f);
            const float hw0 = tr->width * 0.5f * (1.0f - t0);
            const float hw1 = tr->width * 0.5f * (1.0f - t1);
            const Vec4 col0 = glm::mix(tr->startColor, tr->endColor, t0);
            const Vec4 col1 = glm::mix(tr->startColor, tr->endColor, t1);
            const Vec3 s0 = computeSide(i) * hw0;
            const Vec3 s1 = computeSide(i + 1) * hw1;

            const Vec3 a0 = pool.At(i).position - s0;
            const Vec3 b0 = pool.At(i).position + s0;
            const Vec3 a1 = pool.At(i + 1).position - s1;
            const Vec3 b1 = pool.At(i + 1).position + s1;

            outVertices.push_back({a0, {t0, 0.0f}, col0});
            outVertices.push_back({b0, {t0, 1.0f}, col0});
            outVertices.push_back({b1, {t1, 1.0f}, col1});
            outVertices.push_back({a0, {t0, 0.0f}, col0});
            outVertices.push_back({b1, {t1, 1.0f}, col1});
            outVertices.push_back({a1, {t1, 0.0f}, col1});
        }
        outRanges.push_back({tr->texturePath, tr->additive, true, firstVertex,
                             static_cast<std::uint32_t>(outVertices.size()) - firstVertex});
    });
}

void ParticleSystem::BuildRenderBatches(
    const World& world,
    const Vec3& camRight,
    const Vec3& camUp,
    std::vector<ParticleDrawBatch>& outBatches,
    const Vec3& camPos
) const {
    outBatches.clear();
    std::vector<ParticleVertex> flatVerts;
    std::vector<ParticleDrawRange> ranges;
    BuildFlatRenderData(world, camRight, camUp, flatVerts, ranges, camPos);
    outBatches.reserve(ranges.size());
    for (const auto& r : ranges) {
        ParticleDrawBatch b;
        b.texturePath = r.texturePath;
        b.additive = r.additive;
        b.vertices.assign(
            flatVerts.begin() + r.firstVertex,
            flatVerts.begin() + r.firstVertex + r.vertexCount
        );
        outBatches.push_back(std::move(b));
    }
}

void ParticleSystem::Clear() {
    m_emitters.clear();
    m_trails.clear();
}

void ParticleSystem::ShiftOrigin(const Vec3& shiftDelta) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    for (auto& kv : m_emitters) {
        for (auto& p : kv.second.particles) {
            p.position -= shiftDelta;
        }
    }
    for (auto& kv : m_trails) {
        for (std::size_t i = 0; i < kv.second.count; ++i) {
            kv.second.At(i).position -= shiftDelta;
        }
    }
}

std::size_t ParticleSystem::GetActiveParticleCount() const {
    std::size_t total = 0;
    for (const auto& kv : m_emitters) {
        total += kv.second.particles.size();
    }
    return total;
}

std::size_t ParticleSystem::GetActiveTrailNodeCount() const {
    std::size_t total = 0;
    for (const auto& kv : m_trails) {
        total += kv.second.count;
    }
    return total;
}

} // namespace vipterra
