#pragma once
/**
 * @file PhysicsWorld.h
 * @brief 基于 JoltPhysics v5.3.0 的生产级 3D 物理世界封装
 * @details
 *  特性：
 *   - 固定步长仿真（1/60s，最多 4 子步，避免帧率波动失稳）；
 *   - 支持 Static / Dynamic / Kinematic、Trigger、16 位碰撞层掩码过滤与 LinearCast CCD；
 *   - 支持 Box / Sphere / Capsule / Cylinder / Mesh / HeightField 形状；
 *   - 内置 JPH::CharacterVirtual 虚拟角色控制器（爬台阶、限坡、站/蹲/趴姿态顶篷探测）；
 *   - 内置 JPH::VehicleConstraint 四轮载具动力学（独立悬挂、变速箱、手刹、方向盘转向）；
 *   - 提供射线与球形扫掠（SphereCast）检测、重叠查询与主线程碰撞事件派发。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsEvents.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace vipterra {

class PhysicsWorld {
public:
    PhysicsWorld();
    ~PhysicsWorld();

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    bool Initialize(EventBus* eventBus = nullptr, AssetManager* assets = nullptr);
    void SetAssetManager(AssetManager* assets);
    void Shutdown();

    /// 重建物理世界内的全部刚体、虚拟角色与载具约束（场景切换或点击 Play 时调用）
    void ResetBodies();

    /// 推进固定步长物理仿真并同步刚体/角色/载具位姿回 ECS，返回实际执行的固定步数
    int Step(World& world, float deltaTime);

    /// 立即同步 ECS 新增/移除的刚体、虚拟角色与载具
    void SyncBodies(World& world);

    /// 使指定实体的 Jolt 物理体失效并移除（下次 SyncBodies 将按最新网格/碰撞体/变换重建）
    bool InvalidateBody(Entity entity);

    /// 取出并清空本帧累计的碰撞/触发器事件（供 ScriptEngine 派发回调）
    std::vector<PhysicsContactEvent> DrainEvents();

    // ---------------- 重力与全局参数 ----------------
    void SetGravity(const Vec3& gravity);
    Vec3 GetGravity() const;
    float GetFixedTimeStep() const noexcept { return m_fixedTimeStep; }
    void SetFixedTimeStep(float dt) noexcept { m_fixedTimeStep = dt > 0.001f ? dt : (1.0f / 60.0f); }

    // ---------------- 刚体运动学与动力学控制 ----------------
    bool AddForce(Entity entity, const Vec3& force);
    bool AddImpulse(Entity entity, const Vec3& impulse);
    bool AddTorque(Entity entity, const Vec3& torque);
    bool SetLinearVelocity(Entity entity, const Vec3& velocity);
    Vec3 GetLinearVelocity(Entity entity) const;
    bool SetAngularVelocity(Entity entity, const Vec3& velocity);
    Vec3 GetAngularVelocity(Entity entity) const;
    bool TeleportBody(World& world, Entity entity, const Vec3& position, const Quat& rotation);

    // ---------------- 高度场碰撞注册（供 TerrainSystem 调用） ----------------
    bool SetEntityHeightField(
        Entity entity,
        const float* worldSpaceHeights,
        std::uint32_t sampleCount,
        const Vec3& originOffset,
        const Vec3& scale,
        std::uint16_t collisionLayer = 0x0001,
        std::uint16_t collisionMask = 0xFFFF
    );

    // ---------------- 虚拟角色控制（FPS / TPS / ARPG / 沙盒） ----------------
    bool MoveCharacter(World& world, Entity entity, const Vec3& desiredVelocity, bool jump = false);
    bool SetCharacterStance(World& world, Entity entity, CharacterStance newStance);
    bool SetCharacterMovementMode(World& world, Entity entity, CharacterMovementMode mode);
    bool ApplyCharacterKnockback(World& world, Entity entity, const Vec3& velocity);
    bool TeleportCharacter(World& world, Entity entity, const Vec3& position);

    // ---------------- 四轮载具控制 ----------------
    bool SetVehicleControls(World& world, Entity entity, float throttle, float steer, float brake, float handbrake);

    // ---------------- 空间查询（支持 16 位层掩码与实体过滤） ----------------
    RaycastHit Raycast(
        const Vec3& origin,
        const Vec3& direction,
        float maxDistance = 100.0f,
        bool ignoreTriggers = true,
        std::uint16_t layerMask = 0xFFFF,
        Entity ignoreEntity = Entity::Null()
    ) const;

    RaycastHit SphereCast(
        const Vec3& origin,
        float radius,
        const Vec3& direction,
        float maxDistance = 100.0f,
        std::uint16_t layerMask = 0xFFFF,
        Entity ignoreEntity = Entity::Null()
    ) const;

    std::vector<Entity> OverlapSphere(const Vec3& center, float radius, std::uint16_t layerMask = 0xFFFF) const;
    std::vector<Entity> OverlapBox(const Vec3& center, const Vec3& halfExtents, const Quat& rotation = Quat(1, 0, 0, 0), std::uint16_t layerMask = 0xFFFF) const;
    std::vector<Entity> OverlapCone(const Vec3& origin, const Vec3& forward, float radius, float halfAngleDeg, std::uint16_t layerMask = 0xFFFF, Entity ignoreEntity = Entity::Null()) const;

    bool HasBody(Entity entity) const;
    std::size_t GetBodyCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    float m_fixedTimeStep = 1.0f / 60.0f;
    float m_accumulator = 0.0f;
};

} // namespace vipterra
