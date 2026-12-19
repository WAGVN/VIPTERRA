/**
 * @file PhysicsWorld.cpp
 * @brief 基于 JoltPhysics v5.3.0 的 3D 物理世界实现
 */

#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <cstdarg>
#include <mutex>
#include <thread>
#include <unordered_map>

JPH_SUPPRESS_WARNINGS

namespace vipterra {

namespace {

// 定义清晰的物体碰撞层：静态 / 动态 / 触发器
namespace Layers {
    static constexpr JPH::ObjectLayer NON_MOVING = 0;
    static constexpr JPH::ObjectLayer MOVING     = 1;
    static constexpr JPH::ObjectLayer TRIGGER    = 2;
    static constexpr JPH::ObjectLayer NUM_LAYERS = 3;
}

namespace BroadPhaseLayers {
    static constexpr JPH::BroadPhaseLayer NON_MOVING(0);
    static constexpr JPH::BroadPhaseLayer MOVING(1);
    static constexpr JPH::uint NUM_LAYERS(2);
}

class ObjectLayerPairFilterImpl final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer obj1, JPH::ObjectLayer obj2) const override {
        switch (obj1) {
            case Layers::NON_MOVING: return obj2 == Layers::MOVING;
            case Layers::MOVING:     return true;
            case Layers::TRIGGER:    return obj2 == Layers::MOVING;
            default:                 return false;
        }
    }
};

class BPLayerInterfaceImpl final : public JPH::BroadPhaseLayerInterface {
public:
    BPLayerInterfaceImpl() {
        m_objectToBroadPhase[Layers::NON_MOVING] = BroadPhaseLayers::NON_MOVING;
        m_objectToBroadPhase[Layers::MOVING]     = BroadPhaseLayers::MOVING;
        m_objectToBroadPhase[Layers::TRIGGER]    = BroadPhaseLayers::MOVING;
    }

    JPH::uint GetNumBroadPhaseLayers() const override { return BroadPhaseLayers::NUM_LAYERS; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        return m_objectToBroadPhase[layer];
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
        return layer == BroadPhaseLayers::NON_MOVING ? "NON_MOVING" : "MOVING";
    }
#endif

private:
    JPH::BroadPhaseLayer m_objectToBroadPhase[Layers::NUM_LAYERS]{};
};

class ObjectVsBroadPhaseLayerFilterImpl final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer objLayer, JPH::BroadPhaseLayer bpLayer) const override {
        switch (objLayer) {
            case Layers::NON_MOVING: return bpLayer == BroadPhaseLayers::MOVING;
            case Layers::MOVING:     return true;
            case Layers::TRIGGER:    return bpLayer == BroadPhaseLayers::MOVING;
            default:                 return false;
        }
    }
};

inline JPH::RVec3 ToJph(const Vec3& v) { return JPH::RVec3(v.x, v.y, v.z); }
inline JPH::Vec3 ToJphVec(const Vec3& v) { return JPH::Vec3(v.x, v.y, v.z); }
inline JPH::Quat ToJph(const Quat& q) {
    const Quat n = glm::normalize(q);
    return JPH::Quat(n.x, n.y, n.z, n.w);
}
inline Vec3 FromJph(const JPH::RVec3& v) { return Vec3(static_cast<float>(v.GetX()), static_cast<float>(v.GetY()), static_cast<float>(v.GetZ())); }
inline Quat FromJph(const JPH::Quat& q) { return glm::normalize(Quat(q.GetW(), q.GetX(), q.GetY(), q.GetZ())); }

std::mutex s_joltInitMutex;
int s_joltRefCount = 0;

void AcquireJoltGlobals() {
    std::lock_guard<std::mutex> lock(s_joltInitMutex);
    if (s_joltRefCount == 0) {
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    }
    ++s_joltRefCount;
}

void ReleaseJoltGlobals() {
    std::lock_guard<std::mutex> lock(s_joltInitMutex);
    if (s_joltRefCount > 0 && --s_joltRefCount == 0) {
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;
    }
}

} // namespace

struct PhysicsWorld::Impl {
    EventBus* eventBus = nullptr;
    bool initialized = false;

    BPLayerInterfaceImpl bpLayerInterface;
    ObjectVsBroadPhaseLayerFilterImpl objVsBpFilter;
    ObjectLayerPairFilterImpl objPairFilter;

    std::unique_ptr<JPH::TempAllocatorImpl> tempAllocator;
    std::unique_ptr<JPH::JobSystemThreadPool> jobSystem;
    std::unique_ptr<JPH::PhysicsSystem> physicsSystem;

    std::unordered_map<std::uint64_t, JPH::BodyID> entityToBody;
    std::unordered_map<std::uint32_t, std::uint64_t> bodyToEntity;

    std::mutex eventMutex;
    std::vector<PhysicsContactEvent> pendingEvents;

    class ContactListenerImpl final : public JPH::ContactListener {
    public:
        explicit ContactListenerImpl(Impl* owner) : m_owner(owner) {}

        void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2,
                            const JPH::ContactManifold& manifold,
                            JPH::ContactSettings& /*settings*/) override {
            const bool isTrigger = b1.IsSensor() || b2.IsSensor();
            PushEvent(isTrigger ? PhysicsEventType::TriggerEnter : PhysicsEventType::CollisionEnter,
                      b1.GetID(), b2.GetID(),
                      FromJph(manifold.GetWorldSpaceContactPointOn1(0)),
                      FromJph(manifold.mWorldSpaceNormal));
        }

        void OnContactRemoved(const JPH::SubShapeIDPair& subShapePair) override {
            PushEvent(PhysicsEventType::CollisionExit, subShapePair.GetBody1ID(), subShapePair.GetBody2ID(),
                      Vec3(0.0f), Vec3(0.0f, 1.0f, 0.0f));
        }

    private:
        void PushEvent(PhysicsEventType type, JPH::BodyID idA, JPH::BodyID idB, const Vec3& pt, const Vec3& nrm) {
            std::lock_guard<std::mutex> lock(m_owner->eventMutex);
            auto itA = m_owner->bodyToEntity.find(idA.GetIndexAndSequenceNumber());
            auto itB = m_owner->bodyToEntity.find(idB.GetIndexAndSequenceNumber());
            if (itA == m_owner->bodyToEntity.end() || itB == m_owner->bodyToEntity.end()) return;
            m_owner->pendingEvents.push_back({
                type, Entity::Unpack(itA->second), Entity::Unpack(itB->second), pt, nrm
            });
        }
        Impl* m_owner = nullptr;
    };

    std::unique_ptr<ContactListenerImpl> contactListener;

    JPH::BodyInterface& BodyIface() { return physicsSystem->GetBodyInterface(); }
    const JPH::BodyInterface& BodyIface() const { return physicsSystem->GetBodyInterface(); }
};

PhysicsWorld::PhysicsWorld() : m_impl(std::make_unique<Impl>()) {}
PhysicsWorld::~PhysicsWorld() { Shutdown(); }

bool PhysicsWorld::Initialize(EventBus* eventBus) {
    if (m_impl->initialized) return true;
    m_impl->eventBus = eventBus;

    AcquireJoltGlobals();

    m_impl->tempAllocator = std::make_unique<JPH::TempAllocatorImpl>(10 * 1024 * 1024);
    const std::uint32_t hwThreads = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
    m_impl->jobSystem = std::make_unique<JPH::JobSystemThreadPool>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, static_cast<int>(hwThreads));

    m_impl->physicsSystem = std::make_unique<JPH::PhysicsSystem>();
    m_impl->physicsSystem->Init(
        10240, 0, 65536, 10240,
        m_impl->bpLayerInterface,
        m_impl->objVsBpFilter,
        m_impl->objPairFilter
    );
    m_impl->physicsSystem->SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));

    m_impl->contactListener = std::make_unique<Impl::ContactListenerImpl>(m_impl.get());
    m_impl->physicsSystem->SetContactListener(m_impl->contactListener.get());

    m_impl->initialized = true;
    m_accumulator = 0.0f;
    VIPTERRA_LOG_INFO("Physics", "JoltPhysics v5.3.0 初始化完成 (Threads=", hwThreads, ")");
    return true;
}

void PhysicsWorld::ResetBodies() {
    if (!m_impl->initialized) return;
    auto& bi = m_impl->BodyIface();
    for (const auto& kv : m_impl->entityToBody) {
        if (!kv.second.IsInvalid()) {
            bi.RemoveBody(kv.second);
            bi.DestroyBody(kv.second);
        }
    }
    m_impl->entityToBody.clear();
    m_impl->bodyToEntity.clear();
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        m_impl->pendingEvents.clear();
    }
    m_accumulator = 0.0f;
}

void PhysicsWorld::SyncBodies(World& world) {
    if (!m_impl->initialized) return;
    auto& bi = m_impl->BodyIface();

    // 1. 移除已销毁或不再具有物理组件的刚体
    for (auto it = m_impl->entityToBody.begin(); it != m_impl->entityToBody.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<RigidBodyComponent>(e) || !world.HasComponent<ColliderComponent>(e)) {
            if (!it->second.IsInvalid()) {
                bi.RemoveBody(it->second);
                bi.DestroyBody(it->second);
                m_impl->bodyToEntity.erase(it->second.GetIndexAndSequenceNumber());
            }
            it = m_impl->entityToBody.erase(it);
        } else {
            ++it;
        }
    }

    // 2. 创建新增的刚体
    TransformSystem::UpdateAll(world);
    for (Entity e : world.View<TransformComponent, RigidBodyComponent, ColliderComponent>()) {
        const std::uint64_t packed = e.Pack();
        if (m_impl->entityToBody.find(packed) != m_impl->entityToBody.end()) continue;

        const auto* tf = world.GetComponent<TransformComponent>(e);
        const auto* rb = world.GetComponent<RigidBodyComponent>(e);
        const auto* col = world.GetComponent<ColliderComponent>(e);

        Vec3 worldPos{0.0f}, worldScale{1.0f};
        Quat worldRot{1.0f, 0.0f, 0.0f, 0.0f};
        TransformSystem::DecomposeMatrix(tf->worldMatrix, worldPos, worldRot, worldScale);

        JPH::ShapeRefC shape;
        switch (col->shapeType) {
            case ColliderShapeType::Box: {
                const Vec3 he = glm::max(col->boxHalfExtents * glm::abs(worldScale), Vec3(0.01f));
                shape = new JPH::BoxShape(ToJphVec(he));
                break;
            }
            case ColliderShapeType::Sphere: {
                const float r = std::max(0.01f, col->sphereRadius * std::max({std::abs(worldScale.x), std::abs(worldScale.y), std::abs(worldScale.z)}));
                shape = new JPH::SphereShape(r);
                break;
            }
            case ColliderShapeType::Capsule: {
                const float r = std::max(0.01f, col->capsuleRadius);
                const float hh = std::max(0.01f, col->capsuleHalfHeight);
                shape = new JPH::CapsuleShape(hh, r);
                break;
            }
        }

        JPH::EMotionType motion = JPH::EMotionType::Dynamic;
        JPH::ObjectLayer layer = Layers::MOVING;
        if (col->isTrigger) {
            motion = (rb->motionType == BodyMotionType::Static) ? JPH::EMotionType::Static : JPH::EMotionType::Kinematic;
            layer = Layers::TRIGGER;
        } else if (rb->motionType == BodyMotionType::Static) {
            motion = JPH::EMotionType::Static;
            layer = Layers::NON_MOVING;
        } else if (rb->motionType == BodyMotionType::Kinematic) {
            motion = JPH::EMotionType::Kinematic;
            layer = Layers::MOVING;
        }

        const Vec3 finalPos = worldPos + worldRot * col->centerOffset;
        JPH::BodyCreationSettings bcs(shape, ToJph(finalPos), ToJph(worldRot), motion, layer);
        bcs.mIsSensor = col->isTrigger;
        bcs.mFriction = rb->friction;
        bcs.mRestitution = rb->restitution;
        bcs.mLinearDamping = rb->linearDamping;
        bcs.mAngularDamping = rb->angularDamping;
        bcs.mGravityFactor = rb->useGravity ? rb->gravityFactor : 0.0f;
        bcs.mAllowSleeping = rb->allowSleep;
        bcs.mLinearVelocity = ToJphVec(rb->initialLinearVelocity);
        bcs.mAngularVelocity = ToJphVec(rb->initialAngularVelocity);
        if (motion == JPH::EMotionType::Dynamic) {
            bcs.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            bcs.mMassPropertiesOverride.mMass = std::max(0.01f, rb->mass);
        }

        JPH::Body* body = bi.CreateBody(bcs);
        if (!body) continue;

        const JPH::BodyID id = body->GetID();
        bi.AddBody(id, motion == JPH::EMotionType::Static ? JPH::EActivation::DontActivate : JPH::EActivation::Activate);
        m_impl->entityToBody[packed] = id;
        m_impl->bodyToEntity[id.GetIndexAndSequenceNumber()] = packed;
    }
}

void PhysicsWorld::Step(World& world, float deltaTime) {
    if (!m_impl->initialized) return;

    SyncBodies(world);

    m_accumulator += std::max(0.0f, std::min(deltaTime, 0.1f));
    int steps = 0;
    constexpr int kMaxSubSteps = 4;

    while (m_accumulator >= m_fixedTimeStep && steps < kMaxSubSteps) {
        m_impl->physicsSystem->Update(m_fixedTimeStep, 1, m_impl->tempAllocator.get(), m_impl->jobSystem.get());
        m_accumulator -= m_fixedTimeStep;
        ++steps;
    }

    // 将动态刚体位姿回写至 ECS TransformComponent
    auto& bi = m_impl->BodyIface();
    for (const auto& kv : m_impl->entityToBody) {
        const Entity e = Entity::Unpack(kv.first);
        if (!world.IsAlive(e)) continue;
        auto* rb = world.GetComponent<RigidBodyComponent>(e);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* col = world.GetComponent<ColliderComponent>(e);
        if (!rb || !tf || !col || rb->motionType != BodyMotionType::Dynamic) continue;

        JPH::RVec3 pos;
        JPH::Quat rot;
        bi.GetPositionAndRotation(kv.second, pos, rot);
        const Quat q = FromJph(rot);
        tf->position = FromJph(pos) - q * col->centerOffset;
        tf->rotation = q;
        tf->dirty = true;
        rb->isAwake = bi.IsActive(kv.second);
    }

    TransformSystem::UpdateAll(world);
}

std::vector<PhysicsContactEvent> PhysicsWorld::DrainEvents() {
    std::vector<PhysicsContactEvent> out;
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        out.swap(m_impl->pendingEvents);
    }
    if (m_impl->eventBus) {
        for (const auto& ev : out) {
            m_impl->eventBus->Publish(ev);
        }
    }
    return out;
}

void PhysicsWorld::SetGravity(const Vec3& gravity) {
    if (m_impl->initialized) m_impl->physicsSystem->SetGravity(ToJphVec(gravity));
}

Vec3 PhysicsWorld::GetGravity() const {
    if (!m_impl->initialized) return Vec3(0.0f, -9.81f, 0.0f);
    const JPH::Vec3 g = m_impl->physicsSystem->GetGravity();
    return Vec3(g.GetX(), g.GetY(), g.GetZ());
}

bool PhysicsWorld::AddForce(Entity entity, const Vec3& force) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().ActivateBody(it->second);
    m_impl->BodyIface().AddForce(it->second, ToJphVec(force));
    return true;
}

bool PhysicsWorld::AddImpulse(Entity entity, const Vec3& impulse) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().ActivateBody(it->second);
    m_impl->BodyIface().AddImpulse(it->second, ToJphVec(impulse));
    return true;
}

bool PhysicsWorld::AddTorque(Entity entity, const Vec3& torque) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().ActivateBody(it->second);
    m_impl->BodyIface().AddTorque(it->second, ToJphVec(torque));
    return true;
}

bool PhysicsWorld::SetLinearVelocity(Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().SetLinearVelocity(it->second, ToJphVec(velocity));
    m_impl->BodyIface().ActivateBody(it->second);
    return true;
}

Vec3 PhysicsWorld::GetLinearVelocity(Entity entity) const {
    if (!m_impl->initialized) return Vec3(0.0f);
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return Vec3(0.0f);
    const JPH::Vec3 v = m_impl->BodyIface().GetLinearVelocity(it->second);
    return Vec3(v.GetX(), v.GetY(), v.GetZ());
}

bool PhysicsWorld::SetAngularVelocity(Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().SetAngularVelocity(it->second, ToJphVec(velocity));
    return true;
}

Vec3 PhysicsWorld::GetAngularVelocity(Entity entity) const {
    if (!m_impl->initialized) return Vec3(0.0f);
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return Vec3(0.0f);
    const JPH::Vec3 v = m_impl->BodyIface().GetAngularVelocity(it->second);
    return Vec3(v.GetX(), v.GetY(), v.GetZ());
}

bool PhysicsWorld::TeleportBody(World& world, Entity entity, const Vec3& position, const Quat& rotation) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    if (auto* tf = world.GetComponent<TransformComponent>(entity)) {
        tf->position = position;
        tf->rotation = glm::normalize(rotation);
        tf->dirty = true;
    }
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    m_impl->BodyIface().SetPositionAndRotation(it->second, ToJph(position), ToJph(rotation), JPH::EActivation::Activate);
    return true;
}

RaycastHit PhysicsWorld::Raycast(const Vec3& origin, const Vec3& direction, float maxDistance, bool ignoreTriggers) const {
    RaycastHit out;
    if (!m_impl->initialized) return out;
    const Vec3 dir = glm::normalize(direction);
    JPH::RRayCast ray(ToJph(origin), ToJphVec(dir * maxDistance));
    JPH::RayCastResult hit;

    class TriggerFilter final : public JPH::ObjectLayerFilter {
    public:
        explicit TriggerFilter(bool ignore) : m_ignore(ignore) {}
        bool ShouldCollide(JPH::ObjectLayer layer) const override {
            return !(m_ignore && layer == Layers::TRIGGER);
        }
    private:
        bool m_ignore = true;
    };

    TriggerFilter filter(ignoreTriggers);
    if (!m_impl->physicsSystem->GetNarrowPhaseQuery().CastRay(ray, hit, {}, filter)) {
        return out;
    }

    out.hit = true;
    out.distance = hit.mFraction * maxDistance;
    out.point = origin + dir * out.distance;

    auto it = m_impl->bodyToEntity.find(hit.mBodyID.GetIndexAndSequenceNumber());
    if (it != m_impl->bodyToEntity.end()) {
        out.entity = Entity::Unpack(it->second);
    }
    JPH::BodyLockRead lock(m_impl->physicsSystem->GetBodyLockInterface(), hit.mBodyID);
    if (lock.Succeeded()) {
        const JPH::Vec3 n = lock.GetBody().GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ToJph(out.point));
        out.normal = Vec3(n.GetX(), n.GetY(), n.GetZ());
    }
    return out;
}

std::vector<Entity> PhysicsWorld::OverlapSphere(const Vec3& center, float radius) const {
    std::vector<Entity> result;
    if (!m_impl->initialized || radius <= 0.0f) return result;

    JPH::SphereShape sphere(radius);
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
    JPH::RMat44 transform = JPH::RMat44::sTranslation(ToJph(center));
    m_impl->physicsSystem->GetNarrowPhaseQuery().CollideShape(
        &sphere, JPH::Vec3::sReplicate(1.0f), transform, JPH::CollideShapeSettings(), JPH::RVec3::sZero(), collector
    );

    for (const auto& hit : collector.mHits) {
        auto it = m_impl->bodyToEntity.find(hit.mBodyID2.GetIndexAndSequenceNumber());
        if (it != m_impl->bodyToEntity.end()) {
            const Entity e = Entity::Unpack(it->second);
            if (std::find(result.begin(), result.end(), e) == result.end()) {
                result.push_back(e);
            }
        }
    }
    return result;
}

bool PhysicsWorld::HasBody(Entity entity) const {
    return m_impl->entityToBody.find(entity.Pack()) != m_impl->entityToBody.end();
}

std::size_t PhysicsWorld::GetBodyCount() const {
    return m_impl->entityToBody.size();
}

void PhysicsWorld::Shutdown() {
    if (!m_impl->initialized) return;
    ResetBodies();
    m_impl->physicsSystem.reset();
    m_impl->contactListener.reset();
    m_impl->jobSystem.reset();
    m_impl->tempAllocator.reset();
    m_impl->initialized = false;
    ReleaseJoltGlobals();
}

} // namespace vipterra
