#pragma once
/**
 * @file PhysicsWorld.h
 * @brief 基于 JoltPhysics v5.3.0 的生产级 3D 物理世界封装
 * @details
 *  性能优化设计：
 *   - 接入全局 JobSystem 共享线程池（VipterraJoltJobSystem，并发上限 min(workers, 8)）；
 *   - 扁平 O(1) BodySlot 表按 BodyID::GetIndex() 直接寻址，无锁过滤碰撞对；
 *   - SyncBodies 按组件池结构版本号门控 + 按需 ComputeWorldMatrix + 批量增删 BVH；
 *   - 通过 BodyActivationListener + GetActiveBodiesUnsafe 仅将活跃与刚休眠的动态刚体写回 ECS；
 *   - 单位缩放 MeshShape / 图元形状复用，非均匀缩放使用 JPH::ScaledShape；
 *   - 提供工作线程预构建多 Section 复合网格接口供 VoxelWorld 异步提交。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsEvents.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace vipterra {

struct PhysicsWorldConfig {
    std::uint32_t maxBodies = 32768;
    std::uint32_t maxBodyPairs = 65536;
    std::uint32_t maxContactConstraints = 32768;
    std::size_t tempAllocatorBytes = 16u * 1024u * 1024u;
};

/// 供工作线程构造轻量静态复合碰撞网格的数据单元（零 Jolt 头文件依赖）
struct CollisionSectionData {
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
};

class PhysicsWorld {
public:
    PhysicsWorld();
    ~PhysicsWorld();

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    bool Initialize(
        EventBus* eventBus = nullptr,
        AssetManager* assets = nullptr,
        const PhysicsWorldConfig& config = {}
    );
    void SetAssetManager(AssetManager* assets);
    void Shutdown();

    /// 重建物理世界内的全部刚体、虚拟角色与载具约束（场景切换或点击 Play 时调用）
    void ResetBodies();

    /// 推进固定步长物理仿真并增量同步活跃刚体/角色/载具位姿回 ECS，返回实际执行的固定步数
    int Step(World& world, float deltaTime);

    /// 立即同步 ECS 新增/移除的刚体、虚拟角色与载具（受组件池结构版本号门控）
    void SyncBodies(World& world);

    /// 使指定实体的 Jolt 物理体失效并移除（下次 SyncBodies 将按最新网格/碰撞体/变换重建）
    bool InvalidateBody(Entity entity);

    /// 取出并清空本帧累计的碰撞/触发器事件（供 ScriptEngine 派发回调与 EventBus::PublishBatch）
    std::vector<PhysicsContactEvent> DrainEvents();

    // ---------------- 重力与全局参数 ----------------
    void SetGravity(const Vec3& gravity);
    Vec3 GetGravity() const;
    float GetFixedTimeStep() const noexcept { return m_fixedTimeStep; }
    void SetFixedTimeStep(float dt) noexcept { m_fixedTimeStep = dt > 0.001f ? dt : (1.0f / 60.0f); }

    /// 随世界原点漂移同步平移全部刚体、虚拟角色与载具位置（位置减去 shiftDelta）
    void ShiftOrigin(const Vec3& shiftDelta);

    // ---------------- 刚体运动学与动力学控制 ----------------
    bool AddForce(Entity entity, const Vec3& force);
    bool AddImpulse(Entity entity, const Vec3& impulse);
    bool AddTorque(Entity entity, const Vec3& torque);
    bool SetLinearVelocity(Entity entity, const Vec3& velocity);
    Vec3 GetLinearVelocity(Entity entity) const;
    bool SetAngularVelocity(Entity entity, const Vec3& velocity);
    Vec3 GetAngularVelocity(Entity entity) const;
    bool TeleportBody(World& world, Entity entity, const Vec3& position, const Quat& rotation);

    // ---------------- 高度场与异步体素复合碰撞注册 ----------------
    bool SetEntityHeightField(
        Entity entity,
        const float* worldSpaceHeights,
        std::uint32_t sampleCount,
        const Vec3& originOffset,
        const Vec3& scale,
        std::uint16_t collisionLayer = 0x0001,
        std::uint16_t collisionMask = 0xFFFF
    );

    /// 在工作线程安全地将高度场烘焙为不透明 Jolt HeightFieldShape 句柄（静态无锁操作）
    static std::shared_ptr<void> BuildHeightFieldShapeOpaque(
        const float* worldSpaceHeights,
        std::uint32_t sampleCount,
        const Vec3& scale
    );

    /// 在主线程将预烘焙好的高度场形状绑定到地形实体（免阻塞主线程构建 BVH）
    bool SetEntityHeightFieldShape(
        Entity entity,
        const Vec3& originOffset,
        const std::shared_ptr<void>& opaqueShape,
        std::uint16_t collisionLayer = 0x0001,
        std::uint16_t collisionMask = 0xFFFF
    );

    /// 在工作线程安全地将多 Section 网格烘焙为不透明 Jolt 形状句柄（静态无锁操作）
    static std::shared_ptr<void> BuildCompoundMeshShapeOpaque(const std::vector<CollisionSectionData>& sections);

    /// 在主线程将预烘焙好的形状直接绑定到目标静态实体（免重建 MeshBVH，零同步尖峰）
    bool SetEntityCompoundShape(
        Entity entity,
        const Vec3& worldPosition,
        const std::shared_ptr<void>& opaqueShape,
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
        Entity ignoreEntity = Entity::Null(),
        bool ignoreTriggers = true
    ) const;

    std::vector<Entity> OverlapSphere(const Vec3& center, float radius, std::uint16_t layerMask = 0xFFFF) const;
    std::vector<Entity> OverlapBox(const Vec3& center, const Vec3& halfExtents, const Quat& rotation = Quat(1, 0, 0, 0), std::uint16_t layerMask = 0xFFFF) const;
    std::vector<Entity> OverlapCone(const Vec3& origin, const Vec3& forward, float radius, float halfAngleDeg, std::uint16_t layerMask = 0xFFFF, Entity ignoreEntity = Entity::Null()) const;

    bool HasBody(Entity entity) const;
    std::size_t GetBodyCount() const;
    std::size_t GetActiveBodyCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    float m_fixedTimeStep = 1.0f / 60.0f;
    float m_accumulator = 0.0f;
};

} // namespace vipterra
