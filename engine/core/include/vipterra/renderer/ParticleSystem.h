#pragma once
/**
 * @file ParticleSystem.h
 * @brief GPU 公告牌序列帧粒子与武器/技能刀光拖尾（TrailRenderer）系统
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

struct ParticleVertex {
    Vec3 position{0.0f};
    Vec2 texCoord{0.0f};
    Vec4 color{1.0f};
};

struct ParticleDrawBatch {
    std::string texturePath;
    bool additive = true;
    std::vector<ParticleVertex> vertices; // 每 6 个顶点构成 1 个双三角面片
};

class ParticleSystem {
public:
    /// 推进所有 ParticleEmitterComponent 发射积分与 TrailRendererComponent 拖尾采样
    void Update(World& world, float deltaTime);

    /// 按相机位置与右/上基向量组装粒子与刀光拖尾渲染批次
    void BuildRenderBatches(
        const World& world,
        const Vec3& camRight,
        const Vec3& camUp,
        std::vector<ParticleDrawBatch>& outBatches,
        const Vec3& camPos = Vec3(0.0f)
    ) const;

    /// 触发指定发射器立即爆发 count 个粒子
    void EmitBurst(World& world, Entity entity, std::uint32_t count);

    void Clear();
    std::size_t GetActiveParticleCount() const;
    std::size_t GetActiveTrailNodeCount() const;

private:
    struct ParticleInstance {
        Vec3 position{0.0f};
        Vec3 velocity{0.0f};
        float age = 0.0f;
        float lifetime = 1.0f;
    };

    struct EmitterPool {
        float spawnAccumulator = 0.0f;
        std::uint32_t rngState = 0x9E3779B9u;
        std::vector<ParticleInstance> particles;
    };

    struct TrailNode {
        Vec3 position{0.0f};
        float age = 0.0f;
    };

    struct TrailPool {
        std::deque<TrailNode> nodes;
    };

    std::unordered_map<std::uint64_t, EmitterPool> m_emitters;
    std::unordered_map<std::uint64_t, TrailPool> m_trails;
};

} // namespace vipterra
