#pragma once
/**
 * @file BallisticsSystem.h
 * @brief 物理弹道、投掷物抛射与战术缩圈系统（PUBG 核心战斗系统底座）
 * @details
 *  能力：
 *   - 高频子步长（<= 1/240s）积分空气阻力 + 重力下坠，配合逐段连续射线检测，杜绝高速步枪弹（880m/s）穿模；
 *   - 支持子弹穿透屏蔽（16 位 collisionMask）、部位伤害倍率（Head 2.5x / Torso 1.0x / Limb 0.5x）；
 *   - 支持破片手雷多跳物理反弹（bounciness / maxBounces）与半径爆炸冲击波脉冲及距离衰减伤害；
 *   - 内置 PlayZoneState 毒圈/安全区时间插值缩圈与圈外持续掉血计算。
 */

#include "vipterra/core/EventBus.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsWorld.h"

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

/// 抛射物发射参数
struct ProjectileDesc {
    Vec3 origin{0.0f};
    Vec3 direction{0.0f, 0.0f, -1.0f};
    float muzzleSpeed = 880.0f;
    float mass = 0.008f;
    float airDrag = 0.0012f;     // 二次空气阻力系数
    float gravityScale = 1.0f;
    float baseDamage = 42.0f;
    float maxLifetime = 4.0f;
    std::uint16_t collisionMask = 0xFFFF;
    Entity instigator = Entity::Null();

    // 投掷物（如手雷）专属参数
    bool isExplosive = false;
    float bounciness = 0.35f;
    int maxBounces = 0;
    float explosionRadius = 0.0f;
    float explosionImpulse = 0.0f;
    bool fuseExplodeOnTimeout = false;
};

/// 弹道命中或爆炸伤害事件
struct ProjectileHitEvent {
    std::uint32_t projectileId = 0;
    Entity hitEntity = Entity::Null();
    Entity instigator = Entity::Null();
    Vec3 hitPoint{0.0f};
    Vec3 hitNormal{0.0f, 1.0f, 0.0f};
    Vec3 velocity{0.0f};
    std::string hitboxTag;
    float rawDamage = 0.0f;
    float finalDamage = 0.0f;
    float travelDistance = 0.0f;
    bool wasHeadshot = false;
    bool exploded = false;
};

/// 战术缩圈（安全区/电圈）状态
struct PlayZoneState {
    Vec2 currentCenter{0.0f};
    float currentRadius = 500.0f;
    Vec2 startCenter{0.0f};
    float startRadius = 500.0f;
    Vec2 targetCenter{0.0f};
    float targetRadius = 100.0f;
    float shrinkDuration = 60.0f;
    float elapsed = 0.0f;
    float damagePerSecond = 2.0f;
    bool active = false;

    void StartShrink(const Vec2& newTargetCenter, float newTargetRadius, float durationSec, float dps);
    void Update(float dt);
    bool IsInside(const Vec3& worldPos) const noexcept;
    float DistanceToEdge(const Vec3& worldPos) const noexcept;
    float ComputeTickDamage(const Vec3& worldPos, float dt) const noexcept;
};

class BallisticsSystem {
public:
    BallisticsSystem();

    /// 配置身体部位名称到伤害倍率映射（默认："Head"->2.5, "Torso"->1.0, "Limb"->0.5）
    void SetHitboxMultiplier(const std::string& tag, float multiplier);
    float GetHitboxMultiplier(const std::string& tag) const;

    /// 生成一枚物理弹丸或投掷物，返回唯一弹丸 ID
    std::uint32_t SpawnProjectile(const ProjectileDesc& desc);

    /// 推进全部活跃弹丸与安全区收缩（每帧或每物理步调用）
    void Update(World& world, PhysicsWorld& physics, EventBus* eventBus, float deltaTime);

    /// 清空或平移在飞弹丸、轨迹与安全区中心（配合大世界浮点原点漂移）
    void Clear();
    void ShiftOrigin(const Vec3& shiftDelta);

    std::size_t GetActiveProjectileCount() const noexcept { return m_projectiles.size(); }
    std::vector<ProjectileHitEvent> DrainHitEvents();
    std::size_t GetDroppedHitCount() const noexcept { return m_droppedHitCount; }

    PlayZoneState& GetPlayZone() noexcept { return m_playZone; }
    const PlayZoneState& GetPlayZone() const noexcept { return m_playZone; }

    /// 获取最近活跃弹丸轨迹快照（供渲染曳光弹或调试画线）
    struct ActiveTrace {
        std::uint32_t id = 0;
        Vec3 prevPos{0.0f};
        Vec3 curPos{0.0f};
        Vec3 velocity{0.0f};
    };
    const std::vector<ActiveTrace>& GetActiveTraces() const noexcept { return m_traces; }

private:
    struct ActiveProjectile {
        std::uint32_t id = 0;
        ProjectileDesc desc;
        Vec3 position{0.0f};
        Vec3 velocity{0.0f};
        float age = 0.0f;
        float travelDistance = 0.0f;
        int bouncesRemaining = 0;
    };

    void TriggerExplosion(
        const ActiveProjectile& proj,
        const Vec3& center,
        World& world,
        PhysicsWorld& physics,
        std::vector<ProjectileHitEvent>* deferredPublish
    );
    void PushHitEvent(
        ProjectileHitEvent ev,
        std::vector<ProjectileHitEvent>* deferredPublish
    );

    static constexpr std::size_t kMaxPendingHits = 1024;
    std::uint32_t m_nextId = 1;
    std::vector<ActiveProjectile> m_projectiles;
    std::vector<ActiveTrace> m_traces;
    std::deque<ProjectileHitEvent> m_pendingHits;
    std::size_t m_droppedHitCount = 0;
    std::unordered_map<std::string, float> m_hitboxMultipliers;
    PlayZoneState m_playZone;
};

} // namespace vipterra
