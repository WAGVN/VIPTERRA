#pragma once
/**
 * @file ParticleSystem.h
 * @brief GPU 公告牌序列帧粒子系统（枪口焰、烟雾、受击火花与环境粒子）
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <cstdint>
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
    std::vector<ParticleVertex> vertices; // 每 6 个顶点构成 1 个朝向相机的双三角面片
};

class ParticleSystem {
public:
    /// 推进所有 ParticleEmitterComponent 发射与运动积分
    void Update(World& world, float deltaTime);

    /// 按相机右/上基向量组装可按贴图与混合模式分批提交的公告牌粒子网格
    void BuildRenderBatches(
        const World& world,
        const Vec3& camRight,
        const Vec3& camUp,
        std::vector<ParticleDrawBatch>& outBatches
    ) const;

    /// 触发指定发射器立即爆发 count 个粒子
    void EmitBurst(World& world, Entity entity, std::uint32_t count);

    void Clear();
    std::size_t GetActiveParticleCount() const;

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

    std::unordered_map<std::uint64_t, EmitterPool> m_emitters;
};

} // namespace vipterra
