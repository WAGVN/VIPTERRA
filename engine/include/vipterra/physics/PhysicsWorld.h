#pragma once
/**
 * @file PhysicsWorld.h
 * @brief 基于 JoltPhysics v5.3.0 的轻量级 3D 物理世界封装
 * @details
 *  特性：
 *   - 固定步长仿真（1/60s，最多 4 子步，避免帧率波动失稳）；
 *   - 自动从 ECS 的 RigidBodyComponent + ColliderComponent 同步创建/销毁刚体；
 *   - 支持 Static / Dynamic / Kinematic 与 Trigger 触发器区域；
 *   - 提供射线检测、球体重叠检测、力/冲量/力矩与速度控制，并支持主线程派发碰撞事件。
 */

#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsEvents.h"

#include <memory>
#include <vector>

namespace vipterra {

class PhysicsWorld {
public:
    PhysicsWorld();
    ~PhysicsWorld();

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    bool Initialize(EventBus* eventBus = nullptr);
    void Shutdown();

    /// 重建物理世界内的全部刚体（通常在场景切换或点击 Play 时调用）
    void ResetBodies();

    /// 推进固定步长物理仿真并同步位姿回 ECS
    void Step(World& world, float deltaTime);

    /// 立即同步 ECS 新增/移除的刚体
    void SyncBodies(World& world);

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

    // ---------------- 空间查询 ----------------
    RaycastHit Raycast(const Vec3& origin, const Vec3& direction, float maxDistance = 100.0f, bool ignoreTriggers = true) const;
    std::vector<Entity> OverlapSphere(const Vec3& center, float radius) const;

    bool HasBody(Entity entity) const;
    std::size_t GetBodyCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    float m_fixedTimeStep = 1.0f / 60.0f;
    float m_accumulator = 0.0f;
};

} // namespace vipterra
