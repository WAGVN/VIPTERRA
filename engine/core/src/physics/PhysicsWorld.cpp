/**
 * @file PhysicsWorld.cpp
 * @brief 基于 JoltPhysics v5.3.0 的 3D 物理世界实现（支持多层过滤、CCD、Mesh/HeightField、虚拟角色与四轮载具）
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
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <mutex>
#include <thread>
#include <unordered_map>

JPH_SUPPRESS_WARNINGS

namespace vipterra {

namespace {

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
    const float l2 = glm::length2(q);
    const Quat n = (l2 > 1e-8f) ? glm::normalize(q) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
    return JPH::Quat(n.x, n.y, n.z, n.w);
}
inline Vec3 FromJph(const JPH::RVec3& v) { return Vec3(static_cast<float>(v.GetX()), static_cast<float>(v.GetY()), static_cast<float>(v.GetZ())); }
inline Vec3 FromJphVec(const JPH::Vec3& v) { return Vec3(v.GetX(), v.GetY(), v.GetZ()); }
inline Quat FromJph(const JPH::Quat& q) {
    const Quat raw(q.GetW(), q.GetX(), q.GetY(), q.GetZ());
    return (glm::length2(raw) > 1e-8f) ? glm::normalize(raw) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
}

inline float GetStanceTotalHeight(const CharacterControllerComponent& cc, CharacterStance st) noexcept {
    switch (st) {
        case CharacterStance::Crouching: return std::max(cc.radius * 2.0f + 0.05f, cc.crouchHeight);
        case CharacterStance::Prone:     return std::max(cc.radius * 2.0f + 0.05f, cc.proneHeight);
        case CharacterStance::Swimming:  return std::max(cc.radius * 2.0f + 0.05f, cc.swimHeight);
        case CharacterStance::Standing:
        default:                         return std::max(cc.radius * 2.0f + 0.05f, cc.standingHeight);
    }
}

JPH::RefConst<JPH::Shape> MakeCharacterCapsuleShape(float radius, float totalHeight) {
    const float r = std::max(0.15f, radius);
    const float halfHeight = std::max(0.05f, (totalHeight - 2.0f * r) * 0.5f);
    // 将胶囊底端对齐到字符坐标原点 (footPos = Y)，便于角色站在地形或台阶上对齐地面
    auto cap = new JPH::CapsuleShape(halfHeight, r);
    JPH::RotatedTranslatedShapeSettings rt(JPH::Vec3(0.0f, halfHeight + r, 0.0f), JPH::Quat::sIdentity(), cap);
    return rt.Create().Get();
}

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

struct BodyMeta {
    std::uint64_t entityPacked = 0;
    std::uint16_t layer = 0x0001;
    std::uint16_t mask = 0xFFFF;
    bool isTrigger = false;
    std::string hitboxTag;
};

struct CharacterRuntime {
    JPH::Ref<JPH::CharacterVirtual> virtualChar;
    CharacterStance activeStance = CharacterStance::Standing;
    float radius = 0.35f;
    float height = 1.80f;
    float prevY = 0.0f;
    bool hasPrevY = false;
    bool wasGrounded = false;
};

struct VehicleRuntime {
    JPH::BodyID chassisBodyId;
    JPH::Ref<JPH::VehicleConstraint> constraint;
    JPH::Ref<JPH::VehicleCollisionTesterRay> tester;
};

struct PhysicsWorld::Impl {
    EventBus* eventBus = nullptr;
    AssetManager* assets = nullptr;
    bool initialized = false;

    BPLayerInterfaceImpl bpLayerInterface;
    ObjectVsBroadPhaseLayerFilterImpl objVsBpFilter;
    ObjectLayerPairFilterImpl objPairFilter;

    std::unique_ptr<JPH::TempAllocatorImpl> tempAllocator;
    std::unique_ptr<JPH::JobSystemThreadPool> jobSystem;
    std::unique_ptr<JPH::PhysicsSystem> physicsSystem;

    std::unordered_map<std::uint64_t, JPH::BodyID> entityToBody;
    std::unordered_map<std::uint32_t, BodyMeta> bodyToMeta;
    std::unordered_map<std::uint64_t, CharacterRuntime> characters;
    std::unordered_map<std::uint64_t, VehicleRuntime> vehicles;

    std::mutex eventMutex;
    std::vector<PhysicsContactEvent> pendingEvents;

    class ContactListenerImpl final : public JPH::ContactListener {
    public:
        explicit ContactListenerImpl(Impl* owner) : m_owner(owner) {}

        JPH::ValidateResult OnContactValidate(
            const JPH::Body& b1,
            const JPH::Body& b2,
            JPH::RVec3Arg /*baseOffset*/,
            const JPH::CollideShapeResult& /*result*/
        ) override {
            auto it1 = m_owner->bodyToMeta.find(b1.GetID().GetIndexAndSequenceNumber());
            auto it2 = m_owner->bodyToMeta.find(b2.GetID().GetIndexAndSequenceNumber());
            if (it1 != m_owner->bodyToMeta.end() && it2 != m_owner->bodyToMeta.end()) {
                const bool match12 = (it1->second.layer & it2->second.mask) != 0;
                const bool match21 = (it2->second.layer & it1->second.mask) != 0;
                if (!match12 || !match21) {
                    return JPH::ValidateResult::RejectAllContactsForThisBodyPair;
                }
            }
            return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
        }

        void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2,
                            const JPH::ContactManifold& manifold,
                            JPH::ContactSettings& /*settings*/) override {
            const bool isTrigger = b1.IsSensor() || b2.IsSensor();
            PushEvent(isTrigger ? PhysicsEventType::TriggerEnter : PhysicsEventType::CollisionEnter,
                      b1.GetID(), b2.GetID(),
                      FromJph(manifold.GetWorldSpaceContactPointOn1(0)),
                      FromJphVec(manifold.mWorldSpaceNormal));
        }

        void OnContactRemoved(const JPH::SubShapeIDPair& subShapePair) override {
            PhysicsEventType exitType = PhysicsEventType::CollisionExit;
            {
                std::lock_guard<std::mutex> lock(m_owner->eventMutex);
                auto itA = m_owner->bodyToMeta.find(subShapePair.GetBody1ID().GetIndexAndSequenceNumber());
                auto itB = m_owner->bodyToMeta.find(subShapePair.GetBody2ID().GetIndexAndSequenceNumber());
                if (itA != m_owner->bodyToMeta.end() && itB != m_owner->bodyToMeta.end()) {
                    if (itA->second.isTrigger || itB->second.isTrigger) {
                        exitType = PhysicsEventType::TriggerExit;
                    }
                }
            }
            PushEvent(exitType, subShapePair.GetBody1ID(), subShapePair.GetBody2ID(),
                      Vec3(0.0f), Vec3(0.0f, 1.0f, 0.0f));
        }

    private:
        void PushEvent(PhysicsEventType type, JPH::BodyID idA, JPH::BodyID idB, const Vec3& pt, const Vec3& nrm) {
            std::lock_guard<std::mutex> lock(m_owner->eventMutex);
            auto itA = m_owner->bodyToMeta.find(idA.GetIndexAndSequenceNumber());
            auto itB = m_owner->bodyToMeta.find(idB.GetIndexAndSequenceNumber());
            if (itA == m_owner->bodyToMeta.end() || itB == m_owner->bodyToMeta.end()) return;
            m_owner->pendingEvents.push_back({
                type,
                Entity::Unpack(itA->second.entityPacked),
                Entity::Unpack(itB->second.entityPacked),
                pt,
                nrm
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

bool PhysicsWorld::Initialize(EventBus* eventBus, AssetManager* assets) {
    if (m_impl->initialized) {
        if (assets) m_impl->assets = assets;
        return true;
    }
    m_impl->eventBus = eventBus;
    m_impl->assets = assets;

    AcquireJoltGlobals();

    m_impl->tempAllocator = std::make_unique<JPH::TempAllocatorImpl>(16 * 1024 * 1024);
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
    VIPTERRA_LOG_INFO("Physics", "JoltPhysics v5.3.0 initialized (Threads=", hwThreads, ")");
    return true;
}

void PhysicsWorld::SetAssetManager(AssetManager* assets) {
    m_impl->assets = assets;
}

void PhysicsWorld::ResetBodies() {
    if (!m_impl->initialized) return;
    auto& bi = m_impl->BodyIface();

    // 1. 先解绑并销毁全部载具约束，再释放刚体
    for (auto& kv : m_impl->vehicles) {
        if (kv.second.constraint) {
            m_impl->physicsSystem->RemoveStepListener(kv.second.constraint.GetPtr());
            m_impl->physicsSystem->RemoveConstraint(kv.second.constraint.GetPtr());
        }
        if (!kv.second.chassisBodyId.IsInvalid()) {
            m_impl->bodyToMeta.erase(kv.second.chassisBodyId.GetIndexAndSequenceNumber());
            bi.RemoveBody(kv.second.chassisBodyId);
            bi.DestroyBody(kv.second.chassisBodyId);
        }
    }
    m_impl->vehicles.clear();

    // 2. 清理虚拟角色（其内部 BodyID 由 CharacterVirtual 析构自动移除）
    for (auto& kv : m_impl->characters) {
        if (kv.second.virtualChar) {
            const JPH::BodyID innerId = kv.second.virtualChar->GetInnerBodyID();
            if (!innerId.IsInvalid()) {
                m_impl->bodyToMeta.erase(innerId.GetIndexAndSequenceNumber());
            }
        }
    }
    m_impl->characters.clear();

    // 3. 清理常规刚体
    for (const auto& kv : m_impl->entityToBody) {
        if (!kv.second.IsInvalid()) {
            bi.RemoveBody(kv.second);
            bi.DestroyBody(kv.second);
        }
    }
    m_impl->entityToBody.clear();
    m_impl->bodyToMeta.clear();
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        m_impl->pendingEvents.clear();
    }
    m_accumulator = 0.0f;
}

void PhysicsWorld::SyncBodies(World& world) {
    if (!m_impl->initialized) return;
    auto& bi = m_impl->BodyIface();

    // 1. 移除已销毁的常规刚体
    for (auto it = m_impl->entityToBody.begin(); it != m_impl->entityToBody.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        const bool keepHeightField = world.IsAlive(e) && world.HasComponent<TerrainComponent>(e);
        const bool keepStandard = world.IsAlive(e) && world.HasComponent<RigidBodyComponent>(e) && world.HasComponent<ColliderComponent>(e);
        if (!keepStandard && !keepHeightField) {
            if (!it->second.IsInvalid()) {
                bi.RemoveBody(it->second);
                bi.DestroyBody(it->second);
                m_impl->bodyToMeta.erase(it->second.GetIndexAndSequenceNumber());
            }
            it = m_impl->entityToBody.erase(it);
        } else {
            ++it;
        }
    }

    // 移除已销毁的虚拟角色与载具
    for (auto it = m_impl->characters.begin(); it != m_impl->characters.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<CharacterControllerComponent>(e)) {
            if (it->second.virtualChar) {
                const JPH::BodyID innerId = it->second.virtualChar->GetInnerBodyID();
                if (!innerId.IsInvalid()) m_impl->bodyToMeta.erase(innerId.GetIndexAndSequenceNumber());
            }
            it = m_impl->characters.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_impl->vehicles.begin(); it != m_impl->vehicles.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<VehicleComponent>(e)) {
            if (it->second.constraint) {
                m_impl->physicsSystem->RemoveStepListener(it->second.constraint.GetPtr());
                m_impl->physicsSystem->RemoveConstraint(it->second.constraint.GetPtr());
            }
            if (!it->second.chassisBodyId.IsInvalid()) {
                m_impl->bodyToMeta.erase(it->second.chassisBodyId.GetIndexAndSequenceNumber());
                bi.RemoveBody(it->second.chassisBodyId);
                bi.DestroyBody(it->second.chassisBodyId);
            }
            it = m_impl->vehicles.erase(it);
        } else {
            ++it;
        }
    }

    // 2. 创建新增常规刚体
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
            case ColliderShapeType::Cylinder: {
                const float r = std::max(0.02f, col->cylinderRadius * std::max(std::abs(worldScale.x), std::abs(worldScale.z)));
                const float hh = std::max(0.02f, col->cylinderHalfHeight * std::abs(worldScale.y));
                shape = new JPH::CylinderShape(hh, r);
                break;
            }
            case ColliderShapeType::Mesh: {
                std::string mKey = col->meshAssetKey;
                if (mKey.empty()) {
                    if (const auto* mr = world.GetComponent<MeshRendererComponent>(e)) {
                        mKey = mr->meshPath;
                    }
                }
                const MeshData* meshData = m_impl->assets ? m_impl->assets->GetMesh(mKey) : nullptr;
                if (meshData && !meshData->vertices.empty() && meshData->indices.size() >= 3) {
                    JPH::VertexList jVerts;
                    jVerts.reserve(meshData->vertices.size());
                    for (const auto& v : meshData->vertices) {
                        const Vec3 p = v.position * worldScale;
                        jVerts.emplace_back(p.x, p.y, p.z);
                    }
                    JPH::IndexedTriangleList jTris;
                    jTris.reserve(meshData->indices.size() / 3);
                    for (std::size_t i = 0; i + 2 < meshData->indices.size(); i += 3) {
                        const std::uint32_t i0 = meshData->indices[i];
                        const std::uint32_t i1 = meshData->indices[i + 1];
                        const std::uint32_t i2 = meshData->indices[i + 2];
                        const JPH::Float3& p0 = jVerts[i0];
                        const JPH::Float3& p1 = jVerts[i1];
                        const JPH::Float3& p2 = jVerts[i2];
                        const Vec3 e1(p1.x - p0.x, p1.y - p0.y, p1.z - p0.z);
                        const Vec3 e2(p2.x - p0.x, p2.y - p0.y, p2.z - p0.z);
                        if (glm::length2(glm::cross(e1, e2)) > 1e-10f) {
                            jTris.emplace_back(i0, i1, i2, 0u);
                        }
                    }
                    if (!jTris.empty()) {
                        JPH::MeshShapeSettings mss(std::move(jVerts), std::move(jTris));
                        auto res = mss.Create();
                        if (res.IsValid()) shape = res.Get();
                    }
                }
                if (!shape) {
                    shape = new JPH::BoxShape(JPH::Vec3(0.5f, 0.5f, 0.5f));
                }
                break;
            }
            case ColliderShapeType::HeightField:
            default: {
                shape = new JPH::BoxShape(ToJphVec(glm::max(col->boxHalfExtents * glm::abs(worldScale), Vec3(0.05f))));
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
        // Jolt MeshShape 仅支持 Static 刚体
        if (col->shapeType == ColliderShapeType::Mesh && motion != JPH::EMotionType::Static) {
            motion = JPH::EMotionType::Static;
            layer = Layers::NON_MOVING;
        }

        const Vec3 finalPos = worldPos + worldRot * col->centerOffset;
        JPH::BodyCreationSettings bcs(shape, ToJph(finalPos), ToJph(worldRot), motion, layer);
        bcs.mIsSensor = col->isTrigger;
        bcs.mMotionQuality = rb->enableCCD ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete;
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
        m_impl->bodyToMeta[id.GetIndexAndSequenceNumber()] = BodyMeta{
            packed, col->collisionLayer, col->collisionMask, col->isTrigger, col->hitboxTag
        };
    }

    // 3. 创建新增 JPH::CharacterVirtual 虚拟角色
    for (Entity e : world.View<TransformComponent, CharacterControllerComponent>()) {
        const std::uint64_t packed = e.Pack();
        if (m_impl->characters.find(packed) != m_impl->characters.end()) continue;

        const auto* tf = world.GetComponent<TransformComponent>(e);
        const auto* cc = world.GetComponent<CharacterControllerComponent>(e);
        const float totalH = GetStanceTotalHeight(*cc, cc->stance);
        auto capShape = MakeCharacterCapsuleShape(cc->radius, totalH);

        JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
        settings->mShape = capShape;
        settings->mMaxSlopeAngle = glm::radians(cc->maxSlopeAngleDeg);
        settings->mMass = cc->mass;
        settings->mEnhancedInternalEdgeRemoval = true;
        settings->mInnerBodyShape = capShape;
        settings->mInnerBodyLayer = Layers::MOVING;

        JPH::Ref<JPH::CharacterVirtual> cv = new JPH::CharacterVirtual(
            settings, ToJph(tf->position), ToJph(tf->rotation), m_impl->physicsSystem.get()
        );

        const JPH::BodyID innerId = cv->GetInnerBodyID();
        if (!innerId.IsInvalid()) {
            m_impl->bodyToMeta[innerId.GetIndexAndSequenceNumber()] = BodyMeta{
                packed, cc->collisionLayer, cc->collisionMask, false, "Torso"
            };
        }

        m_impl->characters.emplace(packed, CharacterRuntime{std::move(cv), cc->stance, cc->radius, totalH, tf->position.y, true, false});
    }

    // 4. 创建新增 JPH::VehicleConstraint 四轮载具
    for (Entity e : world.View<TransformComponent, VehicleComponent>()) {
        const std::uint64_t packed = e.Pack();
        if (m_impl->vehicles.find(packed) != m_impl->vehicles.end()) continue;

        const auto* tf = world.GetComponent<TransformComponent>(e);
        const auto* vc = world.GetComponent<VehicleComponent>(e);

        auto box = new JPH::BoxShape(ToJphVec(glm::max(vc->chassisHalfExtents, Vec3(0.2f))));
        JPH::RefConst<JPH::Shape> chassisShape = new JPH::OffsetCenterOfMassShape(
            box, JPH::Vec3(0.0f, vc->centerOfMassDrop, 0.0f)
        );
        JPH::BodyCreationSettings bcs(
            chassisShape, ToJph(tf->position), ToJph(tf->rotation),
            JPH::EMotionType::Dynamic, Layers::MOVING
        );
        bcs.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        bcs.mMassPropertiesOverride.mMass = std::max(100.0f, vc->chassisMass);

        JPH::Body* chassis = bi.CreateBody(bcs);
        if (!chassis) continue;
        bi.AddBody(chassis->GetID(), JPH::EActivation::Activate);
        m_impl->bodyToMeta[chassis->GetID().GetIndexAndSequenceNumber()] = BodyMeta{
            packed, vc->collisionLayer, vc->collisionMask, false, "Vehicle"
        };

        JPH::VehicleConstraintSettings vs;
        vs.mUp = JPH::Vec3::sAxisY();
        vs.mForward = JPH::Vec3::sAxisZ();
        vs.mMaxPitchRollAngle = glm::radians(75.0f);

        std::vector<int> drivenWheels;
        for (int i = 0; i < 4; ++i) {
            const auto& wc = vc->wheels[static_cast<std::size_t>(i)];
            auto* w = new JPH::WheelSettingsWV();
            w->mPosition = ToJphVec(wc.position);
            w->mSuspensionDirection = JPH::Vec3(0.0f, -1.0f, 0.0f);
            w->mSteeringAxis = JPH::Vec3(0.0f, 1.0f, 0.0f);
            w->mWheelUp = JPH::Vec3(0.0f, 1.0f, 0.0f);
            w->mWheelForward = JPH::Vec3(0.0f, 0.0f, 1.0f);
            w->mSuspensionMinLength = wc.suspensionMinLength;
            w->mSuspensionMaxLength = wc.suspensionMaxLength;
            w->mSuspensionSpring.mFrequency = wc.suspensionFrequency;
            w->mSuspensionSpring.mDamping = wc.suspensionDamping;
            w->mRadius = wc.radius;
            w->mWidth = wc.width;
            w->mMaxSteerAngle = wc.steerable ? glm::radians(vc->maxSteerAngleDeg) : 0.0f;
            w->mMaxHandBrakeTorque = wc.hasHandbrake ? 4000.0f : 0.0f;
            w->mMaxBrakeTorque = 1800.0f;
            if (wc.driven) drivenWheels.push_back(i);
            vs.mWheels.push_back(w);
        }

        auto* ctrl = new JPH::WheeledVehicleControllerSettings();
        ctrl->mEngine.mMaxTorque = vc->maxEngineTorque;
        ctrl->mEngine.mMaxRPM = vc->maxRpm;
        ctrl->mEngine.mMinRPM = 900.0f;
        ctrl->mTransmission.mMode = JPH::ETransmissionMode::Auto;
        // 按前后驱动轮组配置差速器（支持 AWD 四驱与 FWD/RWD）
        if (drivenWheels.size() >= 2) {
            JPH::VehicleDifferentialSettings dFront;
            dFront.mLeftWheel = drivenWheels[0];
            dFront.mRightWheel = drivenWheels[1];
            dFront.mLimitedSlipRatio = 1.4f;
            dFront.mEngineTorqueRatio = (drivenWheels.size() >= 4) ? 0.5f : 1.0f;
            ctrl->mDifferentials.push_back(dFront);
        }
        if (drivenWheels.size() >= 4) {
            JPH::VehicleDifferentialSettings dRear;
            dRear.mLeftWheel = drivenWheels[2];
            dRear.mRightWheel = drivenWheels[3];
            dRear.mLimitedSlipRatio = 1.4f;
            dRear.mEngineTorqueRatio = 0.5f;
            ctrl->mDifferentials.push_back(dRear);
        }
        vs.mController = ctrl;

        JPH::Ref<JPH::VehicleConstraint> constraint = new JPH::VehicleConstraint(*chassis, vs);
        JPH::Ref<JPH::VehicleCollisionTesterRay> tester = new JPH::VehicleCollisionTesterRay(Layers::MOVING);
        constraint->SetVehicleCollisionTester(tester);

        m_impl->physicsSystem->AddConstraint(constraint);
        m_impl->physicsSystem->AddStepListener(constraint);

        VehicleRuntime vr;
        vr.chassisBodyId = chassis->GetID();
        vr.constraint = std::move(constraint);
        vr.tester = std::move(tester);
        m_impl->vehicles.emplace(packed, std::move(vr));
    }
}

bool PhysicsWorld::InvalidateBody(Entity entity) {
    if (!m_impl->initialized) return false;
    auto it = m_impl->entityToBody.find(entity.Pack());
    if (it == m_impl->entityToBody.end()) return false;
    auto& bi = m_impl->BodyIface();
    if (!it->second.IsInvalid()) {
        m_impl->bodyToMeta.erase(it->second.GetIndexAndSequenceNumber());
        bi.RemoveBody(it->second);
        bi.DestroyBody(it->second);
    }
    m_impl->entityToBody.erase(it);
    return true;
}

int PhysicsWorld::Step(World& world, float deltaTime) {
    if (!m_impl->initialized) return 0;

    SyncBodies(world);

    m_accumulator += std::max(0.0f, std::min(deltaTime, 0.1f));
    int steps = 0;
    constexpr int kMaxSubSteps = 4;
    const JPH::Vec3 gravity = m_impl->physicsSystem->GetGravity();

    while (m_accumulator >= m_fixedTimeStep && steps < kMaxSubSteps) {
        // 1. 推进全部载具控制器输入
        for (auto& kv : m_impl->vehicles) {
            const Entity e = Entity::Unpack(kv.first);
            auto* vc = world.GetComponent<VehicleComponent>(e);
            if (!vc || !kv.second.constraint) continue;
            auto* wvc = static_cast<JPH::WheeledVehicleController*>(kv.second.constraint->GetController());
            if (wvc) {
                wvc->SetDriverInput(vc->throttle, vc->steer, vc->brake, vc->handbrake);
                if (std::fabs(vc->throttle) > 0.01f || std::fabs(vc->steer) > 0.01f) {
                    m_impl->BodyIface().ActivateBody(kv.second.chassisBodyId);
                }
            }
        }

        // 2. 推进虚拟角色（步行 / 爬墙 / 滑翔 / 游泳 / 飞行 + 土狼跳 + 潜行防跌落 + 击退风场）
        for (auto& kv : m_impl->characters) {
            const Entity e = Entity::Unpack(kv.first);
            auto* cc = world.GetComponent<CharacterControllerComponent>(e);
            auto* cv = kv.second.virtualChar.GetPtr();
            if (!cc || !cv) continue;

            cv->UpdateGroundVelocity();
            const bool grounded = (cv->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround);
            const Vec3 curPos = FromJph(cv->GetPosition());
            if (kv.second.hasPrevY) {
                const float dy = curPos.y - kv.second.prevY;
                if (!grounded && dy < 0.0f && cc->movementMode == CharacterMovementMode::Walking) {
                    cc->fallDistance += (-dy);
                } else if (cc->movementMode == CharacterMovementMode::Swimming || cc->movementMode == CharacterMovementMode::Flying) {
                    cc->fallDistance = 0.0f;
                } else if (grounded && kv.second.wasGrounded) {
                    cc->fallDistance = 0.0f;
                }
            }
            kv.second.prevY = curPos.y;
            kv.second.hasPrevY = true;
            kv.second.wasGrounded = grounded;

            if (cc->jumpRequested) {
                cc->jumpBufferTimer = 0.12f;
                cc->jumpRequested = false;
            } else {
                cc->jumpBufferTimer = std::max(0.0f, cc->jumpBufferTimer - m_fixedTimeStep);
            }

            if (grounded) {
                cc->coyoteTimer = 0.10f;
            } else {
                cc->coyoteTimer = std::max(0.0f, cc->coyoteTimer - m_fixedTimeStep);
            }

            Vec3 wishVel(0.0f);
            JPH::CharacterVirtual::ExtendedUpdateSettings extSettings;
            extSettings.mWalkStairsStepUp = JPH::Vec3(0.0f, cc->maxStepHeight, 0.0f);
            extSettings.mStickToFloorStepDown = JPH::Vec3(0.0f, -0.35f, 0.0f);

            switch (cc->movementMode) {
                case CharacterMovementMode::Climbing: {
                    // 攀爬模式：探测前方墙面法线，并将移动输入投影至墙面切空间（W/上沿墙爬升）
                    extSettings.mWalkStairsStepUp = JPH::Vec3::sZero();
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    Vec3 fwdProbe = glm::length2(Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z)) > 1e-4f
                        ? glm::normalize(Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z))
                        : -Vec3(cc->wallNormal.x, 0.0f, cc->wallNormal.z);
                    if (glm::length2(fwdProbe) < 1e-4f) fwdProbe = Vec3(0.0f, 0.0f, -1.0f);
                    const RaycastHit wallHit = Raycast(
                        curPos + Vec3(0.0f, cc->radius * 2.0f, 0.0f),
                        fwdProbe, cc->radius + 0.45f, true, cc->collisionMask, e
                    );
                    if (wallHit.hit && std::abs(wallHit.normal.y) < 0.5f) {
                        cc->wallNormal = glm::normalize(wallHit.normal);
                        const Vec3 wallUp(0.0f, 1.0f, 0.0f);
                        const Vec3 wallRight = glm::normalize(glm::cross(wallUp, cc->wallNormal));
                        const float climbUp = (cc->desiredVerticalVelocity != 0.0f)
                            ? cc->desiredVerticalVelocity
                            : (glm::dot(Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z), -cc->wallNormal) > 0.0f ? cc->climbSpeed : 0.0f);
                        const float strafe = glm::dot(Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z), wallRight);
                        wishVel = wallRight * strafe + wallUp * climbUp - cc->wallNormal * 0.6f;
                        if (cc->jumpBufferTimer > 0.0f) {
                            wishVel = cc->wallNormal * cc->climbSpeed + Vec3(0.0f, cc->jumpSpeed * 0.9f, 0.0f);
                            cc->verticalVelocity = wishVel.y;
                            cc->movementMode = CharacterMovementMode::Walking;
                            cc->jumpBufferTimer = 0.0f;
                        }
                    } else {
                        // 无墙可附着或越过墙顶：自动退出攀爬并给予轻微前跃翻上平台
                        cc->movementMode = CharacterMovementMode::Walking;
                        wishVel = Vec3(cc->desiredVelocity.x, 1.2f, cc->desiredVelocity.z);
                    }
                    break;
                }
                case CharacterMovementMode::Gliding: {
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    if (grounded && cc->windVelocity.y <= 0.5f) {
                        cc->movementMode = CharacterMovementMode::Walking;
                        cc->verticalVelocity = 0.0f;
                        wishVel = Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z);
                    } else {
                        cc->verticalVelocity += gravity.GetY() * cc->glideGravityScale * m_fixedTimeStep;
                        cc->verticalVelocity = std::max(cc->verticalVelocity, -std::max(0.2f, cc->glideMaxFallSpeed));
                        wishVel = Vec3(cc->desiredVelocity.x, cc->verticalVelocity, cc->desiredVelocity.z);
                    }
                    break;
                }
                case CharacterMovementMode::Swimming: {
                    extSettings.mWalkStairsStepUp = JPH::Vec3::sZero();
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    // 浮力 + 阻尼垂直速度
                    const float targetVy = (cc->jumpBufferTimer > 0.0f) ? cc->swimSpeed * 0.9f : cc->desiredVerticalVelocity;
                    cc->verticalVelocity = glm::mix(cc->verticalVelocity, targetVy, std::min(1.0f, m_fixedTimeStep * 8.0f));
                    if (cc->isInWater && curPos.y > cc->waterSurfaceY - 0.1f && cc->verticalVelocity > 0.0f) {
                        cc->verticalVelocity = 0.0f;
                    }
                    wishVel = Vec3(cc->desiredVelocity.x, cc->verticalVelocity, cc->desiredVelocity.z);
                    break;
                }
                case CharacterMovementMode::Flying: {
                    extSettings.mWalkStairsStepUp = JPH::Vec3::sZero();
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    const float targetVy = (cc->jumpBufferTimer > 0.0f) ? cc->flySpeed : cc->desiredVerticalVelocity;
                    cc->verticalVelocity = targetVy;
                    wishVel = Vec3(cc->desiredVelocity.x, cc->verticalVelocity, cc->desiredVelocity.z);
                    break;
                }
                case CharacterMovementMode::Walking:
                default: {
                    if (grounded && cc->verticalVelocity < 0.0f) {
                        cc->verticalVelocity = 0.0f;
                    }
                    if (cc->jumpBufferTimer > 0.0f && (grounded || cc->coyoteTimer > 0.0f)) {
                        cc->verticalVelocity = cc->jumpSpeed;
                        cc->jumpBufferTimer = 0.0f;
                        cc->coyoteTimer = 0.0f;
                        cc->fallDistance = 0.0f;
                    }
                    if (!grounded) {
                        cc->verticalVelocity += gravity.GetY() * cc->gravityScale * m_fixedTimeStep;
                    }
                    Vec3 horizWish(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z);
                    // MC 潜行边缘防跌落：前方脚下无支撑地面时制动水平位移
                    if (cc->sneakEdgeClamp && grounded && glm::length2(horizWish) > 1e-4f) {
                        const Vec3 stepProbe = curPos + glm::normalize(horizWish) * (cc->radius + 0.15f) + Vec3(0.0f, 0.25f, 0.0f);
                        const RaycastHit floorProbe = Raycast(stepProbe, Vec3(0.0f, -1.0f, 0.0f), 0.75f, true, cc->collisionMask, e);
                        if (!floorProbe.hit) {
                            horizWish = Vec3(0.0f);
                        }
                    }
                    wishVel = Vec3(horizWish.x, cc->verticalVelocity, horizWish.z);
                    break;
                }
            }

            // 叠加外部风场与受击击退速度（指数阻尼衰减）
            wishVel += cc->knockbackVelocity + cc->windVelocity;
            const float kbDecay = std::exp(-8.0f * m_fixedTimeStep);
            cc->knockbackVelocity *= kbDecay;
            if (glm::length2(cc->knockbackVelocity) < 1e-4f) cc->knockbackVelocity = Vec3(0.0f);

            cv->SetLinearVelocity(ToJphVec(wishVel));

            const auto bpFilter = m_impl->physicsSystem->GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
            const auto olFilter = m_impl->physicsSystem->GetDefaultLayerFilter(Layers::MOVING);
            class CharBodyFilter final : public JPH::BodyFilter {
            public:
                CharBodyFilter(const std::unordered_map<std::uint32_t, BodyMeta>& meta,
                               const JPH::PhysicsSystem* ps,
                               JPH::BodyID selfId,
                               std::uint16_t myLayer,
                               std::uint16_t myMask)
                    : m_meta(meta), m_ps(ps), m_self(selfId), m_layer(myLayer), m_mask(myMask) {}
                bool ShouldCollide(const JPH::BodyID& id) const override {
                    if (id == m_self) return false;
                    if (const auto* b = m_ps->GetBodyLockInterfaceNoLock().TryGetBody(id)) {
                        if (b->IsSensor()) return false;
                    }
                    auto it = m_meta.find(id.GetIndexAndSequenceNumber());
                    if (it != m_meta.end()) {
                        return ((it->second.layer & m_mask) != 0) && ((m_layer & it->second.mask) != 0);
                    }
                    return true;
                }
            private:
                const std::unordered_map<std::uint32_t, BodyMeta>& m_meta;
                const JPH::PhysicsSystem* m_ps;
                JPH::BodyID m_self;
                std::uint16_t m_layer;
                std::uint16_t m_mask;
            } charFilter(m_impl->bodyToMeta, m_impl->physicsSystem.get(), cv->GetInnerBodyID(), cc->collisionLayer, cc->collisionMask);

            cv->ExtendedUpdate(
                m_fixedTimeStep, gravity, extSettings, bpFilter, olFilter, charFilter, {}, *m_impl->tempAllocator
            );
        }

        // 3. 推进 Jolt 物理世界主步长
        m_impl->physicsSystem->Update(m_fixedTimeStep, 1, m_impl->tempAllocator.get(), m_impl->jobSystem.get());
        m_accumulator -= m_fixedTimeStep;
        ++steps;
    }

    // 4. 将动态刚体、虚拟角色与载具回写至 ECS 组件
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

    for (const auto& kv : m_impl->characters) {
        const Entity e = Entity::Unpack(kv.first);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* cc = world.GetComponent<CharacterControllerComponent>(e);
        const auto* cv = kv.second.virtualChar.GetPtr();
        if (!tf || !cc || !cv) continue;
        tf->position = FromJph(cv->GetPosition());
        tf->dirty = true;
        cc->isGrounded = (cv->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround);
        cc->groundNormal = FromJphVec(cv->GetGroundNormal());
        cc->verticalVelocity = cv->GetLinearVelocity().GetY();
    }

    for (const auto& kv : m_impl->vehicles) {
        const Entity e = Entity::Unpack(kv.first);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* vc = world.GetComponent<VehicleComponent>(e);
        if (!tf || !vc || !kv.second.constraint) continue;

        JPH::RVec3 cPos;
        JPH::Quat cRot;
        bi.GetPositionAndRotation(kv.second.chassisBodyId, cPos, cRot);
        tf->position = FromJph(cPos);
        tf->rotation = FromJph(cRot);
        tf->dirty = true;

        const Vec3 linVel = FromJphVec(bi.GetLinearVelocity(kv.second.chassisBodyId));
        vc->speedKmh = glm::length(linVel) * 3.6f;

        if (const auto* wvc = static_cast<const JPH::WheeledVehicleController*>(kv.second.constraint->GetController())) {
            vc->engineRpm = wvc->GetEngine().GetCurrentRPM();
            vc->currentGear = wvc->GetTransmission().GetCurrentGear();
        }
        for (int i = 0; i < 4; ++i) {
            const JPH::RMat44 wMat = kv.second.constraint->GetWheelWorldTransform(
                static_cast<JPH::uint>(i), JPH::Vec3::sAxisX(), JPH::Vec3::sAxisY()
            );
            vc->wheelWorldPos[static_cast<std::size_t>(i)] = FromJph(wMat.GetTranslation());
            vc->wheelWorldRot[static_cast<std::size_t>(i)] = FromJph(wMat.GetQuaternion());
        }
    }

    TransformSystem::UpdateAll(world);
    return steps;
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
    return FromJphVec(m_impl->physicsSystem->GetGravity());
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
    return FromJphVec(m_impl->BodyIface().GetLinearVelocity(it->second));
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
    return FromJphVec(m_impl->BodyIface().GetAngularVelocity(it->second));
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

bool PhysicsWorld::SetEntityHeightField(
    Entity entity,
    const float* worldSpaceHeights,
    std::uint32_t sampleCount,
    const Vec3& originOffset,
    const Vec3& scale,
    std::uint16_t collisionLayer,
    std::uint16_t collisionMask
) {
    if (!m_impl->initialized || !worldSpaceHeights || sampleCount < 16) return false;
    auto& bi = m_impl->BodyIface();
    const std::uint64_t packed = entity.Pack();

    if (auto it = m_impl->entityToBody.find(packed); it != m_impl->entityToBody.end()) {
        if (!it->second.IsInvalid()) {
            m_impl->bodyToMeta.erase(it->second.GetIndexAndSequenceNumber());
            bi.RemoveBody(it->second);
            bi.DestroyBody(it->second);
        }
        m_impl->entityToBody.erase(it);
    }

    JPH::HeightFieldShapeSettings hfs(worldSpaceHeights, JPH::Vec3(0.0f, 0.0f, 0.0f), ToJphVec(scale), sampleCount);
    hfs.mBlockSize = 4;
    auto res = hfs.Create();
    if (!res.IsValid()) {
        VIPTERRA_LOG_ERROR("Physics", "Failed to create Jolt HeightFieldShape: ", res.GetError().c_str());
        return false;
    }

    JPH::BodyCreationSettings bcs(
        res.Get(), ToJph(originOffset), JPH::Quat::sIdentity(),
        JPH::EMotionType::Static, Layers::NON_MOVING
    );
    bcs.mFriction = 0.85f;
    JPH::Body* body = bi.CreateBody(bcs);
    if (!body) return false;

    const JPH::BodyID id = body->GetID();
    bi.AddBody(id, JPH::EActivation::DontActivate);
    m_impl->entityToBody[packed] = id;
    m_impl->bodyToMeta[id.GetIndexAndSequenceNumber()] = BodyMeta{packed, collisionLayer, collisionMask, false, "Terrain"};
    return true;
}

bool PhysicsWorld::MoveCharacter(World& world, Entity entity, const Vec3& desiredVelocity, bool jump) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    auto* cc = world.GetComponent<CharacterControllerComponent>(entity);
    if (!cc) return false;
    cc->desiredVelocity = Vec3(desiredVelocity.x, 0.0f, desiredVelocity.z);
    cc->desiredVerticalVelocity = desiredVelocity.y;
    if (jump) {
        cc->jumpBufferTimer = 0.12f;
        cc->jumpRequested = false;
    }
    return true;
}

bool PhysicsWorld::SetCharacterMovementMode(World& world, Entity entity, CharacterMovementMode mode) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    auto* cc = world.GetComponent<CharacterControllerComponent>(entity);
    if (!cc) return false;
    cc->movementMode = mode;
    if (mode == CharacterMovementMode::Swimming) {
        cc->isInWater = true;
        SetCharacterStance(world, entity, CharacterStance::Swimming);
    } else if (cc->stance == CharacterStance::Swimming) {
        SetCharacterStance(world, entity, CharacterStance::Standing);
    }
    return true;
}

bool PhysicsWorld::ApplyCharacterKnockback(World& world, Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    auto* cc = world.GetComponent<CharacterControllerComponent>(entity);
    if (!cc) return false;
    cc->knockbackVelocity += velocity;
    if (velocity.y > 0.1f) {
        cc->verticalVelocity = std::max(cc->verticalVelocity, velocity.y);
    }
    return true;
}

bool PhysicsWorld::SetCharacterStance(World& world, Entity entity, CharacterStance newStance) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    SyncBodies(world);
    auto* cc = world.GetComponent<CharacterControllerComponent>(entity);
    auto it = m_impl->characters.find(entity.Pack());
    if (!cc || it == m_impl->characters.end() || !it->second.virtualChar) return false;

    if (cc->stance == newStance) return true;
    auto* cv = it->second.virtualChar.GetPtr();
    const float newH = GetStanceTotalHeight(*cc, newStance);
    auto newShape = MakeCharacterCapsuleShape(cc->radius, newH);

    const auto bpFilter = m_impl->physicsSystem->GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
    const auto olFilter = m_impl->physicsSystem->GetDefaultLayerFilter(Layers::MOVING);
    class CharStanceFilter final : public JPH::BodyFilter {
    public:
        CharStanceFilter(const std::unordered_map<std::uint32_t, BodyMeta>& meta,
                         const JPH::PhysicsSystem* ps,
                         JPH::BodyID selfId,
                         std::uint16_t myLayer,
                         std::uint16_t myMask)
            : m_meta(meta), m_ps(ps), m_self(selfId), m_layer(myLayer), m_mask(myMask) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            if (id == m_self) return false;
            if (const auto* b = m_ps->GetBodyLockInterfaceNoLock().TryGetBody(id)) {
                if (b->IsSensor()) return false;
            }
            auto it = m_meta.find(id.GetIndexAndSequenceNumber());
            if (it != m_meta.end()) {
                return ((it->second.layer & m_mask) != 0) && ((m_layer & it->second.mask) != 0);
            }
            return true;
        }
    private:
        const std::unordered_map<std::uint32_t, BodyMeta>& m_meta;
        const JPH::PhysicsSystem* m_ps;
        JPH::BodyID m_self;
        std::uint16_t m_layer;
        std::uint16_t m_mask;
    } selfFilter(m_impl->bodyToMeta, m_impl->physicsSystem.get(), cv->GetInnerBodyID(), cc->collisionLayer, cc->collisionMask);

    // 仅允许 <= 3cm 的地面接触余量；若头顶低矮障碍嵌入超过 3cm 则 SetShape 返回 false 拒绝起身
    if (!cv->SetShape(newShape, 0.03f, bpFilter, olFilter, selfFilter, {}, *m_impl->tempAllocator)) {
        return false;
    }
    cv->SetInnerBodyShape(newShape);
    cc->stance = newStance;
    it->second.activeStance = newStance;
    it->second.height = newH;
    return true;
}

bool PhysicsWorld::TeleportCharacter(World& world, Entity entity, const Vec3& position) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    SyncBodies(world);
    if (auto* tf = world.GetComponent<TransformComponent>(entity)) {
        tf->position = position;
        tf->dirty = true;
    }
    auto it = m_impl->characters.find(entity.Pack());
    if (it == m_impl->characters.end() || !it->second.virtualChar) return false;
    it->second.virtualChar->SetPosition(ToJph(position));
    return true;
}

bool PhysicsWorld::SetVehicleControls(World& world, Entity entity, float throttle, float steer, float brake, float handbrake) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    auto* vc = world.GetComponent<VehicleComponent>(entity);
    if (!vc) return false;
    vc->throttle = std::clamp(throttle, -1.0f, 1.0f);
    vc->steer = std::clamp(steer, -1.0f, 1.0f);
    vc->brake = std::clamp(brake, 0.0f, 1.0f);
    vc->handbrake = std::clamp(handbrake, 0.0f, 1.0f);
    return true;
}

RaycastHit PhysicsWorld::Raycast(
    const Vec3& origin,
    const Vec3& direction,
    float maxDistance,
    bool ignoreTriggers,
    std::uint16_t layerMask,
    Entity ignoreEntity
) const {
    RaycastHit out;
    if (!m_impl->initialized || maxDistance <= 0.0f) return out;
    const float len = glm::length(direction);
    if (len < 1e-6f) return out;
    const Vec3 dir = direction / len;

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
    } olFilter(ignoreTriggers);

    class MaskBodyFilter final : public JPH::BodyFilter {
    public:
        MaskBodyFilter(const std::unordered_map<std::uint32_t, BodyMeta>& meta, std::uint16_t mask, std::uint64_t ignorePacked)
            : m_meta(meta), m_mask(mask), m_ignore(ignorePacked) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            auto it = m_meta.find(id.GetIndexAndSequenceNumber());
            if (it == m_meta.end()) return true;
            if (m_ignore != Entity::Null().Pack() && it->second.entityPacked == m_ignore) return false;
            return (it->second.layer & m_mask) != 0;
        }
    private:
        const std::unordered_map<std::uint32_t, BodyMeta>& m_meta;
        std::uint16_t m_mask;
        std::uint64_t m_ignore;
    } bodyFilter(m_impl->bodyToMeta, layerMask, ignoreEntity.Pack());

    if (!m_impl->physicsSystem->GetNarrowPhaseQuery().CastRay(ray, hit, {}, olFilter, bodyFilter)) {
        return out;
    }

    out.hit = true;
    out.distance = hit.mFraction * maxDistance;
    out.point = origin + dir * out.distance;

    if (auto it = m_impl->bodyToMeta.find(hit.mBodyID.GetIndexAndSequenceNumber()); it != m_impl->bodyToMeta.end()) {
        out.entity = Entity::Unpack(it->second.entityPacked);
        out.hitboxTag = it->second.hitboxTag;
        out.collisionLayer = it->second.layer;
    }
    JPH::BodyLockRead lock(m_impl->physicsSystem->GetBodyLockInterface(), hit.mBodyID);
    if (lock.Succeeded()) {
        const JPH::Vec3 n = lock.GetBody().GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ToJph(out.point));
        out.normal = FromJphVec(n);
    }
    return out;
}

RaycastHit PhysicsWorld::SphereCast(
    const Vec3& origin,
    float radius,
    const Vec3& direction,
    float maxDistance,
    std::uint16_t layerMask,
    Entity ignoreEntity
) const {
    RaycastHit out;
    if (!m_impl->initialized || radius <= 0.0f || maxDistance <= 0.0f) return out;
    const float len = glm::length(direction);
    if (len < 1e-6f) return out;
    const Vec3 dir = direction / len;

    JPH::SphereShape sphere(radius);
    JPH::RShapeCast shapeCast = JPH::RShapeCast::sFromWorldTransform(
        &sphere, JPH::Vec3::sReplicate(1.0f), JPH::RMat44::sTranslation(ToJph(origin)), ToJphVec(dir * maxDistance)
    );
    JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> collector;

    class MaskBodyFilter final : public JPH::BodyFilter {
    public:
        MaskBodyFilter(const std::unordered_map<std::uint32_t, BodyMeta>& meta, std::uint16_t mask, std::uint64_t ignorePacked)
            : m_meta(meta), m_mask(mask), m_ignore(ignorePacked) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            auto it = m_meta.find(id.GetIndexAndSequenceNumber());
            if (it == m_meta.end()) return true;
            if (m_ignore != Entity::Null().Pack() && it->second.entityPacked == m_ignore) return false;
            return (it->second.layer & m_mask) != 0;
        }
    private:
        const std::unordered_map<std::uint32_t, BodyMeta>& m_meta;
        std::uint16_t m_mask;
        std::uint64_t m_ignore;
    } bodyFilter(m_impl->bodyToMeta, layerMask, ignoreEntity.Pack());

    m_impl->physicsSystem->GetNarrowPhaseQuery().CastShape(
        shapeCast, JPH::ShapeCastSettings(), JPH::RVec3::sZero(), collector, {}, {}, bodyFilter
    );
    if (!collector.HadHit()) return out;

    const auto& h = collector.mHit;
    out.hit = true;
    out.distance = h.mFraction * maxDistance;
    out.point = FromJphVec(h.mContactPointOn2);
    const float nLenSq = h.mPenetrationAxis.LengthSq();
    if (nLenSq > 1e-8f) {
        out.normal = -FromJphVec(h.mPenetrationAxis.Normalized());
    }
    if (auto it = m_impl->bodyToMeta.find(h.mBodyID2.GetIndexAndSequenceNumber()); it != m_impl->bodyToMeta.end()) {
        out.entity = Entity::Unpack(it->second.entityPacked);
        out.hitboxTag = it->second.hitboxTag;
        out.collisionLayer = it->second.layer;
    }
    return out;
}

std::vector<Entity> PhysicsWorld::OverlapSphere(const Vec3& center, float radius, std::uint16_t layerMask) const {
    std::vector<Entity> result;
    if (!m_impl->initialized || radius <= 0.0f) return result;

    JPH::SphereShape sphere(radius);
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
    JPH::RMat44 transform = JPH::RMat44::sTranslation(ToJph(center));
    m_impl->physicsSystem->GetNarrowPhaseQuery().CollideShape(
        &sphere, JPH::Vec3::sReplicate(1.0f), transform, JPH::CollideShapeSettings(), JPH::RVec3::sZero(), collector
    );

    for (const auto& hit : collector.mHits) {
        auto it = m_impl->bodyToMeta.find(hit.mBodyID2.GetIndexAndSequenceNumber());
        if (it != m_impl->bodyToMeta.end() && (it->second.layer & layerMask) != 0) {
            const Entity e = Entity::Unpack(it->second.entityPacked);
            if (std::find(result.begin(), result.end(), e) == result.end()) {
                result.push_back(e);
            }
        }
    }
    return result;
}

std::vector<Entity> PhysicsWorld::OverlapBox(const Vec3& center, const Vec3& halfExtents, const Quat& rotation, std::uint16_t layerMask) const {
    std::vector<Entity> result;
    if (!m_impl->initialized) return result;
    const Vec3 he = glm::max(halfExtents, Vec3(0.01f));
    JPH::BoxShape box(ToJphVec(he));
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
    JPH::RMat44 transform = JPH::RMat44::sRotationTranslation(ToJph(rotation), ToJph(center));
    m_impl->physicsSystem->GetNarrowPhaseQuery().CollideShape(
        &box, JPH::Vec3::sReplicate(1.0f), transform, JPH::CollideShapeSettings(), JPH::RVec3::sZero(), collector
    );
    for (const auto& hit : collector.mHits) {
        auto it = m_impl->bodyToMeta.find(hit.mBodyID2.GetIndexAndSequenceNumber());
        if (it != m_impl->bodyToMeta.end() && (it->second.layer & layerMask) != 0) {
            const Entity e = Entity::Unpack(it->second.entityPacked);
            if (std::find(result.begin(), result.end(), e) == result.end()) {
                result.push_back(e);
            }
        }
    }
    return result;
}

std::vector<Entity> PhysicsWorld::OverlapCone(
    const Vec3& origin,
    const Vec3& forward,
    float radius,
    float halfAngleDeg,
    std::uint16_t layerMask,
    Entity ignoreEntity
) const {
    std::vector<Entity> result;
    if (!m_impl->initialized || radius <= 0.0f) return result;
    const float fLen = glm::length(forward);
    const Vec3 fwd = (fLen > 1e-6f) ? (forward / fLen) : Vec3(0.0f, 0.0f, -1.0f);
    const float cosHalf = std::cos(glm::radians(std::clamp(halfAngleDeg, 0.0f, 180.0f)));
    const auto& bi = m_impl->physicsSystem->GetBodyLockInterfaceNoLock();

    for (Entity e : OverlapSphere(origin, radius, layerMask)) {
        if (e == ignoreEntity) continue;
        JPH::BodyID bid;
        if (auto it = m_impl->entityToBody.find(e.Pack()); it != m_impl->entityToBody.end()) {
            bid = it->second;
        } else if (auto cit = m_impl->characters.find(e.Pack()); cit != m_impl->characters.end() && cit->second.virtualChar) {
            bid = cit->second.virtualChar->GetInnerBodyID();
        }
        if (bid.IsInvalid()) continue;
        if (const JPH::Body* b = bi.TryGetBody(bid)) {
            const Vec3 pos = FromJph(b->GetPosition());
            const Vec3 toTarget = pos - origin;
            const float dist = glm::length(toTarget);
            if (dist < 1e-4f || glm::dot(toTarget / dist, fwd) >= cosHalf) {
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
    return m_impl->entityToBody.size() + m_impl->characters.size() + m_impl->vehicles.size();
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
