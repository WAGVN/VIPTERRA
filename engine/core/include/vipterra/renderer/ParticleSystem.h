#pragma once
/**
 * @file ParticleSystem.h
 * @brief GPU 公告牌序列帧粒子与武器/技能刀光拖尾（TrailRenderer）系统
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <array>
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
    std::vector<ParticleVertex> vertices; // 每 6 个顶点构成 1 个双三角面片
};

struct ParticleDrawRange {
    std::string texturePath;
    bool additive = true;
    bool isRibbonTrail = false;
    std::uint32_t firstVertex = 0;
    std::uint32_t vertexCount = 0;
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

    /// 零每批次堆分配扁平组装接口（供 SceneRenderer 复用跨帧顶点缓冲）
    void BuildFlatRenderData(
        const World& world,
        const Vec3& camRight,
        const Vec3& camUp,
        std::vector<ParticleVertex>& outVertices,
        std::vector<ParticleDrawRange>& outRanges,
        const Vec3& camPos = Vec3(0.0f)
    ) const;

    /// 触发指定发射器立即爆发 count 个粒子
    void EmitBurst(World& world, Entity entity, std::uint32_t count);

    /// 清空或平移粒子与刀光节点（配合大世界浮点原点漂移）
    void Clear();
    void ShiftOrigin(const Vec3& shiftDelta);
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
        std::uint32_t rngState = 0u;
        std::vector<ParticleInstance> particles;
    };

    struct TrailNode {
        Vec3 position{0.0f};
        float age = 0.0f;
    };

    // 固定 128 槽环形缓冲，消除 std::deque 分段堆分配与节点失效抖动
    struct TrailPool {
        static constexpr std::size_t kMaxNodes = 128;
        std::array<TrailNode, kMaxNodes> nodes{};
        std::size_t head = 0;  // 最新节点物理下标
        std::size_t count = 0; // 逻辑有效节点数 [0..kMaxNodes]

        const TrailNode& At(std::size_t logicalIdx) const noexcept {
            return nodes[(head + kMaxNodes - logicalIdx) % kMaxNodes];
        }
        TrailNode& At(std::size_t logicalIdx) noexcept {
            return nodes[(head + kMaxNodes - logicalIdx) % kMaxNodes];
        }
        void PushFront(const TrailNode& n) noexcept {
            if (count == 0) {
                head = 0;
                nodes[0] = n;
                count = 1;
            } else {
                head = (head + 1u) % kMaxNodes;
                nodes[head] = n;
                if (count < kMaxNodes) ++count;
            }
        }
    };

    std::unordered_map<std::uint64_t, EmitterPool> m_emitters;
    std::unordered_map<std::uint64_t, TrailPool> m_trails;
};

} // namespace vipterra
