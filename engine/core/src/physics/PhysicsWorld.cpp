/**
 * @file PhysicsWorld.cpp
 * @brief 基于 JoltPhysics v5.3.0 的高性能 3D 物理世界实现
 */

#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemWithBarrier.h>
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
#include <Jolt/Physics/Collision/Shape/ScaledShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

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

/// 桥接 JoltPhysics 作业系统至全局 JobSystem，避免再起第二套工作线程池造成核间抢占
class VipterraJoltJobSystem final : public JPH::JobSystemWithBarrier {
public:
    VipterraJoltJobSystem() : JPH::JobSystemWithBarrier(JPH::cMaxPhysicsBarriers) {}
    ~VipterraJoltJobSystem() override {
        // 等待所有已派发到全局 JobSystem 的回调彻底完成 Release()，防止析构后调用 FreeJob 悬垂
        while (m_inFlightJobs.load(std::memory_order_acquire) > 0) {
            std::this_thread::yield();
        }
    }

    int GetMaxConcurrency() const override {
        return std::max(1, std::min<int>(static_cast<int>(::vipterra::JobSystem::Instance().GetWorkerCount()), 8));
    }

    JPH::JobHandle CreateJob(
        const char* inName,
        JPH::ColorArg inColor,
        const JobFunction& inJobFunction,
        JPH::uint32 inNumDependencies = 0
    ) override {
        auto* job = new Job(inName, inColor, this, inJobFunction, inNumDependencies);
        JPH::JobHandle handle(job);
        if (inNumDependencies == 0) {
            QueueJob(job);
        }
        return handle;
    }

protected:
    void QueueJob(Job* inJob) override {
        inJob->AddRef();
        m_inFlightJobs.fetch_add(1, std::memory_order_relaxed);
        const bool queued = ::vipterra::JobSystem::Instance().Dispatch(::vipterra::JobPriority::High, [this, inJob]() {
            inJob->Execute();
            inJob->Release();
            m_inFlightJobs.fetch_sub(1, std::memory_order_release);
        });
        if (!queued) {
            inJob->Execute();
            inJob->Release();
            m_inFlightJobs.fetch_sub(1, std::memory_order_release);
        }
    }

    void QueueJobs(Job** inJobs, JPH::uint inNumJobs) override {
        if (inNumJobs == 0) return;
        std::vector<std::function<void()>> batch;
        batch.reserve(inNumJobs);
        m_inFlightJobs.fetch_add(static_cast<int>(inNumJobs), std::memory_order_relaxed);
        for (JPH::uint i = 0; i < inNumJobs; ++i) {
            Job* j = inJobs[i];
            j->AddRef();
            batch.emplace_back([this, j]() {
                j->Execute();
                j->Release();
                m_inFlightJobs.fetch_sub(1, std::memory_order_release);
            });
        }
        if (!::vipterra::JobSystem::Instance().DispatchBatch(::vipterra::JobPriority::High, batch)) {
            for (auto& fn : batch) {
                if (fn) fn();
            }
        }
    }

    void FreeJob(Job* inJob) override {
        delete inJob;
    }

private:
    std::atomic<int> m_inFlightJobs{0};
};

struct JoltGlobalsPin {
    JoltGlobalsPin();
    ~JoltGlobalsPin();
    JoltGlobalsPin(const JoltGlobalsPin&) = delete;
    JoltGlobalsPin& operator=(const JoltGlobalsPin&) = delete;
};

struct OpaqueJoltShape {
    std::shared_ptr<JoltGlobalsPin> joltPin;
    JPH::ShapeRefC shape;
};

inline JPH::RVec3 ToJph(const Vec3& v) { return JPH::RVec3(v.x, v.y, v.z); }
inline JPH::Vec3 ToJphVec(const Vec3& v) { return JPH::Vec3(v.x, v.y, v.z); }
inline JPH::Quat ToJph(const Quat& q) {
    const float l2 = glm::length2(q);
    const Quat n = (l2 > 1e-8f) ? glm::normalize(q) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
    return JPH::Quat(n.x, n.y, n.z, n.w);
}
inline Vec3 FromJph(const JPH::RVec3& v) {
    return Vec3(static_cast<float>(v.GetX()), static_cast<float>(v.GetY()), static_cast<float>(v.GetZ()));
}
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
    auto cap = new JPH::CapsuleShape(halfHeight, r);
    JPH::RotatedTranslatedShapeSettings rt(JPH::Vec3(0.0f, halfHeight + r, 0.0f), JPH::Quat::sIdentity(), cap);
    return rt.Create().Get();
}

struct QuantizedKey {
    std::int64_t a = 0;
    std::int64_t b = 0;
    std::int64_t c = 0;
    bool operator==(const QuantizedKey& o) const noexcept {
        return a == o.a && b == o.b && c == o.c;
    }
};

struct QuantizedKeyHash {
    std::size_t operator()(const QuantizedKey& k) const noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        auto mix = [&](std::int64_t v) noexcept {
            h ^= static_cast<std::uint64_t>(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        mix(k.a);
        mix(k.b);
        mix(k.c);
        return static_cast<std::size_t>(h);
    }
};

QuantizedKey MakeQuantizedKey(float a, float b, float c) noexcept {
    return QuantizedKey{
        static_cast<std::int64_t>(std::llround(static_cast<double>(a) * 1000.0)),
        static_cast<std::int64_t>(std::llround(static_cast<double>(b) * 1000.0)),
        static_cast<std::int64_t>(std::llround(static_cast<double>(c) * 1000.0))
    };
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

JoltGlobalsPin::JoltGlobalsPin() { AcquireJoltGlobals(); }
JoltGlobalsPin::~JoltGlobalsPin() { ReleaseJoltGlobals(); }

} // namespace

struct BodySlot {
    std::uint64_t entityPacked = 0;
    std::uint32_t sequenceNumber = 0;
    std::uint16_t layer = 0x0001;
    std::uint16_t mask = 0xFFFF;
    bool isTrigger = false;
    bool occupied = false;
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
    std::unique_ptr<JPH::BodyFilter> wheelBodyFilter;
    JPH::Ref<JPH::VehicleCollisionTesterRay> tester;
    JPH::Ref<JPH::VehicleConstraint> constraint;
};

struct PhysicsWorld::Impl {
    EventBus* eventBus = nullptr;
    AssetManager* assets = nullptr;
    PhysicsWorldConfig config{};
    bool initialized = false;

    BPLayerInterfaceImpl bpLayerInterface;
    ObjectVsBroadPhaseLayerFilterImpl objVsBpFilter;
    ObjectLayerPairFilterImpl objPairFilter;

    std::unique_ptr<JPH::TempAllocatorImplWithMallocFallback> tempAllocator;
    std::unique_ptr<VipterraJoltJobSystem> jobSystem;
    std::unique_ptr<JPH::PhysicsSystem> physicsSystem;

    struct SyncedBodyState {
        std::uint64_t configHash = 0;
        BodyMotionType motionType = BodyMotionType::Dynamic;
        bool isTrigger = false;
        Vec3 centerOffset{0.0f};
    };

    // 预分配到 maxBodies 的扁平 O(1) 槽位表：仅主线程修改结构，工作线程可无锁读取 layer/mask
    std::vector<BodySlot> bodySlots;
    std::unordered_map<std::uint64_t, JPH::BodyID> entityToBody;
    std::unordered_map<std::uint64_t, SyncedBodyState> bodyStates;
    std::unordered_set<std::uint64_t> customCompoundEntities;
    std::vector<std::uint64_t> kinematicEntities;
    std::unordered_map<std::uint64_t, CharacterRuntime> characters;
    std::unordered_map<std::uint64_t, std::uint64_t> characterConfigHashes;
    std::unordered_map<std::uint64_t, VehicleRuntime> vehicles;
    std::unordered_map<std::uint64_t, std::uint64_t> vehicleConfigHashes;

    static void HashBytes(std::uint64_t& h, const void* ptr, std::size_t len) noexcept {
        const auto* p = static_cast<const std::uint8_t*>(ptr);
        for (std::size_t i = 0; i < len; ++i) {
            h ^= static_cast<std::uint64_t>(p[i]);
            h *= 1099511628211ULL;
        }
    }

    static void HashString(std::uint64_t& h, const std::string& s) noexcept {
        const std::uint64_t len = s.size();
        HashBytes(h, &len, sizeof(len));
        if (!s.empty()) HashBytes(h, s.data(), s.size());
    }

    static std::uint64_t ComputeBodyConfigHash(
        const RigidBodyComponent& rb,
        const ColliderComponent& col,
        const Vec3& absScale,
        std::uint64_t meshRev
    ) noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        HashBytes(h, &rb.motionType, sizeof(rb.motionType));
        HashBytes(h, &rb.mass, sizeof(rb.mass));
        HashBytes(h, &rb.linearDamping, sizeof(rb.linearDamping));
        HashBytes(h, &rb.angularDamping, sizeof(rb.angularDamping));
        HashBytes(h, &rb.friction, sizeof(rb.friction));
        HashBytes(h, &rb.restitution, sizeof(rb.restitution));
        HashBytes(h, &rb.gravityFactor, sizeof(rb.gravityFactor));
        HashBytes(h, &rb.useGravity, sizeof(rb.useGravity));
        HashBytes(h, &rb.allowSleep, sizeof(rb.allowSleep));
        HashBytes(h, &rb.enableCCD, sizeof(rb.enableCCD));
        HashBytes(h, &col.shapeType, sizeof(col.shapeType));
        HashBytes(h, &col.boxHalfExtents, sizeof(col.boxHalfExtents));
        HashBytes(h, &col.sphereRadius, sizeof(col.sphereRadius));
        HashBytes(h, &col.capsuleHalfHeight, sizeof(col.capsuleHalfHeight));
        HashBytes(h, &col.capsuleRadius, sizeof(col.capsuleRadius));
        HashBytes(h, &col.cylinderHalfHeight, sizeof(col.cylinderHalfHeight));
        HashBytes(h, &col.cylinderRadius, sizeof(col.cylinderRadius));
        HashBytes(h, &col.centerOffset, sizeof(col.centerOffset));
        HashBytes(h, &col.isTrigger, sizeof(col.isTrigger));
        HashBytes(h, &col.collisionLayer, sizeof(col.collisionLayer));
        HashBytes(h, &col.collisionMask, sizeof(col.collisionMask));
        HashBytes(h, &absScale, sizeof(absScale));
        HashBytes(h, &meshRev, sizeof(meshRev));
        HashString(h, col.meshAssetKey);
        HashString(h, col.hitboxTag);
        return h;
    }

    static std::uint64_t ComputeCharConfigHash(const CharacterControllerComponent& cc) noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        HashBytes(h, &cc.radius, sizeof(cc.radius));
        HashBytes(h, &cc.standingHeight, sizeof(cc.standingHeight));
        HashBytes(h, &cc.crouchHeight, sizeof(cc.crouchHeight));
        HashBytes(h, &cc.proneHeight, sizeof(cc.proneHeight));
        HashBytes(h, &cc.swimHeight, sizeof(cc.swimHeight));
        HashBytes(h, &cc.maxSlopeAngleDeg, sizeof(cc.maxSlopeAngleDeg));
        HashBytes(h, &cc.mass, sizeof(cc.mass));
        HashBytes(h, &cc.collisionLayer, sizeof(cc.collisionLayer));
        HashBytes(h, &cc.collisionMask, sizeof(cc.collisionMask));
        return h;
    }

    static std::uint64_t ComputeVehicleConfigHash(const VehicleComponent& vc) noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        HashBytes(h, &vc.chassisHalfExtents, sizeof(vc.chassisHalfExtents));
        HashBytes(h, &vc.chassisMass, sizeof(vc.chassisMass));
        HashBytes(h, &vc.centerOfMassDrop, sizeof(vc.centerOfMassDrop));
        HashBytes(h, &vc.maxEngineTorque, sizeof(vc.maxEngineTorque));
        HashBytes(h, &vc.maxRpm, sizeof(vc.maxRpm));
        HashBytes(h, &vc.maxSteerAngleDeg, sizeof(vc.maxSteerAngleDeg));
        HashBytes(h, &vc.collisionLayer, sizeof(vc.collisionLayer));
        HashBytes(h, &vc.collisionMask, sizeof(vc.collisionMask));
        for (const auto& wc : vc.wheels) {
            HashBytes(h, &wc.position, sizeof(wc.position));
            HashBytes(h, &wc.radius, sizeof(wc.radius));
            HashBytes(h, &wc.width, sizeof(wc.width));
            HashBytes(h, &wc.suspensionMinLength, sizeof(wc.suspensionMinLength));
            HashBytes(h, &wc.suspensionMaxLength, sizeof(wc.suspensionMaxLength));
            HashBytes(h, &wc.suspensionFrequency, sizeof(wc.suspensionFrequency));
            HashBytes(h, &wc.suspensionDamping, sizeof(wc.suspensionDamping));
            HashBytes(h, &wc.steerable, sizeof(wc.steerable));
            HashBytes(h, &wc.driven, sizeof(wc.driven));
            HashBytes(h, &wc.hasHandbrake, sizeof(wc.hasHandbrake));
        }
        return h;
    }

    void SyncKinematicBodiesImpl(World& world, bool useMoveKinematic, float fixedDt) {
        if (kinematicEntities.empty()) return;
        auto& bi = BodyIface();
        for (std::uint64_t packed : kinematicEntities) {
            const Entity e = Entity::Unpack(packed);
            if (!world.IsAlive(e)) continue;
            auto bIt = entityToBody.find(packed);
            if (bIt == entityToBody.end() || bIt->second.IsInvalid()) continue;
            const auto* col = world.GetComponent<ColliderComponent>(e);
            if (!col) continue;

            const Mat4 worldMat = TransformSystem::ComputeWorldMatrix(world, e);
            Vec3 worldPos{0.0f}, worldScale{1.0f};
            Quat worldRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(worldMat, worldPos, worldRot, worldScale);
            const Vec3 finalPos = worldPos + worldRot * col->centerOffset;

            JPH::RVec3 curPos;
            JPH::Quat curRot;
            bi.GetPositionAndRotation(bIt->second, curPos, curRot);
            const Vec3 curP = FromJph(curPos);
            const Quat curQ = FromJph(curRot);
            if (glm::length2(finalPos - curP) > 1e-8f || std::abs(glm::dot(worldRot, curQ)) < 0.999999f) {
                if (useMoveKinematic) {
                    bi.MoveKinematic(bIt->second, ToJph(finalPos), ToJph(worldRot), fixedDt);
                } else {
                    bi.SetPositionAndRotation(bIt->second, ToJph(finalPos), ToJph(worldRot), JPH::EActivation::Activate);
                }
            }
        }
    }

    // 无锁休眠追踪位图：记录本步从活跃转入休眠的刚体以完成最终静止位姿回写
    std::unique_ptr<std::atomic<std::uint64_t>[]> justDeactivatedWords;
    std::size_t justDeactivatedWordCount = 0;

    // 结构版本门控与负缓存
    std::uint64_t syncedRbVer = 0;
    std::uint64_t syncedColVer = 0;
    std::uint64_t syncedCharVer = 0;
    std::uint64_t syncedVehVer = 0;
    std::uint64_t syncedTerrainVer = 0;
    std::uint64_t syncedAssetGen = 0;
    bool needsSync = true;
    std::unordered_map<std::uint64_t, std::uint64_t> failedMeshColVersions;

    // 形状缓存（单位缩放 MeshShape + 量化基础图元）
    struct CachedMeshShape {
        std::uint64_t revision = 0;
        JPH::ShapeRefC unitShape;
    };
    std::unordered_map<std::string, CachedMeshShape> meshShapeCache;
    std::unordered_map<QuantizedKey, JPH::ShapeRefC, QuantizedKeyHash> boxShapeCache;
    std::unordered_map<QuantizedKey, JPH::ShapeRefC, QuantizedKeyHash> sphereShapeCache;
    std::unordered_map<QuantizedKey, JPH::ShapeRefC, QuantizedKeyHash> capsuleShapeCache;
    std::unordered_map<QuantizedKey, JPH::ShapeRefC, QuantizedKeyHash> cylinderShapeCache;

    std::mutex eventMutex;
    std::vector<PhysicsContactEvent> pendingEvents;

    inline const BodySlot* LookupSlot(const JPH::BodyID& id) const noexcept {
        if (id.IsInvalid()) return nullptr;
        const std::uint32_t idx = id.GetIndex();
        if (idx >= bodySlots.size()) return nullptr;
        const BodySlot& slot = bodySlots[idx];
        return (slot.occupied && slot.sequenceNumber == id.GetSequenceNumber()) ? &slot : nullptr;
    }

    inline void RegisterSlot(const JPH::BodyID& id, BodySlot slot) {
        const std::uint32_t idx = id.GetIndex();
        if (idx >= bodySlots.size()) return;
        slot.sequenceNumber = id.GetSequenceNumber();
        slot.occupied = true;
        bodySlots[idx] = std::move(slot);
    }

    inline void ClearSlot(const JPH::BodyID& id) noexcept {
        if (id.IsInvalid()) return;
        const std::uint32_t idx = id.GetIndex();
        if (idx < bodySlots.size()) {
            bodySlots[idx].occupied = false;
            bodySlots[idx].entityPacked = 0;
            bodySlots[idx].hitboxTag.clear();
        }
    }

    class ActivationListenerImpl final : public JPH::BodyActivationListener {
    public:
        explicit ActivationListenerImpl(Impl* owner) : m_owner(owner) {}
        void OnBodyActivated(const JPH::BodyID& /*inBodyID*/, JPH::uint64 /*inBodyUserData*/) override {}
        void OnBodyDeactivated(const JPH::BodyID& inBodyID, JPH::uint64 /*inBodyUserData*/) override {
            const std::uint32_t idx = inBodyID.GetIndex();
            const std::size_t wordIdx = idx >> 6;
            if (wordIdx < m_owner->justDeactivatedWordCount) {
                m_owner->justDeactivatedWords[wordIdx].fetch_or(1ULL << (idx & 63u), std::memory_order_release);
            }
        }
    private:
        Impl* m_owner = nullptr;
    };

    class ContactListenerImpl final : public JPH::ContactListener {
    public:
        explicit ContactListenerImpl(Impl* owner) : m_owner(owner) {}

        JPH::ValidateResult OnContactValidate(
            const JPH::Body& b1,
            const JPH::Body& b2,
            JPH::RVec3Arg /*baseOffset*/,
            const JPH::CollideShapeResult& /*result*/
        ) override {
            const BodySlot* s1 = m_owner->LookupSlot(b1.GetID());
            const BodySlot* s2 = m_owner->LookupSlot(b2.GetID());
            if (s1 && s2) {
                const bool match12 = (s1->layer & s2->mask) != 0;
                const bool match21 = (s2->layer & s1->mask) != 0;
                if (!match12 || !match21) {
                    return JPH::ValidateResult::RejectAllContactsForThisBodyPair;
                }
            }
            return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
        }

        void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2,
                            const JPH::ContactManifold& manifold,
                            JPH::ContactSettings& /*settings*/) override {
            const JPH::BodyID idA = b1.GetID();
            const JPH::BodyID idB = b2.GetID();
            const BodySlot* sA = m_owner->LookupSlot(idA);
            const BodySlot* sB = m_owner->LookupSlot(idB);
            if (!sA || !sB) return;

            const bool isTrigger = b1.IsSensor() || b2.IsSensor();
            const Entity eA = Entity::Unpack(sA->entityPacked);
            const Entity eB = Entity::Unpack(sB->entityPacked);
            {
                const SubShapePairKey k = MakePairKey(idA, manifold.mSubShapeID1, idB, manifold.mSubShapeID2);
                std::lock_guard<std::mutex> lock(m_contactMutex);
                m_activeContacts[k] = ActiveContactEntry{eA, eB, isTrigger};
            }
            const PhysicsEventType enterType = isTrigger ? PhysicsEventType::TriggerEnter : PhysicsEventType::CollisionEnter;
            const Vec3 pt = FromJph(manifold.GetWorldSpaceContactPointOn1(0));
            const Vec3 nrm = FromJphVec(manifold.mWorldSpaceNormal);
            std::lock_guard<std::mutex> lock(m_owner->eventMutex);
            m_owner->pendingEvents.push_back({enterType, eA, eB, pt, nrm});
        }

        void OnContactRemoved(const JPH::SubShapeIDPair& subShapePair) override {
            const JPH::BodyID idA = subShapePair.GetBody1ID();
            const JPH::BodyID idB = subShapePair.GetBody2ID();
            ActiveContactEntry entry{};
            bool found = false;
            {
                const SubShapePairKey k = MakePairKey(idA, subShapePair.GetSubShapeID1(), idB, subShapePair.GetSubShapeID2());
                std::lock_guard<std::mutex> lock(m_contactMutex);
                if (auto it = m_activeContacts.find(k); it != m_activeContacts.end()) {
                    entry = it->second;
                    m_activeContacts.erase(it);
                    found = true;
                }
            }
            if (!found) {
                const BodySlot* sA = m_owner->LookupSlot(idA);
                const BodySlot* sB = m_owner->LookupSlot(idB);
                if (!sA || !sB) return;
                entry.eA = Entity::Unpack(sA->entityPacked);
                entry.eB = Entity::Unpack(sB->entityPacked);
                entry.isTrigger = sA->isTrigger || sB->isTrigger;
            }

            const PhysicsEventType exitType = entry.isTrigger
                ? PhysicsEventType::TriggerExit
                : PhysicsEventType::CollisionExit;
            std::lock_guard<std::mutex> lock(m_owner->eventMutex);
            m_owner->pendingEvents.push_back({exitType, entry.eA, entry.eB, Vec3(0.0f), Vec3(0.0f, 1.0f, 0.0f)});
        }

        void ClearActiveContacts() {
            std::lock_guard<std::mutex> lock(m_contactMutex);
            m_activeContacts.clear();
        }

    private:
        struct SubShapePairKey {
            std::uint32_t b1 = 0;
            std::uint32_t s1 = 0;
            std::uint32_t b2 = 0;
            std::uint32_t s2 = 0;
            bool operator==(const SubShapePairKey& o) const noexcept {
                return b1 == o.b1 && s1 == o.s1 && b2 == o.b2 && s2 == o.s2;
            }
        };
        struct SubShapePairKeyHash {
            std::size_t operator()(const SubShapePairKey& k) const noexcept {
                std::uint64_t h = 14695981039346656037ULL;
                auto mix = [&](std::uint32_t v) noexcept {
                    h ^= static_cast<std::uint64_t>(v) + 0x9e3779b9u + (h << 6) + (h >> 2);
                };
                mix(k.b1); mix(k.s1); mix(k.b2); mix(k.s2);
                return static_cast<std::size_t>(h);
            }
        };
        struct ActiveContactEntry {
            Entity eA = Entity::Null();
            Entity eB = Entity::Null();
            bool isTrigger = false;
        };
        static SubShapePairKey MakePairKey(const JPH::BodyID& id1, const JPH::SubShapeID& sub1,
                                            const JPH::BodyID& id2, const JPH::SubShapeID& sub2) noexcept {
            const std::uint32_t a = id1.GetIndexAndSequenceNumber();
            const std::uint32_t sa = sub1.GetValue();
            const std::uint32_t b = id2.GetIndexAndSequenceNumber();
            const std::uint32_t sb = sub2.GetValue();
            if (b < a || (b == a && sb < sa)) {
                return SubShapePairKey{b, sb, a, sa};
            }
            return SubShapePairKey{a, sa, b, sb};
        }

        Impl* m_owner = nullptr;
        std::mutex m_contactMutex;
        std::unordered_map<SubShapePairKey, ActiveContactEntry, SubShapePairKeyHash> m_activeContacts;
    };

    std::unique_ptr<ActivationListenerImpl> activationListener;
    std::unique_ptr<ContactListenerImpl> contactListener;

    JPH::BodyInterface& BodyIface() { return physicsSystem->GetBodyInterface(); }
    const JPH::BodyInterface& BodyIface() const { return physicsSystem->GetBodyInterface(); }

    JPH::ShapeRefC GetOrCreatePrimitiveShape(const ColliderComponent& col, const Vec3& worldScale) {
        const Vec3 absScale = glm::abs(worldScale);
        switch (col.shapeType) {
            case ColliderShapeType::Box: {
                const Vec3 he = glm::max(col.boxHalfExtents * absScale, Vec3(0.01f));
                const QuantizedKey key = MakeQuantizedKey(he.x, he.y, he.z);
                if (auto it = boxShapeCache.find(key); it != boxShapeCache.end()) return it->second;
                JPH::ShapeRefC s = new JPH::BoxShape(ToJphVec(he));
                if (boxShapeCache.size() < 2048) boxShapeCache.emplace(key, s);
                return s;
            }
            case ColliderShapeType::Sphere: {
                const float r = std::max(0.01f, col.sphereRadius * std::max({absScale.x, absScale.y, absScale.z}));
                const QuantizedKey key = MakeQuantizedKey(r, 0.0f, 0.0f);
                if (auto it = sphereShapeCache.find(key); it != sphereShapeCache.end()) return it->second;
                JPH::ShapeRefC s = new JPH::SphereShape(r);
                if (sphereShapeCache.size() < 2048) sphereShapeCache.emplace(key, s);
                return s;
            }
            case ColliderShapeType::Capsule: {
                const float r = std::max(0.01f, col.capsuleRadius * std::max(absScale.x, absScale.z));
                const float hh = std::max(0.01f, col.capsuleHalfHeight * absScale.y);
                const QuantizedKey key = MakeQuantizedKey(r, hh, 0.0f);
                if (auto it = capsuleShapeCache.find(key); it != capsuleShapeCache.end()) return it->second;
                JPH::ShapeRefC s = new JPH::CapsuleShape(hh, r);
                if (capsuleShapeCache.size() < 2048) capsuleShapeCache.emplace(key, s);
                return s;
            }
            case ColliderShapeType::Cylinder: {
                const float r = std::max(0.02f, col.cylinderRadius * std::max(absScale.x, absScale.z));
                const float hh = std::max(0.02f, col.cylinderHalfHeight * absScale.y);
                const QuantizedKey key = MakeQuantizedKey(r, hh, 0.0f);
                if (auto it = cylinderShapeCache.find(key); it != cylinderShapeCache.end()) return it->second;
                JPH::ShapeRefC s = new JPH::CylinderShape(hh, r);
                if (cylinderShapeCache.size() < 2048) cylinderShapeCache.emplace(key, s);
                return s;
            }
            default: {
                const Vec3 he = glm::max(col.boxHalfExtents * absScale, Vec3(0.05f));
                return new JPH::BoxShape(ToJphVec(he));
            }
        }
    }
};

PhysicsWorld::PhysicsWorld() : m_impl(std::make_unique<Impl>()) {}
PhysicsWorld::~PhysicsWorld() { Shutdown(); }

bool PhysicsWorld::Initialize(EventBus* eventBus, AssetManager* assets, const PhysicsWorldConfig& config) {
    if (m_impl->initialized) {
        if (assets) m_impl->assets = assets;
        if (eventBus) m_impl->eventBus = eventBus;
        return true;
    }
    m_impl->eventBus = eventBus;
    m_impl->assets = assets;
    m_impl->config = config;

    AcquireJoltGlobals();
    ::vipterra::JobSystem::Instance().Initialize(0);

    m_impl->tempAllocator = std::make_unique<JPH::TempAllocatorImplWithMallocFallback>(
        static_cast<JPH::uint>(std::max<std::size_t>(4u * 1024u * 1024u, config.tempAllocatorBytes))
    );
    m_impl->jobSystem = std::make_unique<VipterraJoltJobSystem>();

    m_impl->bodySlots.assign(config.maxBodies, BodySlot{});
    const std::size_t wordCount = (config.maxBodies + 63u) / 64u;
    m_impl->justDeactivatedWords = std::make_unique<std::atomic<std::uint64_t>[]>(wordCount);
    m_impl->justDeactivatedWordCount = wordCount;
    for (std::size_t i = 0; i < wordCount; ++i) {
        m_impl->justDeactivatedWords[i].store(0, std::memory_order_relaxed);
    }

    m_impl->physicsSystem = std::make_unique<JPH::PhysicsSystem>();
    m_impl->physicsSystem->Init(
        config.maxBodies, 0, config.maxBodyPairs, config.maxContactConstraints,
        m_impl->bpLayerInterface,
        m_impl->objVsBpFilter,
        m_impl->objPairFilter
    );
    m_impl->physicsSystem->SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));

    m_impl->activationListener = std::make_unique<Impl::ActivationListenerImpl>(m_impl.get());
    m_impl->physicsSystem->SetBodyActivationListener(m_impl->activationListener.get());
    m_impl->contactListener = std::make_unique<Impl::ContactListenerImpl>(m_impl.get());
    m_impl->physicsSystem->SetContactListener(m_impl->contactListener.get());

    m_impl->needsSync = true;
    m_impl->initialized = true;
    m_accumulator = 0.0f;
    VIPTERRA_LOG_INFO("Physics", "JoltPhysics v5.3.0 initialized (MaxBodies=", config.maxBodies,
                      ", SharedWorkers=", m_impl->jobSystem->GetMaxConcurrency(), ")");
    return true;
}

void PhysicsWorld::SetAssetManager(AssetManager* assets) {
    m_impl->assets = assets;
    m_impl->needsSync = true;
}

void PhysicsWorld::ResetBodies() {
    if (!m_impl->initialized) return;
    auto& bi = m_impl->BodyIface();

    for (auto& kv : m_impl->vehicles) {
        if (kv.second.constraint) {
            m_impl->physicsSystem->RemoveStepListener(kv.second.constraint.GetPtr());
            m_impl->physicsSystem->RemoveConstraint(kv.second.constraint.GetPtr());
        }
        if (!kv.second.chassisBodyId.IsInvalid()) {
            m_impl->ClearSlot(kv.second.chassisBodyId);
            bi.RemoveBody(kv.second.chassisBodyId);
            bi.DestroyBody(kv.second.chassisBodyId);
        }
    }
    m_impl->vehicles.clear();

    for (auto& kv : m_impl->characters) {
        if (kv.second.virtualChar) {
            m_impl->ClearSlot(kv.second.virtualChar->GetInnerBodyID());
        }
    }
    m_impl->characters.clear();

    if (!m_impl->entityToBody.empty()) {
        std::vector<JPH::BodyID> toDestroy;
        toDestroy.reserve(m_impl->entityToBody.size());
        for (const auto& kv : m_impl->entityToBody) {
            if (!kv.second.IsInvalid()) {
                m_impl->ClearSlot(kv.second);
                toDestroy.push_back(kv.second);
            }
        }
        if (!toDestroy.empty()) {
            bi.RemoveBodies(toDestroy.data(), static_cast<int>(toDestroy.size()));
            bi.DestroyBodies(toDestroy.data(), static_cast<int>(toDestroy.size()));
        }
        m_impl->entityToBody.clear();
    }

    for (std::size_t i = 0; i < m_impl->justDeactivatedWordCount; ++i) {
        m_impl->justDeactivatedWords[i].store(0, std::memory_order_relaxed);
    }
    m_impl->bodyStates.clear();
    m_impl->customCompoundEntities.clear();
    m_impl->meshShapeCache.clear();
    m_impl->kinematicEntities.clear();
    m_impl->characterConfigHashes.clear();
    m_impl->vehicleConfigHashes.clear();
    m_impl->failedMeshColVersions.clear();
    if (m_impl->contactListener) {
        m_impl->contactListener->ClearActiveContacts();
    }
    m_impl->needsSync = true;
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        m_impl->pendingEvents.clear();
    }
    m_accumulator = 0.0f;
}

void PhysicsWorld::SyncBodies(World& world) {
    if (!m_impl->initialized) return;

    const std::uint64_t rbVer = world.GetPoolStructureVersion<RigidBodyComponent>();
    const std::uint64_t colVer = world.GetPoolStructureVersion<ColliderComponent>();
    const std::uint64_t charVer = world.GetPoolStructureVersion<CharacterControllerComponent>();
    const std::uint64_t vehVer = world.GetPoolStructureVersion<VehicleComponent>();
    const std::uint64_t terrainVer = world.GetPoolStructureVersion<TerrainComponent>();
    const std::uint64_t assetGen = m_impl->assets ? m_impl->assets->GetGeneration() : 0;

    auto& bi = m_impl->BodyIface();
    struct PreservedVelocity {
        Vec3 linear{0.0f};
        Vec3 angular{0.0f};
    };
    std::unordered_map<std::uint64_t, PreservedVelocity> preservedVelocities;

    // 0. 即使组件池结构版本号未变，也必须检测已有 RigidBody/Collider/Transform.scale/Character/Vehicle 的数据字段修改
    bool dataMutated = false;
    if (!m_impl->entityToBody.empty()) {
        std::vector<std::uint64_t> mutatedEntities;
        for (const auto& kv : m_impl->entityToBody) {
            const std::uint64_t packed = kv.first;
            auto stIt = m_impl->bodyStates.find(packed);
            if (stIt == m_impl->bodyStates.end()) continue; // HeightField / CompoundShape 另行管理
            const Entity e = Entity::Unpack(packed);
            if (!world.IsAlive(e)) continue;
            const auto* rb = world.GetComponent<RigidBodyComponent>(e);
            const auto* col = world.GetComponent<ColliderComponent>(e);
            const auto* tf = world.GetComponent<TransformComponent>(e);
            if (!rb || !col || !tf) continue;

            Vec3 absScale = glm::abs(tf->scale);
            if (!world.GetParent(e).IsNull()) {
                Vec3 wp{0.0f}, ws{1.0f};
                Quat wr{1.0f, 0.0f, 0.0f, 0.0f};
                TransformSystem::DecomposeMatrix(TransformSystem::ComputeWorldMatrix(world, e), wp, wr, ws);
                absScale = glm::abs(ws);
            }
            std::uint64_t meshRev = 0;
            if (col->shapeType == ColliderShapeType::Mesh && m_impl->assets) {
                std::string mKey = col->meshAssetKey;
                if (mKey.empty()) {
                    if (const auto* mr = world.GetComponent<MeshRendererComponent>(e)) mKey = mr->meshPath;
                }
                if (auto md = m_impl->assets->GetMesh(mKey)) meshRev = md->revision;
            }
            const std::uint64_t curHash = Impl::ComputeBodyConfigHash(*rb, *col, absScale, meshRev);
            if (curHash != stIt->second.configHash) {
                mutatedEntities.push_back(packed);
            }
        }
        if (!mutatedEntities.empty()) {
            dataMutated = true;
            std::vector<JPH::BodyID> destroyIds;
            destroyIds.reserve(mutatedEntities.size());
            for (std::uint64_t packed : mutatedEntities) {
                auto bIt = m_impl->entityToBody.find(packed);
                if (bIt != m_impl->entityToBody.end() && !bIt->second.IsInvalid()) {
                    const Entity e = Entity::Unpack(packed);
                    if (const auto* rb = world.GetComponent<RigidBodyComponent>(e); rb && rb->motionType == BodyMotionType::Dynamic) {
                        preservedVelocities[packed] = {
                            FromJphVec(bi.GetLinearVelocity(bIt->second)),
                            FromJphVec(bi.GetAngularVelocity(bIt->second))
                        };
                    }
                    m_impl->ClearSlot(bIt->second);
                    destroyIds.push_back(bIt->second);
                    m_impl->entityToBody.erase(bIt);
                }
                m_impl->bodyStates.erase(packed);
            }
            if (!destroyIds.empty()) {
                bi.RemoveBodies(destroyIds.data(), static_cast<int>(destroyIds.size()));
                bi.DestroyBodies(destroyIds.data(), static_cast<int>(destroyIds.size()));
            }
        }
    }

    for (auto it = m_impl->characters.begin(); it != m_impl->characters.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (const auto* cc = world.GetComponent<CharacterControllerComponent>(e)) {
            const std::uint64_t h = Impl::ComputeCharConfigHash(*cc);
            auto hIt = m_impl->characterConfigHashes.find(it->first);
            if (hIt != m_impl->characterConfigHashes.end() && hIt->second != h) {
                if (it->second.virtualChar) m_impl->ClearSlot(it->second.virtualChar->GetInnerBodyID());
                m_impl->characterConfigHashes.erase(it->first);
                it = m_impl->characters.erase(it);
                dataMutated = true;
                continue;
            }
        }
        ++it;
    }
    for (auto it = m_impl->vehicles.begin(); it != m_impl->vehicles.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (const auto* vc = world.GetComponent<VehicleComponent>(e)) {
            const std::uint64_t h = Impl::ComputeVehicleConfigHash(*vc);
            auto hIt = m_impl->vehicleConfigHashes.find(it->first);
            if (hIt != m_impl->vehicleConfigHashes.end() && hIt->second != h) {
                if (it->second.constraint) {
                    m_impl->physicsSystem->RemoveStepListener(it->second.constraint.GetPtr());
                    m_impl->physicsSystem->RemoveConstraint(it->second.constraint.GetPtr());
                }
                if (!it->second.chassisBodyId.IsInvalid()) {
                    m_impl->ClearSlot(it->second.chassisBodyId);
                    bi.RemoveBody(it->second.chassisBodyId);
                    bi.DestroyBody(it->second.chassisBodyId);
                }
                m_impl->vehicleConfigHashes.erase(it->first);
                it = m_impl->vehicles.erase(it);
                dataMutated = true;
                continue;
            }
        }
        ++it;
    }

    if (!m_impl->needsSync && !dataMutated &&
        rbVer == m_impl->syncedRbVer &&
        colVer == m_impl->syncedColVer &&
        charVer == m_impl->syncedCharVer &&
        vehVer == m_impl->syncedVehVer &&
        terrainVer == m_impl->syncedTerrainVer &&
        assetGen == m_impl->syncedAssetGen) {
        m_impl->SyncKinematicBodiesImpl(world, false, m_fixedTimeStep);
        return;
    }

    // 1. 批量收集并销毁已失效的常规刚体
    std::vector<JPH::BodyID> removeIds;
    for (auto it = m_impl->entityToBody.begin(); it != m_impl->entityToBody.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        const bool keepHeightField = world.IsAlive(e) && world.HasComponent<TerrainComponent>(e);
        const bool keepCompound = world.IsAlive(e) && (m_impl->customCompoundEntities.find(it->first) != m_impl->customCompoundEntities.end());
        const bool keepStandard = world.IsAlive(e) && world.HasComponent<RigidBodyComponent>(e) && world.HasComponent<ColliderComponent>(e);
        if (!keepStandard && !keepHeightField && !keepCompound) {
            if (!it->second.IsInvalid()) {
                m_impl->ClearSlot(it->second);
                removeIds.push_back(it->second);
            }
            m_impl->customCompoundEntities.erase(it->first);
            m_impl->failedMeshColVersions.erase(it->first);
            m_impl->bodyStates.erase(it->first);
            it = m_impl->entityToBody.erase(it);
        } else {
            ++it;
        }
    }
    if (!removeIds.empty()) {
        bi.RemoveBodies(removeIds.data(), static_cast<int>(removeIds.size()));
        bi.DestroyBodies(removeIds.data(), static_cast<int>(removeIds.size()));
    }

    // 清理已销毁的虚拟角色与载具
    for (auto it = m_impl->characters.begin(); it != m_impl->characters.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<CharacterControllerComponent>(e)) {
            if (it->second.virtualChar) {
                m_impl->ClearSlot(it->second.virtualChar->GetInnerBodyID());
            }
            m_impl->characterConfigHashes.erase(it->first);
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
                m_impl->ClearSlot(it->second.chassisBodyId);
                bi.RemoveBody(it->second.chassisBodyId);
                bi.DestroyBody(it->second.chassisBodyId);
            }
            m_impl->vehicleConfigHashes.erase(it->first);
            it = m_impl->vehicles.erase(it);
        } else {
            ++it;
        }
    }

    // 2. 创建新增常规刚体（按较小池直驱 + 仅对新建刚体计算即时世界矩阵 + 批量 AddBodiesPrepare/Finalize）
    if (const auto* rbPool = world.GetPool<RigidBodyComponent>()) {
        std::vector<JPH::BodyID> addStaticIds;
        std::vector<JPH::BodyID> addActiveIds;
        const auto& rbEntities = rbPool->Entities();
        const auto& rbData = rbPool->Data();

        for (std::size_t idx = 0; idx < rbEntities.size(); ++idx) {
            const Entity e = rbEntities[idx];
            if (!world.IsAlive(e)) continue;
            const std::uint64_t packed = e.Pack();
            if (m_impl->entityToBody.find(packed) != m_impl->entityToBody.end()) continue;

            const auto* col = world.GetComponent<ColliderComponent>(e);
            if (!col) continue;
            const RigidBodyComponent* rb = &rbData[idx];

            if (col->shapeType == ColliderShapeType::Mesh) {
                auto failIt = m_impl->failedMeshColVersions.find(packed);
                if (failIt != m_impl->failedMeshColVersions.end() && failIt->second == (colVer ^ assetGen)) {
                    continue;
                }
            }

            const Mat4 worldMat = TransformSystem::ComputeWorldMatrix(world, e);
            if (auto* mutableTf = world.GetComponent<TransformComponent>(e)) {
                if (world.GetParent(e).IsNull()) {
                    mutableTf->worldMatrix = worldMat;
                    mutableTf->RefreshLocalCache();
                    mutableTf->dirty = false;
                }
            }
            Vec3 worldPos{0.0f}, worldScale{1.0f};
            Quat worldRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(worldMat, worldPos, worldRot, worldScale);

            JPH::ShapeRefC shape;
            std::uint64_t meshRev = 0;
            if (col->shapeType == ColliderShapeType::Mesh) {
                std::string mKey = col->meshAssetKey;
                if (mKey.empty()) {
                    if (const auto* mr = world.GetComponent<MeshRendererComponent>(e)) {
                        mKey = mr->meshPath;
                    }
                }
                const auto meshData = m_impl->assets ? m_impl->assets->GetMesh(mKey) : nullptr;
                if (!meshData || meshData->vertices.empty() || meshData->indices.size() < 3) {
                    m_impl->failedMeshColVersions[packed] = (colVer ^ assetGen);
                    continue;
                }
                meshRev = meshData->revision;

                JPH::ShapeRefC unitShape;
                auto cacheIt = m_impl->meshShapeCache.find(mKey);
                if (cacheIt != m_impl->meshShapeCache.end() && cacheIt->second.revision == meshData->revision) {
                    unitShape = cacheIt->second.unitShape;
                } else {
                    JPH::VertexList jVerts;
                    jVerts.reserve(meshData->vertices.size());
                    for (const auto& v : meshData->vertices) {
                        jVerts.emplace_back(v.position.x, v.position.y, v.position.z);
                    }
                    JPH::IndexedTriangleList jTris;
                    jTris.reserve(meshData->indices.size() / 3);
                    for (std::size_t i = 0; i + 2 < meshData->indices.size(); i += 3) {
                        const std::uint32_t i0 = meshData->indices[i];
                        const std::uint32_t i1 = meshData->indices[i + 1];
                        const std::uint32_t i2 = meshData->indices[i + 2];
                        if (i0 >= jVerts.size() || i1 >= jVerts.size() || i2 >= jVerts.size()) continue;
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
                        if (mKey.rfind("voxel_col://", 0) == 0) {
                            mss.mBuildQuality = JPH::MeshShapeSettings::EBuildQuality::FavorBuildSpeed;
                        }
                        auto res = mss.Create();
                        if (res.IsValid()) {
                            unitShape = res.Get();
                            m_impl->meshShapeCache[mKey] = Impl::CachedMeshShape{meshData->revision, unitShape};
                        }
                    }
                }
                if (unitShape) {
                    const Vec3 clampedScale = glm::max(glm::abs(worldScale), Vec3(0.01f));
                    if (glm::length2(clampedScale - Vec3(1.0f)) > 1e-5f) {
                        shape = new JPH::ScaledShape(unitShape, ToJphVec(clampedScale));
                    } else {
                        shape = unitShape;
                    }
                }
                if (!shape) {
                    shape = new JPH::BoxShape(JPH::Vec3(0.5f, 0.5f, 0.5f));
                }
            } else {
                shape = m_impl->GetOrCreatePrimitiveShape(*col, worldScale);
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
            if (col->shapeType == ColliderShapeType::Mesh && motion != JPH::EMotionType::Static) {
                motion = JPH::EMotionType::Static;
                if (!col->isTrigger) layer = Layers::NON_MOVING;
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
                if (auto pvIt = preservedVelocities.find(packed); pvIt != preservedVelocities.end()) {
                    bcs.mLinearVelocity = ToJphVec(pvIt->second.linear);
                    bcs.mAngularVelocity = ToJphVec(pvIt->second.angular);
                }
            }

            JPH::Body* body = bi.CreateBody(bcs);
            if (!body) continue;

            const JPH::BodyID id = body->GetID();
            if (motion == JPH::EMotionType::Static) {
                addStaticIds.push_back(id);
            } else {
                addActiveIds.push_back(id);
            }
            const BodyMotionType actualMotion = (motion == JPH::EMotionType::Static)
                ? BodyMotionType::Static
                : ((motion == JPH::EMotionType::Kinematic) ? BodyMotionType::Kinematic : BodyMotionType::Dynamic);
            m_impl->entityToBody[packed] = id;
            m_impl->bodyStates[packed] = Impl::SyncedBodyState{
                Impl::ComputeBodyConfigHash(*rb, *col, glm::abs(worldScale), meshRev),
                actualMotion,
                col->isTrigger,
                col->centerOffset
            };
            m_impl->RegisterSlot(id, BodySlot{
                packed, id.GetSequenceNumber(), col->collisionLayer, col->collisionMask, col->isTrigger, true, col->hitboxTag
            });
        }

        if (!addStaticIds.empty()) {
            const auto state = bi.AddBodiesPrepare(addStaticIds.data(), static_cast<int>(addStaticIds.size()));
            bi.AddBodiesFinalize(addStaticIds.data(), static_cast<int>(addStaticIds.size()), state, JPH::EActivation::DontActivate);
        }
        if (!addActiveIds.empty()) {
            const auto state = bi.AddBodiesPrepare(addActiveIds.data(), static_cast<int>(addActiveIds.size()));
            bi.AddBodiesFinalize(addActiveIds.data(), static_cast<int>(addActiveIds.size()), state, JPH::EActivation::Activate);
        }
    }

    // 3. 创建新增 JPH::CharacterVirtual 虚拟角色
    if (const auto* charPool = world.GetPool<CharacterControllerComponent>()) {
        const auto& cEntities = charPool->Entities();
        const auto& cData = charPool->Data();
        for (std::size_t i = 0; i < cEntities.size(); ++i) {
            const Entity e = cEntities[i];
            if (!world.IsAlive(e)) continue;
            const std::uint64_t packed = e.Pack();
            if (m_impl->characters.find(packed) != m_impl->characters.end()) continue;

            const auto* tf = world.GetComponent<TransformComponent>(e);
            if (!tf) continue;
            const auto* cc = &cData[i];
            const Mat4 charWorldMat = TransformSystem::ComputeWorldMatrix(world, e);
            Vec3 charPos{0.0f}, charScale{1.0f};
            Quat charRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(charWorldMat, charPos, charRot, charScale);

            const float totalH = GetStanceTotalHeight(*cc, cc->stance);
            auto capShape = MakeCharacterCapsuleShape(cc->radius, totalH);

            JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
            settings->mShape = capShape;
            settings->mMaxSlopeAngle = glm::radians(cc->maxSlopeAngleDeg);
            settings->mMass = cc->mass;
            settings->mCharacterPadding = 0.04f;
            settings->mEnhancedInternalEdgeRemoval = true;
            settings->mInnerBodyShape = capShape;
            settings->mInnerBodyLayer = Layers::MOVING;

            JPH::Ref<JPH::CharacterVirtual> cv = new JPH::CharacterVirtual(
                settings, ToJph(charPos), ToJph(charRot), m_impl->physicsSystem.get()
            );

            const JPH::BodyID innerId = cv->GetInnerBodyID();
            if (!innerId.IsInvalid()) {
                m_impl->RegisterSlot(innerId, BodySlot{
                    packed, innerId.GetSequenceNumber(), cc->collisionLayer, cc->collisionMask, false, true, "Torso"
                });
            }

            m_impl->characters.emplace(packed, CharacterRuntime{std::move(cv), cc->stance, cc->radius, totalH, charPos.y, true, false});
            m_impl->characterConfigHashes[packed] = Impl::ComputeCharConfigHash(*cc);
        }
    }

    // 4. 创建新增 JPH::VehicleConstraint 四轮载具
    if (const auto* vehPool = world.GetPool<VehicleComponent>()) {
        const auto& vEntities = vehPool->Entities();
        const auto& vData = vehPool->Data();
        for (std::size_t vi = 0; vi < vEntities.size(); ++vi) {
            const Entity e = vEntities[vi];
            if (!world.IsAlive(e)) continue;
            const std::uint64_t packed = e.Pack();
            if (m_impl->vehicles.find(packed) != m_impl->vehicles.end()) continue;

            const auto* tf = world.GetComponent<TransformComponent>(e);
            if (!tf) continue;
            const auto* vc = &vData[vi];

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
            const JPH::BodyID chassisId = chassis->GetID();
            bi.AddBody(chassisId, JPH::EActivation::Activate);
            m_impl->RegisterSlot(chassisId, BodySlot{
                packed, chassisId.GetSequenceNumber(), vc->collisionLayer, vc->collisionMask, false, true, "Vehicle"
            });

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

            class VehicleWheelBodyFilter final : public JPH::BodyFilter {
            public:
                VehicleWheelBodyFilter(const Impl* impl, JPH::BodyID chassisId, std::uint16_t layer, std::uint16_t mask)
                    : m_impl(impl), m_chassisId(chassisId), m_layer(layer), m_mask(mask) {}
                bool ShouldCollide(const JPH::BodyID& id) const override {
                    if (id == m_chassisId) return false;
                    if (const auto* b = m_impl->physicsSystem->GetBodyLockInterfaceNoLock().TryGetBody(id)) {
                        if (b->IsSensor()) return false;
                    }
                    if (const BodySlot* s = m_impl->LookupSlot(id)) {
                        return ((s->layer & m_mask) != 0) && ((m_layer & s->mask) != 0);
                    }
                    return true;
                }
            private:
                const Impl* m_impl;
                JPH::BodyID m_chassisId;
                std::uint16_t m_layer;
                std::uint16_t m_mask;
            };

            auto wheelFilter = std::make_unique<VehicleWheelBodyFilter>(
                m_impl.get(), chassisId, vc->collisionLayer, vc->collisionMask
            );
            JPH::Ref<JPH::VehicleConstraint> constraint = new JPH::VehicleConstraint(*chassis, vs);
            JPH::Ref<JPH::VehicleCollisionTesterRay> tester = new JPH::VehicleCollisionTesterRay(Layers::MOVING);
            tester->SetBodyFilter(wheelFilter.get());
            constraint->SetVehicleCollisionTester(tester);

            m_impl->physicsSystem->AddConstraint(constraint);
            m_impl->physicsSystem->AddStepListener(constraint);

            VehicleRuntime vr;
            vr.chassisBodyId = chassisId;
            vr.wheelBodyFilter = std::move(wheelFilter);
            vr.tester = std::move(tester);
            vr.constraint = std::move(constraint);
            m_impl->vehicles.emplace(packed, std::move(vr));
            m_impl->vehicleConfigHashes[packed] = Impl::ComputeVehicleConfigHash(*vc);
        }
    }

    m_impl->kinematicEntities.clear();
    for (const auto& kv : m_impl->bodyStates) {
        if (kv.second.motionType == BodyMotionType::Kinematic) {
            m_impl->kinematicEntities.push_back(kv.first);
        }
    }
    m_impl->SyncKinematicBodiesImpl(world, false, m_fixedTimeStep);

    m_impl->syncedRbVer = rbVer;
    m_impl->syncedColVer = colVer;
    m_impl->syncedCharVer = charVer;
    m_impl->syncedVehVer = vehVer;
    m_impl->syncedTerrainVer = terrainVer;
    m_impl->syncedAssetGen = assetGen;
    m_impl->needsSync = false;
}

bool PhysicsWorld::InvalidateBody(Entity entity) {
    if (!m_impl->initialized) return false;
    const std::uint64_t packed = entity.Pack();
    bool removedAny = false;
    auto& bi = m_impl->BodyIface();
    if (auto it = m_impl->entityToBody.find(packed); it != m_impl->entityToBody.end()) {
        if (!it->second.IsInvalid()) {
            m_impl->ClearSlot(it->second);
            bi.RemoveBody(it->second);
            bi.DestroyBody(it->second);
        }
        m_impl->entityToBody.erase(it);
        m_impl->bodyStates.erase(packed);
        m_impl->customCompoundEntities.erase(packed);
        removedAny = true;
    }
    if (auto cit = m_impl->characters.find(packed); cit != m_impl->characters.end()) {
        if (cit->second.virtualChar) m_impl->ClearSlot(cit->second.virtualChar->GetInnerBodyID());
        m_impl->characters.erase(cit);
        m_impl->characterConfigHashes.erase(packed);
        removedAny = true;
    }
    if (auto vit = m_impl->vehicles.find(packed); vit != m_impl->vehicles.end()) {
        if (vit->second.constraint) {
            m_impl->physicsSystem->RemoveStepListener(vit->second.constraint.GetPtr());
            m_impl->physicsSystem->RemoveConstraint(vit->second.constraint.GetPtr());
        }
        if (!vit->second.chassisBodyId.IsInvalid()) {
            m_impl->ClearSlot(vit->second.chassisBodyId);
            bi.RemoveBody(vit->second.chassisBodyId);
            bi.DestroyBody(vit->second.chassisBodyId);
        }
        m_impl->vehicles.erase(vit);
        m_impl->vehicleConfigHashes.erase(packed);
        removedAny = true;
    }
    if (removedAny) m_impl->needsSync = true;
    return removedAny;
}

int PhysicsWorld::Step(World& world, float deltaTime) {
    if (!m_impl->initialized) return 0;

    SyncBodies(world);

    m_accumulator += std::max(0.0f, std::min(deltaTime, 0.1f));
    int steps = 0;
    constexpr int kMaxSubSteps = 4;
    const JPH::Vec3 gravity = m_impl->physicsSystem->GetGravity();

    while (m_accumulator >= m_fixedTimeStep && steps < kMaxSubSteps) {
        // 0. 每步推进前同步 Kinematic 刚体（使用 MoveKinematic 赋予正确接触线/角速度）
        m_impl->SyncKinematicBodiesImpl(world, true, m_fixedTimeStep);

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

        // 2. 推进虚拟角色（步行 / 爬墙 / 滑翔 / 游泳 / 飞行）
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
                } else if (cc->movementMode == CharacterMovementMode::Swimming ||
                           cc->movementMode == CharacterMovementMode::Flying ||
                           cc->movementMode == CharacterMovementMode::Gliding ||
                           cc->movementMode == CharacterMovementMode::Climbing) {
                    cc->fallDistance = 0.0f;
                } else if (steps == 0 && grounded && kv.second.wasGrounded) {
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
            cc->coyoteTimer = grounded ? 0.10f : std::max(0.0f, cc->coyoteTimer - m_fixedTimeStep);

            Vec3 wishVel(0.0f);
            JPH::CharacterVirtual::ExtendedUpdateSettings extSettings;
            extSettings.mWalkStairsStepUp = JPH::Vec3(0.0f, cc->maxStepHeight, 0.0f);
            extSettings.mStickToFloorStepDown = JPH::Vec3(0.0f, -0.35f, 0.0f);
            const Vec3 groundVel = grounded ? FromJphVec(cv->GetGroundVelocity()) : Vec3(0.0f);

            switch (cc->movementMode) {
                case CharacterMovementMode::Climbing: {
                    extSettings.mWalkStairsStepUp = JPH::Vec3::sZero();
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    const Vec3 horizWall(cc->wallNormal.x, 0.0f, cc->wallNormal.z);
                    const Vec3 horizDes(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z);
                    Vec3 fwdProbe = (glm::length2(horizWall) > 1e-6f)
                        ? -glm::normalize(horizWall)
                        : ((glm::length2(horizDes) > 1e-4f) ? glm::normalize(horizDes) : Vec3(0.0f, 0.0f, -1.0f));
                    const RaycastHit wallHit = Raycast(
                        curPos + Vec3(0.0f, cc->radius * 2.0f, 0.0f),
                        fwdProbe, cc->radius + 0.45f, true, cc->collisionMask, e
                    );
                    if (wallHit.hit && std::abs(wallHit.normal.y) < 0.5f && glm::length2(wallHit.normal) > 1e-6f) {
                        cc->wallNormal = glm::normalize(wallHit.normal);
                        const Vec3 wallUp(0.0f, 1.0f, 0.0f);
                        const Vec3 rawRight = glm::cross(wallUp, cc->wallNormal);
                        const Vec3 wallRight = (glm::length2(rawRight) > 1e-6f) ? glm::normalize(rawRight) : Vec3(1.0f, 0.0f, 0.0f);
                        const float climbUp = (cc->desiredVerticalVelocity != 0.0f)
                            ? cc->desiredVerticalVelocity
                            : (glm::dot(horizDes, -cc->wallNormal) > 0.0f ? cc->climbSpeed : 0.0f);
                        const float strafe = glm::dot(horizDes, wallRight);
                        wishVel = wallRight * strafe + wallUp * climbUp - cc->wallNormal * 0.6f;
                        if (cc->jumpBufferTimer > 0.0f) {
                            wishVel = cc->wallNormal * cc->climbSpeed + Vec3(0.0f, cc->jumpSpeed * 0.9f, 0.0f);
                            cc->verticalVelocity = wishVel.y;
                            cc->movementMode = CharacterMovementMode::Walking;
                            cc->jumpBufferTimer = 0.0f;
                        }
                    } else {
                        cc->movementMode = CharacterMovementMode::Walking;
                        wishVel = Vec3(cc->desiredVelocity.x, 1.2f, cc->desiredVelocity.z);
                    }
                    break;
                }
                case CharacterMovementMode::Gliding: {
                    extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
                    cc->fallDistance = 0.0f;
                    if (grounded && cc->windVelocity.y <= 0.5f) {
                        cc->movementMode = CharacterMovementMode::Walking;
                        cc->verticalVelocity = 0.0f;
                        wishVel = Vec3(cc->desiredVelocity.x, 0.0f, cc->desiredVelocity.z) + groundVel;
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
                    if (cc->sneakEdgeClamp && grounded && glm::length2(horizWish) > 1e-4f) {
                        const float probeOff = cc->radius + 0.15f;
                        if (std::abs(horizWish.x) > 1e-4f) {
                            const Vec3 sx = curPos + Vec3(horizWish.x > 0.0f ? probeOff : -probeOff, 0.25f, 0.0f);
                            if (!Raycast(sx, Vec3(0.0f, -1.0f, 0.0f), 0.75f, true, cc->collisionMask, e).hit) {
                                horizWish.x = 0.0f;
                            }
                        }
                        if (std::abs(horizWish.z) > 1e-4f) {
                            const Vec3 sz = curPos + Vec3(0.0f, 0.25f, horizWish.z > 0.0f ? probeOff : -probeOff);
                            if (!Raycast(sz, Vec3(0.0f, -1.0f, 0.0f), 0.75f, true, cc->collisionMask, e).hit) {
                                horizWish.z = 0.0f;
                            }
                        }
                    }
                    wishVel = Vec3(horizWish.x + groundVel.x, cc->verticalVelocity + groundVel.y, horizWish.z + groundVel.z);
                    break;
                }
            }

            const float extVy = cc->knockbackVelocity.y + cc->windVelocity.y;
            wishVel += cc->knockbackVelocity + cc->windVelocity;
            if (wishVel.y > 0.01f) {
                extSettings.mStickToFloorStepDown = JPH::Vec3::sZero();
            }
            const float kbDecay = std::exp(-8.0f * m_fixedTimeStep);
            cc->knockbackVelocity *= kbDecay;
            if (glm::length2(cc->knockbackVelocity) < 1e-4f) cc->knockbackVelocity = Vec3(0.0f);

            cv->SetLinearVelocity(ToJphVec(wishVel));

            const auto bpFilter = m_impl->physicsSystem->GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
            const auto olFilter = m_impl->physicsSystem->GetDefaultLayerFilter(Layers::MOVING);
            class CharBodyFilter final : public JPH::BodyFilter {
            public:
                CharBodyFilter(const Impl* impl, JPH::BodyID selfId, std::uint16_t myLayer, std::uint16_t myMask)
                    : m_impl(impl), m_self(selfId), m_layer(myLayer), m_mask(myMask) {}
                bool ShouldCollide(const JPH::BodyID& id) const override {
                    if (id == m_self) return false;
                    if (const auto* b = m_impl->physicsSystem->GetBodyLockInterfaceNoLock().TryGetBody(id)) {
                        if (b->IsSensor()) return false;
                    }
                    if (const BodySlot* s = m_impl->LookupSlot(id)) {
                        return ((s->layer & m_mask) != 0) && ((m_layer & s->mask) != 0);
                    }
                    return true;
                }
            private:
                const Impl* m_impl;
                JPH::BodyID m_self;
                std::uint16_t m_layer;
                std::uint16_t m_mask;
            } charFilter(m_impl.get(), cv->GetInnerBodyID(), cc->collisionLayer, cc->collisionMask);

            const JPH::Vec3 effGravity = (cc->movementMode == CharacterMovementMode::Walking)
                ? (gravity * cc->gravityScale)
                : ((cc->movementMode == CharacterMovementMode::Gliding) ? (gravity * cc->glideGravityScale) : JPH::Vec3::sZero());
            cv->ExtendedUpdate(
                m_fixedTimeStep, effGravity, extSettings, bpFilter, olFilter, charFilter, {}, *m_impl->tempAllocator
            );
            // 从实际物理速度中剥离外部击退/上升气流叠加量，阻断 extVy 反吹入 cc->verticalVelocity 的自激正反馈
            const float actualVy = cv->GetLinearVelocity().GetY();
            float baseVyAfter = actualVy - extVy;
            if (cv->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround && baseVyAfter < 0.0f) {
                baseVyAfter = 0.0f;
            }
            cc->verticalVelocity = baseVyAfter;
        }

        // 3. 推进 Jolt 物理世界主步长
        m_impl->physicsSystem->Update(m_fixedTimeStep, 1, m_impl->tempAllocator.get(), m_impl->jobSystem.get());
        m_accumulator -= m_fixedTimeStep;
        ++steps;
    }

    // 防止单帧极端卡顿后积累过多未消费时间导致后续连续长时间慢动作/快进
    m_accumulator = std::min(m_accumulator, m_fixedTimeStep * static_cast<float>(kMaxSubSteps));

    // 若本帧未推进任何固定步长，直接跳过刚体/角色/载具 ECS 回写
    if (steps == 0) {
        return 0;
    }

    // 4. 仅回写当前活跃刚体 + 本步刚休眠的动态刚体（零 Static/Sleeping 遍历，NoLock 接口直读）
    const auto& noLock = m_impl->physicsSystem->GetBodyLockInterfaceNoLock();
    auto writeBackBodyId = [&](const JPH::BodyID& id) {
        const BodySlot* slot = m_impl->LookupSlot(id);
        if (!slot || slot->isTrigger) return;
        const Entity e = Entity::Unpack(slot->entityPacked);
        if (!world.IsAlive(e)) return;
        auto* rb = world.GetComponent<RigidBodyComponent>(e);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* col = world.GetComponent<ColliderComponent>(e);
        if (!rb || !tf || !col || rb->motionType != BodyMotionType::Dynamic) return;
        const JPH::Body* b = noLock.TryGetBody(id);
        if (!b) return;

        const Quat worldRot = FromJph(b->GetRotation());
        const Vec3 worldPos = FromJph(b->GetPosition()) - worldRot * col->centerOffset;
        const Entity parent = world.GetParent(e);
        if (parent.IsNull()) {
            tf->position = worldPos;
            tf->rotation = worldRot;
            tf->dirty = true;
            tf->RefreshLocalCache();
            tf->worldMatrix = tf->cachedLocalMatrix;
            tf->dirty = false;
        } else {
            const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
            tf->position = Vec3(glm::inverse(parentWorld) * Vec4(worldPos, 1.0f));
            Vec3 pPos{0.0f}, pScale{1.0f};
            Quat pRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(parentWorld, pPos, pRot, pScale);
            tf->rotation = glm::normalize(glm::inverse(pRot) * worldRot);
            tf->InvalidateLocalCache();
            tf->worldMatrix = parentWorld * tf->GetLocalMatrix();
        }
        rb->isAwake = b->IsActive();
    };

    const JPH::uint numActive = m_impl->physicsSystem->GetNumActiveBodies(JPH::EBodyType::RigidBody);
    const JPH::BodyID* activeIds = m_impl->physicsSystem->GetActiveBodiesUnsafe(JPH::EBodyType::RigidBody);
    if (activeIds) {
        for (JPH::uint i = 0; i < numActive; ++i) {
            writeBackBodyId(activeIds[i]);
        }
    }

    for (std::size_t wIdx = 0; wIdx < m_impl->justDeactivatedWordCount; ++wIdx) {
        std::uint64_t bits = m_impl->justDeactivatedWords[wIdx].exchange(0, std::memory_order_acq_rel);
        while (bits != 0) {
#if defined(_MSC_VER)
            unsigned long bOff = 0;
            _BitScanForward64(&bOff, bits);
            const std::uint32_t bodyIdx = static_cast<std::uint32_t>((wIdx << 6) + bOff);
#else
            const std::uint32_t bodyIdx = static_cast<std::uint32_t>((wIdx << 6) + __builtin_ctzll(bits));
#endif
            bits &= (bits - 1);
            if (bodyIdx < m_impl->bodySlots.size() && m_impl->bodySlots[bodyIdx].occupied) {
                const JPH::BodyID id(bodyIdx, static_cast<JPH::uint8>(m_impl->bodySlots[bodyIdx].sequenceNumber));
                writeBackBodyId(id);
            }
        }
    }

    for (const auto& kv : m_impl->characters) {
        const Entity e = Entity::Unpack(kv.first);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* cc = world.GetComponent<CharacterControllerComponent>(e);
        const auto* cv = kv.second.virtualChar.GetPtr();
        if (!tf || !cc || !cv) continue;
        const Vec3 worldPos = FromJph(cv->GetPosition());
        const Entity parent = world.GetParent(e);
        if (parent.IsNull()) {
            tf->position = worldPos;
            tf->dirty = true;
            tf->RefreshLocalCache();
            tf->worldMatrix = tf->cachedLocalMatrix;
            tf->dirty = false;
        } else {
            const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
            tf->position = Vec3(glm::inverse(parentWorld) * Vec4(worldPos, 1.0f));
            tf->InvalidateLocalCache();
            tf->worldMatrix = parentWorld * tf->GetLocalMatrix();
        }
        cc->isGrounded = (cv->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround);
        cc->groundNormal = FromJphVec(cv->GetGroundNormal());
    }

    auto& bi = m_impl->BodyIface();
    for (const auto& kv : m_impl->vehicles) {
        const Entity e = Entity::Unpack(kv.first);
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* vc = world.GetComponent<VehicleComponent>(e);
        if (!tf || !vc || !kv.second.constraint) continue;

        JPH::RVec3 cPos;
        JPH::Quat cRot;
        bi.GetPositionAndRotation(kv.second.chassisBodyId, cPos, cRot);
        const Vec3 worldPos = FromJph(cPos);
        const Quat worldRot = FromJph(cRot);
        const Entity parent = world.GetParent(e);
        if (parent.IsNull()) {
            tf->position = worldPos;
            tf->rotation = worldRot;
            tf->dirty = true;
            tf->RefreshLocalCache();
            tf->worldMatrix = tf->cachedLocalMatrix;
            tf->dirty = false;
        } else {
            const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
            tf->position = Vec3(glm::inverse(parentWorld) * Vec4(worldPos, 1.0f));
            Vec3 pPos{0.0f}, pScale{1.0f};
            Quat pRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(parentWorld, pPos, pRot, pScale);
            tf->rotation = glm::normalize(glm::inverse(pRot) * worldRot);
            tf->InvalidateLocalCache();
            tf->worldMatrix = parentWorld * tf->GetLocalMatrix();
        }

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

    return steps;
}

std::vector<PhysicsContactEvent> PhysicsWorld::DrainEvents() {
    std::vector<PhysicsContactEvent> out;
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        out.swap(m_impl->pendingEvents);
    }
    if (m_impl->eventBus && !out.empty()) {
        m_impl->eventBus->PublishBatch(out);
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

void PhysicsWorld::ShiftOrigin(const Vec3& shiftDelta) {
    if (!m_impl->initialized || glm::length2(shiftDelta) < 1e-8f) return;
    auto& bi = m_impl->BodyIface();
    const JPH::Vec3 deltaJph = ToJphVec(shiftDelta);

    for (const auto& kv : m_impl->entityToBody) {
        if (kv.second.IsInvalid()) continue;
        const JPH::RVec3 oldPos = bi.GetPosition(kv.second);
        bi.SetPosition(kv.second, oldPos - deltaJph, JPH::EActivation::DontActivate);
    }
    for (auto& kv : m_impl->characters) {
        if (kv.second.virtualChar) {
            const JPH::RVec3 oldPos = kv.second.virtualChar->GetPosition();
            kv.second.virtualChar->SetPosition(oldPos - deltaJph);
            if (kv.second.hasPrevY) {
                kv.second.prevY -= shiftDelta.y;
            }
        }
    }
    for (const auto& kv : m_impl->vehicles) {
        if (!kv.second.chassisBodyId.IsInvalid()) {
            const JPH::RVec3 oldPos = bi.GetPosition(kv.second.chassisBodyId);
            bi.SetPosition(kv.second.chassisBodyId, oldPos - deltaJph, JPH::EActivation::DontActivate);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->eventMutex);
        for (auto& ev : m_impl->pendingEvents) {
            ev.contactPoint -= shiftDelta;
        }
    }
    m_impl->physicsSystem->OptimizeBroadPhase();
}

namespace {
inline JPH::BodyID FindRigidOrVehicleBody(
    const std::unordered_map<std::uint64_t, JPH::BodyID>& bodies,
    const std::unordered_map<std::uint64_t, VehicleRuntime>& vehicles,
    Entity entity
) {
    const std::uint64_t packed = entity.Pack();
    if (auto it = bodies.find(packed); it != bodies.end()) return it->second;
    if (auto vit = vehicles.find(packed); vit != vehicles.end()) return vit->second.chassisBodyId;
    return JPH::BodyID();
}
} // namespace

bool PhysicsWorld::AddForce(Entity entity, const Vec3& force) {
    if (!m_impl->initialized) return false;
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    m_impl->BodyIface().ActivateBody(bid);
    m_impl->BodyIface().AddForce(bid, ToJphVec(force));
    return true;
}

bool PhysicsWorld::AddImpulse(Entity entity, const Vec3& impulse) {
    if (!m_impl->initialized) return false;
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    m_impl->BodyIface().ActivateBody(bid);
    m_impl->BodyIface().AddImpulse(bid, ToJphVec(impulse));
    return true;
}

bool PhysicsWorld::AddTorque(Entity entity, const Vec3& torque) {
    if (!m_impl->initialized) return false;
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    m_impl->BodyIface().ActivateBody(bid);
    m_impl->BodyIface().AddTorque(bid, ToJphVec(torque));
    return true;
}

bool PhysicsWorld::SetLinearVelocity(Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized) return false;
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    m_impl->BodyIface().SetLinearVelocity(bid, ToJphVec(velocity));
    m_impl->BodyIface().ActivateBody(bid);
    return true;
}

Vec3 PhysicsWorld::GetLinearVelocity(Entity entity) const {
    if (!m_impl->initialized) return Vec3(0.0f);
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return Vec3(0.0f);
    return FromJphVec(m_impl->BodyIface().GetLinearVelocity(bid));
}

bool PhysicsWorld::SetAngularVelocity(Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized) return false;
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    m_impl->BodyIface().SetAngularVelocity(bid, ToJphVec(velocity));
    return true;
}

Vec3 PhysicsWorld::GetAngularVelocity(Entity entity) const {
    if (!m_impl->initialized) return Vec3(0.0f);
    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return Vec3(0.0f);
    return FromJphVec(m_impl->BodyIface().GetAngularVelocity(bid));
}

bool PhysicsWorld::TeleportBody(World& world, Entity entity, const Vec3& position, const Quat& rotation) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    const Quat normRot = (glm::length2(rotation) > 1e-8f) ? glm::normalize(rotation) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
    if (auto cit = m_impl->characters.find(entity.Pack()); cit != m_impl->characters.end()) {
        if (auto* tf = world.GetComponent<TransformComponent>(entity)) {
            const Entity parent = world.GetParent(entity);
            if (parent.IsNull()) {
                tf->rotation = normRot;
            } else {
                const Mat4 pw = TransformSystem::ComputeWorldMatrix(world, parent);
                Vec3 pPos{0.0f}, pScale{1.0f};
                Quat pRot{1.0f, 0.0f, 0.0f, 0.0f};
                TransformSystem::DecomposeMatrix(pw, pPos, pRot, pScale);
                tf->rotation = glm::normalize(glm::inverse(pRot) * normRot);
            }
            tf->InvalidateLocalCache();
        }
        return TeleportCharacter(world, entity, position);
    }

    if (auto* tf = world.GetComponent<TransformComponent>(entity)) {
        const Entity parent = world.GetParent(entity);
        if (parent.IsNull()) {
            tf->position = position;
            tf->rotation = normRot;
        } else {
            const Mat4 pw = TransformSystem::ComputeWorldMatrix(world, parent);
            tf->position = Vec3(glm::inverse(pw) * Vec4(position, 1.0f));
            Vec3 pPos{0.0f}, pScale{1.0f};
            Quat pRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(pw, pPos, pRot, pScale);
            tf->rotation = glm::normalize(glm::inverse(pRot) * normRot);
        }
        tf->InvalidateLocalCache();
    }

    const JPH::BodyID bid = FindRigidOrVehicleBody(m_impl->entityToBody, m_impl->vehicles, entity);
    if (bid.IsInvalid()) return false;
    Vec3 bodyPos = position;
    if (auto stIt = m_impl->bodyStates.find(entity.Pack()); stIt != m_impl->bodyStates.end()) {
        bodyPos += normRot * stIt->second.centerOffset;
    } else if (const auto* col = world.GetComponent<ColliderComponent>(entity)) {
        bodyPos += normRot * col->centerOffset;
    }
    m_impl->BodyIface().SetPositionAndRotation(bid, ToJph(bodyPos), ToJph(normRot), JPH::EActivation::Activate);
    return true;
}

std::shared_ptr<void> PhysicsWorld::BuildHeightFieldShapeOpaque(
    const float* worldSpaceHeights,
    std::uint32_t sampleCount,
    const Vec3& scale
) {
    if (!worldSpaceHeights || sampleCount < 16) return nullptr;
    auto pin = std::make_shared<JoltGlobalsPin>();
    JPH::HeightFieldShapeSettings hfs(worldSpaceHeights, JPH::Vec3(0.0f, 0.0f, 0.0f), ToJphVec(scale), sampleCount);
    hfs.mBlockSize = 4;
    auto res = hfs.Create();
    if (!res.IsValid()) {
        VIPTERRA_LOG_ERROR("Physics", "Failed to bake Jolt HeightFieldShape async: ", res.GetError().c_str());
        return nullptr;
    }
    auto wrapper = std::make_shared<OpaqueJoltShape>();
    wrapper->joltPin = std::move(pin);
    wrapper->shape = res.Get();
    return wrapper;
}

bool PhysicsWorld::SetEntityHeightFieldShape(
    Entity entity,
    const Vec3& originOffset,
    const std::shared_ptr<void>& opaqueShape,
    std::uint16_t collisionLayer,
    std::uint16_t collisionMask
) {
    if (!m_impl->initialized || entity.IsNull() || !opaqueShape) return false;
    const auto wrapper = std::static_pointer_cast<OpaqueJoltShape>(opaqueShape);
    if (!wrapper || !wrapper->shape) return false;

    auto& bi = m_impl->BodyIface();
    const std::uint64_t packed = entity.Pack();
    if (auto it = m_impl->entityToBody.find(packed); it != m_impl->entityToBody.end()) {
        if (!it->second.IsInvalid()) {
            m_impl->ClearSlot(it->second);
            bi.RemoveBody(it->second);
            bi.DestroyBody(it->second);
        }
        m_impl->entityToBody.erase(it);
    }
    m_impl->bodyStates.erase(packed);
    m_impl->customCompoundEntities.erase(packed);

    JPH::BodyCreationSettings bcs(
        wrapper->shape, ToJph(originOffset), JPH::Quat::sIdentity(),
        JPH::EMotionType::Static, Layers::NON_MOVING
    );
    bcs.mFriction = 0.85f;
    JPH::Body* body = bi.CreateBody(bcs);
    if (!body) return false;

    const JPH::BodyID id = body->GetID();
    bi.AddBody(id, JPH::EActivation::DontActivate);
    m_impl->entityToBody[packed] = id;
    m_impl->RegisterSlot(id, BodySlot{
        packed, id.GetSequenceNumber(), collisionLayer, collisionMask, false, true, "Terrain"
    });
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
    auto shape = BuildHeightFieldShapeOpaque(worldSpaceHeights, sampleCount, scale);
    return SetEntityHeightFieldShape(entity, originOffset, shape, collisionLayer, collisionMask);
}

std::shared_ptr<void> PhysicsWorld::BuildCompoundMeshShapeOpaque(const std::vector<CollisionSectionData>& sections) {
    if (sections.empty()) return nullptr;
    auto pin = std::make_shared<JoltGlobalsPin>();
    std::vector<JPH::ShapeRefC> subShapes;
    subShapes.reserve(sections.size());

    for (const auto& sec : sections) {
        if (sec.vertices.empty() || sec.indices.size() < 3) continue;
        JPH::VertexList jVerts;
        jVerts.reserve(sec.vertices.size());
        for (const auto& p : sec.vertices) {
            jVerts.emplace_back(p.x, p.y, p.z);
        }
        JPH::IndexedTriangleList jTris;
        jTris.reserve(sec.indices.size() / 3);
        for (std::size_t i = 0; i + 2 < sec.indices.size(); i += 3) {
            const std::uint32_t i0 = sec.indices[i];
            const std::uint32_t i1 = sec.indices[i + 1];
            const std::uint32_t i2 = sec.indices[i + 2];
            if (i0 < jVerts.size() && i1 < jVerts.size() && i2 < jVerts.size()) {
                jTris.emplace_back(i0, i1, i2, 0u);
            }
        }
        if (jTris.empty()) continue;
        JPH::MeshShapeSettings mss(std::move(jVerts), std::move(jTris));
        mss.mBuildQuality = JPH::MeshShapeSettings::EBuildQuality::FavorBuildSpeed;
        auto res = mss.Create();
        if (res.IsValid()) {
            subShapes.push_back(res.Get());
        }
    }

    if (subShapes.empty()) return nullptr;
    auto wrapper = std::make_shared<OpaqueJoltShape>();
    wrapper->joltPin = std::move(pin);
    if (subShapes.size() == 1) {
        wrapper->shape = subShapes[0];
        return wrapper;
    }

    JPH::StaticCompoundShapeSettings compound;
    for (const auto& s : subShapes) {
        compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), s);
    }
    auto res = compound.Create();
    if (!res.IsValid()) {
        return nullptr;
    }
    wrapper->shape = res.Get();
    return wrapper;
}

bool PhysicsWorld::SetEntityCompoundShape(
    Entity entity,
    const Vec3& worldPosition,
    const std::shared_ptr<void>& opaqueShape,
    std::uint16_t collisionLayer,
    std::uint16_t collisionMask
) {
    if (!m_impl->initialized || entity.IsNull()) return false;
    auto& bi = m_impl->BodyIface();
    const std::uint64_t packed = entity.Pack();

    if (auto it = m_impl->entityToBody.find(packed); it != m_impl->entityToBody.end()) {
        if (!it->second.IsInvalid()) {
            m_impl->ClearSlot(it->second);
            bi.RemoveBody(it->second);
            bi.DestroyBody(it->second);
        }
        m_impl->entityToBody.erase(it);
    }
    m_impl->bodyStates.erase(packed);
    m_impl->customCompoundEntities.erase(packed);

    auto wrapper = std::static_pointer_cast<OpaqueJoltShape>(opaqueShape);
    if (!wrapper || !wrapper->shape) {
        return false;
    }

    JPH::BodyCreationSettings bcs(
        wrapper->shape, ToJph(worldPosition), JPH::Quat::sIdentity(),
        JPH::EMotionType::Static, Layers::NON_MOVING
    );
    bcs.mFriction = 0.8f;
    JPH::Body* body = bi.CreateBody(bcs);
    if (!body) return false;

    const JPH::BodyID id = body->GetID();
    bi.AddBody(id, JPH::EActivation::DontActivate);
    m_impl->entityToBody[packed] = id;
    m_impl->customCompoundEntities.insert(packed);
    m_impl->RegisterSlot(id, BodySlot{
        packed, id.GetSequenceNumber(), collisionLayer, collisionMask, false, true, "Voxel"
    });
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
        cc->fallDistance = 0.0f;
        SetCharacterStance(world, entity, CharacterStance::Swimming);
    } else if (cc->stance == CharacterStance::Swimming) {
        cc->isInWater = false;
        if (!SetCharacterStance(world, entity, CharacterStance::Standing)) {
            if (!SetCharacterStance(world, entity, CharacterStance::Crouching)) {
                SetCharacterStance(world, entity, CharacterStance::Prone);
            }
        }
    }
    return true;
}

bool PhysicsWorld::ApplyCharacterKnockback(World& world, Entity entity, const Vec3& velocity) {
    if (!m_impl->initialized || !world.IsAlive(entity)) return false;
    auto* cc = world.GetComponent<CharacterControllerComponent>(entity);
    if (!cc) return false;
    cc->knockbackVelocity += velocity;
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
        CharStanceFilter(const Impl* impl, JPH::BodyID selfId, std::uint16_t myLayer, std::uint16_t myMask)
            : m_impl(impl), m_self(selfId), m_layer(myLayer), m_mask(myMask) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            if (id == m_self) return false;
            if (const auto* b = m_impl->physicsSystem->GetBodyLockInterfaceNoLock().TryGetBody(id)) {
                if (b->IsSensor()) return false;
            }
            if (const BodySlot* s = m_impl->LookupSlot(id)) {
                return ((s->layer & m_mask) != 0) && ((m_layer & s->mask) != 0);
            }
            return true;
        }
    private:
        const Impl* m_impl;
        JPH::BodyID m_self;
        std::uint16_t m_layer;
        std::uint16_t m_mask;
    } selfFilter(m_impl.get(), cv->GetInnerBodyID(), cc->collisionLayer, cc->collisionMask);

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
        const Entity parent = world.GetParent(entity);
        if (parent.IsNull()) {
            tf->position = position;
            tf->InvalidateLocalCache();
        } else {
            const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
            tf->position = Vec3(glm::inverse(parentWorld) * Vec4(position, 1.0f));
            tf->InvalidateLocalCache();
        }
    }
    auto it = m_impl->characters.find(entity.Pack());
    if (it == m_impl->characters.end() || !it->second.virtualChar) return false;
    it->second.virtualChar->SetPosition(ToJph(position));
    it->second.prevY = position.y;
    it->second.hasPrevY = true;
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
        MaskBodyFilter(const Impl* impl, std::uint16_t mask, std::uint64_t ignorePacked)
            : m_impl(impl), m_mask(mask), m_ignore(ignorePacked) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            const BodySlot* s = m_impl->LookupSlot(id);
            if (!s) return true;
            if (m_ignore != Entity::Null().Pack() && s->entityPacked == m_ignore) return false;
            return (s->layer & m_mask) != 0;
        }
    private:
        const Impl* m_impl;
        std::uint16_t m_mask;
        std::uint64_t m_ignore;
    } bodyFilter(m_impl.get(), layerMask, ignoreEntity.Pack());

    if (!m_impl->physicsSystem->GetNarrowPhaseQuery().CastRay(ray, hit, {}, olFilter, bodyFilter)) {
        return out;
    }

    out.hit = true;
    out.distance = hit.mFraction * maxDistance;
    out.point = origin + dir * out.distance;

    if (const BodySlot* s = m_impl->LookupSlot(hit.mBodyID)) {
        out.entity = Entity::Unpack(s->entityPacked);
        out.hitboxTag = s->hitboxTag;
        out.collisionLayer = s->layer;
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
    Entity ignoreEntity,
    bool ignoreTriggers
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
        MaskBodyFilter(const Impl* impl, std::uint16_t mask, std::uint64_t ignorePacked)
            : m_impl(impl), m_mask(mask), m_ignore(ignorePacked) {}
        bool ShouldCollide(const JPH::BodyID& id) const override {
            const BodySlot* s = m_impl->LookupSlot(id);
            if (!s) return true;
            if (m_ignore != Entity::Null().Pack() && s->entityPacked == m_ignore) return false;
            return (s->layer & m_mask) != 0;
        }
    private:
        const Impl* m_impl;
        std::uint16_t m_mask;
        std::uint64_t m_ignore;
    } bodyFilter(m_impl.get(), layerMask, ignoreEntity.Pack());

    m_impl->physicsSystem->GetNarrowPhaseQuery().CastShape(
        shapeCast, JPH::ShapeCastSettings(), JPH::RVec3::sZero(), collector, {}, olFilter, bodyFilter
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
    if (const BodySlot* s = m_impl->LookupSlot(h.mBodyID2)) {
        out.entity = Entity::Unpack(s->entityPacked);
        out.hitboxTag = s->hitboxTag;
        out.collisionLayer = s->layer;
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

    result.reserve(collector.mHits.size());
    for (const auto& hit : collector.mHits) {
        const BodySlot* s = m_impl->LookupSlot(hit.mBodyID2);
        if (s && (s->layer & layerMask) != 0) {
            const Entity e = Entity::Unpack(s->entityPacked);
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
    result.reserve(collector.mHits.size());
    for (const auto& hit : collector.mHits) {
        const BodySlot* s = m_impl->LookupSlot(hit.mBodyID2);
        if (s && (s->layer & layerMask) != 0) {
            const Entity e = Entity::Unpack(s->entityPacked);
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
        } else if (auto vit = m_impl->vehicles.find(e.Pack()); vit != m_impl->vehicles.end()) {
            bid = vit->second.chassisBodyId;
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
    const std::uint64_t packed = entity.Pack();
    return m_impl->entityToBody.find(packed) != m_impl->entityToBody.end() ||
           m_impl->vehicles.find(packed) != m_impl->vehicles.end();
}

std::size_t PhysicsWorld::GetBodyCount() const {
    return m_impl->entityToBody.size() + m_impl->characters.size() + m_impl->vehicles.size();
}

std::size_t PhysicsWorld::GetActiveBodyCount() const {
    if (!m_impl->initialized || !m_impl->physicsSystem) return 0;
    return static_cast<std::size_t>(m_impl->physicsSystem->GetNumActiveBodies(JPH::EBodyType::RigidBody));
}

void PhysicsWorld::Shutdown() {
    if (!m_impl->initialized) return;
    ResetBodies();
    m_impl->meshShapeCache.clear();
    m_impl->boxShapeCache.clear();
    m_impl->sphereShapeCache.clear();
    m_impl->capsuleShapeCache.clear();
    m_impl->cylinderShapeCache.clear();
    m_impl->bodySlots.clear();
    m_impl->justDeactivatedWords.reset();
    m_impl->justDeactivatedWordCount = 0;
    m_impl->physicsSystem.reset();
    m_impl->activationListener.reset();
    m_impl->contactListener.reset();
    m_impl->jobSystem.reset();
    m_impl->tempAllocator.reset();
    m_impl->initialized = false;
    ReleaseJoltGlobals();
}

} // namespace vipterra
