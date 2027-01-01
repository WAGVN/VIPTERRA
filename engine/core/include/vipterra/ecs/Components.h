#pragma once
/**
 * @file Components.h
 * @brief VIPTERRA 全部 12 类核心 ECS 组件与 PBR 材质数据结构定义
 * @details
 *  组件列表：
 *   1. TagComponent           （名称、标签、唯一 UUID、启用状态）
 *   2. TransformComponent     （局部位置/旋转/缩放 + 缓存的世界矩阵）
 *   3. HierarchyComponent     （父子层级引用）
 *   4. CameraComponent        （透视/正交相机参数、主相机标记）
 *   5. MeshRendererComponent  （网格路径/内建类型 + 完整 PBR 材质）
 *   6. LightComponent         （方向光/点光/聚光 + 阴影参数）
 *   7. EnvironmentComponent   （Poly Haven HDRI IBL 路径、强度、天空盒开关）
 *   8. RigidBodyComponent     （静态/动态/运动学刚体、质量、阻尼）
 *   9. ColliderComponent      （Box/Sphere/Capsule 碰撞体 + 触发器）
 *  10. AudioSourceComponent   （3D 空间音频源参数）
 *  11. AudioListenerComponent （3D 音频听者标记）
 *  12. ScriptComponent        （Lua 脚本路径、启用状态、运行期状态句柄）
 */

#include "vipterra/animation/AnimationTypes.h"
#include "vipterra/core/Types.h"
#include "vipterra/core/Uuid.h"
#include "vipterra/ecs/Entity.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vipterra {

struct GltfAsset;

// ============================================================================
// 通用枚举定义
// ============================================================================

enum class AlphaMode : std::uint8_t {
    Opaque = 0,
    Mask   = 1,
    Blend  = 2
};

enum class LightType : std::uint8_t {
    Directional = 0,
    Point       = 1,
    Spot        = 2
};

enum class ProjectionType : std::uint8_t {
    Perspective  = 0,
    Orthographic = 1
};

enum class BodyMotionType : std::uint8_t {
    Static    = 0,
    Dynamic   = 1,
    Kinematic = 2
};

enum class ColliderShapeType : std::uint8_t {
    Box         = 0,
    Sphere      = 1,
    Capsule     = 2,
    Cylinder    = 3,
    Mesh        = 4,
    HeightField = 5
};

enum class CharacterStance : std::uint8_t {
    Standing  = 0,
    Crouching = 1,
    Prone     = 2,
    Swimming  = 3
};

/// 角色控制器移动模式（步行 / 攀爬 / 滑翔 / 游泳 / 自由飞行）
enum class CharacterMovementMode : std::uint8_t {
    Walking  = 0,
    Climbing = 1,
    Gliding  = 2,
    Swimming = 3,
    Flying   = 4
};

/// 材质着色模型（写实 PBR / 二次元卡通 Toon / 无光照 Unlit / 动态水面 Water）
enum class ShadingModel : std::uint8_t {
    PBR   = 0,
    Toon  = 1,
    Unlit = 2,
    Water = 3
};

enum class AudioBus : std::uint8_t {
    Master  = 0,
    SFX     = 1,
    Music   = 2,
    Voice   = 3,
    Ambient = 4
};

enum class AudioRolloff : std::uint8_t {
    Inverse     = 0,
    Linear      = 1,
    Exponential = 2
};

enum class PrimitiveMeshType : std::uint8_t {
    None     = 0,
    Cube     = 1,
    Sphere   = 2,
    Plane    = 3,
    Cylinder = 4,
    Capsule  = 5
};

// ============================================================================
// 完整金属-粗糙度 PBR 材质数据（完全对齐 glTF 2.0 规范）
// ============================================================================

struct PbrMaterialData {
    std::string name = "DefaultMaterial";

    Vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
    float metallicFactor = 0.0f;
    float roughnessFactor = 0.5f;
    Vec3 emissiveFactor{0.0f, 0.0f, 0.0f};
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    float alphaCutoff = 0.5f;
    AlphaMode alphaMode = AlphaMode::Opaque;
    bool doubleSided = false;
    bool nearestFilter = false; // 像素风体素/贴图图集启用最近邻采样
    bool voxelDynamicLighting = false; // 开启 GPU 端体素动态天光与季节草叶着色
    Vec2 uvScale{1.0f, 1.0f};
    Vec2 uvOffset{0.0f, 0.0f};

    // 5 张标准 PBR 贴图路径（支持磁盘路径或 glTF 内嵌缓存键）
    std::string baseColorTexture;
    std::string normalTexture;
    std::string metallicRoughnessTexture;
    std::string occlusionTexture;
    std::string emissiveTexture;

    // 风格化卡通着色、描边、风吹摆动与动态水面参数
    ShadingModel shadingModel = ShadingModel::PBR;
    Vec3 toonShadowColor{0.58f, 0.52f, 0.66f};
    float toonShadowThreshold = 0.45f;
    float toonShadowSmoothness = 0.06f;
    Vec3 rimColor{1.0f, 0.96f, 0.90f};
    float rimPower = 3.5f;
    float rimIntensity = 0.45f;
    float outlineWidth = 0.0f; // > 0 时启用背面挤出描边
    Vec4 outlineColor{0.12f, 0.09f, 0.14f, 1.0f};
    float windStrength = 0.0f; // > 0 时顶点按世界高度随风摆动
    float windFrequency = 1.8f;
    float waterWaveScale = 1.0f;
    float waterWaveSpeed = 1.0f;
};

// ============================================================================
// 12 大核心组件
// ============================================================================

/// 1. 实体标识与元数据组件
struct TagComponent {
    std::string name = "Entity";
    std::string tag = "Default";
    Uuid uuid{}; // 由 World::CreateEntity 或反序列化显式赋值，避免无意义默认生成
    bool active = true;
};

/// 2. 空间变换组件（局部坐标系采用右手系：+X 右，+Y 上，+Z 朝外）
struct TransformComponent {
    Vec3 position{0.0f, 0.0f, 0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f}; // (w, x, y, z)
    Vec3 scale{1.0f, 1.0f, 1.0f};

    // 由 TransformSystem 每帧根据父子关系自动更新的缓存世界矩阵
    Mat4 worldMatrix{1.0f};
    bool dirty = true;

    // 增量变换本地缓存（非序列化运行期状态，兼容直接改写 position/rotation/scale 字段）
    Vec3 cachedPosition{0.0f, 0.0f, 0.0f};
    Quat cachedRotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 cachedScale{1.0f, 1.0f, 1.0f};
    Mat4 cachedLocalMatrix{1.0f};
    bool cacheValid = false;

    /// 直接按旋转矩阵三列乘以缩放+平移构造局部矩阵，消除多余矩阵乘法
    Mat4 GetLocalMatrix() const {
        const float rotLen2 = glm::dot(rotation, rotation);
        const Quat safeRot = (rotLen2 > 1e-12f)
            ? (rotation * (1.0f / std::sqrt(rotLen2)))
            : Quat(1.0f, 0.0f, 0.0f, 0.0f);
        const Mat3 rot = glm::toMat3(safeRot);
        Mat4 m(1.0f);
        m[0] = Vec4(rot[0] * scale.x, 0.0f);
        m[1] = Vec4(rot[1] * scale.y, 0.0f);
        m[2] = Vec4(rot[2] * scale.z, 0.0f);
        m[3] = Vec4(position, 1.0f);
        return m;
    }

    /// 检查本地 TRS 或 dirty 是否发生变化；若变化则重算 cachedLocalMatrix 并返回 true
    bool RefreshLocalCache() {
        if (!cacheValid || dirty ||
            position != cachedPosition ||
            rotation != cachedRotation ||
            scale != cachedScale) {
            cachedPosition = position;
            cachedRotation = rotation;
            cachedScale = scale;
            cachedLocalMatrix = GetLocalMatrix();
            cacheValid = true;
            return true;
        }
        return false;
    }

    void InvalidateLocalCache() noexcept {
        dirty = true;
        cacheValid = false;
    }

    Vec3 GetEulerDegrees() const {
        return glm::degrees(glm::eulerAngles(glm::normalize(rotation)));
    }

    void SetEulerDegrees(const Vec3& eulerDeg) {
        rotation = glm::quat(glm::radians(eulerDeg));
        dirty = true;
    }

    Vec3 GetWorldPosition() const {
        return Vec3(worldMatrix[3]);
    }

    Vec3 GetForward() const {
        return glm::normalize(rotation * Vec3(0.0f, 0.0f, -1.0f));
    }

    Vec3 GetRight() const {
        return glm::normalize(rotation * Vec3(1.0f, 0.0f, 0.0f));
    }

    Vec3 GetUp() const {
        return glm::normalize(rotation * Vec3(0.0f, 1.0f, 0.0f));
    }
};

/// 3. 父子层级关系组件
struct HierarchyComponent {
    Entity parent = Entity::Null();
    std::vector<Entity> children;
};

/// 4. 相机组件
struct CameraComponent {
    ProjectionType projectionType = ProjectionType::Perspective;
    float fovDegrees = 60.0f;
    float orthoSize = 10.0f;
    float nearPlane = 0.1f;
    float farPlane = 1000.0f;
    bool isPrimary = false;
    Vec4 clearColor{0.08f, 0.09f, 0.12f, 1.0f};
};

/// 5. 网格渲染组件（支持内建几何体与 glTF 网格键）
struct MeshRendererComponent {
    std::string meshPath; // 网格资产标识（如 "primitive://sphere" 或 "assets/models/x.glb#0"）
    PrimitiveMeshType primitive = PrimitiveMeshType::None;
    std::uint32_t submeshIndex = 0;
    PbrMaterialData material;
    bool castShadows = true;
    bool receiveShadows = true;
    bool visible = true;
};

/// 6. 光源组件
struct LightComponent {
    LightType type = LightType::Directional;
    Vec3 color{1.0f, 1.0f, 1.0f};
    float intensity = 3.0f;
    float range = 25.0f;
    float spotInnerAngleDeg = 20.0f;
    float spotOuterAngleDeg = 35.0f;
    bool castShadows = false;
    float shadowBias = 0.0015f;
    float shadowNormalBias = 0.02f;
};

/// 7. 环境与 IBL 照明组件（留空时自动使用内置程序化天空 IBL）
struct EnvironmentComponent {
    std::string hdriPath;
    float intensity = 1.0f;
    float skyboxExposure = 1.0f;
    float rotationYawDeg = 0.0f;
    bool drawSkybox = true;
};

/// 8. 3D 刚体组件（由 JoltPhysics 驱动）
struct RigidBodyComponent {
    BodyMotionType motionType = BodyMotionType::Dynamic;
    float mass = 1.0f;
    float linearDamping = 0.05f;
    float angularDamping = 0.05f;
    float friction = 0.5f;
    float restitution = 0.25f;
    float gravityFactor = 1.0f;
    bool useGravity = true;
    bool allowSleep = true;
    bool isAwake = true;
    bool enableCCD = false; // 开启高速连续碰撞检测（LinearCast），防子弹/高速碎片穿模
    Vec3 initialLinearVelocity{0.0f};
    Vec3 initialAngularVelocity{0.0f};
};

/// 9. 3D 碰撞体组件
struct ColliderComponent {
    ColliderShapeType shapeType = ColliderShapeType::Box;
    Vec3 boxHalfExtents{0.5f, 0.5f, 0.5f};
    float sphereRadius = 0.5f;
    float capsuleHalfHeight = 0.5f;
    float capsuleRadius = 0.35f;
    float cylinderHalfHeight = 0.5f;
    float cylinderRadius = 0.5f;
    std::string meshAssetKey; // 当 shapeType == Mesh 时使用的网格键（留空则回退同实体 MeshRendererComponent）
    Vec3 centerOffset{0.0f};
    bool isTrigger = false;
    std::uint16_t collisionLayer = 0x0001; // 16 位碰撞层掩码（物理过滤与子弹屏蔽）
    std::uint16_t collisionMask = 0xFFFF;
    std::string hitboxTag; // 命中部位标签（例如 "Head" / "Torso" / "Limb"）
};

/// 10. 3D 空间音频源组件（由 miniaudio 驱动，支持总线上控与 3 种 3D 衰减模型）
struct AudioSourceComponent {
    std::string clipPath;
    float volume = 1.0f;
    float pitch = 1.0f;
    float minDistance = 1.0f;
    float maxDistance = 50.0f;
    bool loop = false;
    bool spatial3D = true;
    bool playOnStart = false;
    AudioBus bus = AudioBus::SFX;
    AudioRolloff rolloff = AudioRolloff::Inverse;
    float rolloffFactor = 1.0f;

    // 运行期状态与指令（由 AudioEngine 消费）
    bool isPlaying = false;
    bool requestPlay = false;
    bool requestPause = false;
    bool requestStop = false;
};

/// 11. 3D 音频听者组件
struct AudioListenerComponent {
    bool isPrimary = true;
    float masterGain = 1.0f;
};

/// 12. Lua 脚本组件
struct ScriptComponent {
    std::string scriptPath;
    std::string inlineSource; // 可选：直接内联脚本源码（方便单元测试与 AI 快速原型）
    bool enabled = true;
    bool started = false;
};

/// 13. 骨骼动画组件（支持基态播放、交叉淡入融合与上下半身分层混合）
struct AnimatorComponent {
    std::string assetPath;
    int skeletonIndex = 0;

    std::string currentClip;
    float currentTime = 0.0f;
    float playbackSpeed = 1.0f;
    bool playing = true;
    bool loop = true;

    // 交叉淡入融合目标态
    std::string nextClip;
    float nextTime = 0.0f;
    float transitionDuration = 0.0f;
    float transitionElapsed = 0.0f;
    bool nextLoop = true;

    // 上半身独立混合层（如奔跑同时举枪瞄准/换弹）
    std::string upperBodyClip;
    float upperBodyTime = 0.0f;
    float upperBodyWeight = 0.0f;
    std::string upperBodyRootBone;
    bool upperBodyLoop = true;

    std::vector<float> morphWeights;

    // 动画事件通知、顿帧（Hitstop）与头部/瞄准注视 IK
    std::vector<AnimNotifyEvent> events;
    std::vector<std::string> firedEvents; // 本帧跨过触发点的事件名称列表
    float hitstopTimer = 0.0f;            // > 0 时暂停动画推进并倒计时

    bool lookAtEnabled = false;
    Vec3 lookAtWorldTarget{0.0f};
    std::string lookAtBoneName = "Head";
    float lookAtWeight = 0.85f;
    float lookAtMaxAngleDeg = 60.0f;

    // 动画状态机、骨骼权重遮罩、叠加层、根运动提取与 2-Bone / Foot IK
    bool useStateMachine = false;
    AnimStateMachine stateMachine;
    AnimBoneMask upperBodyMask;
    std::string additiveClip;
    float additiveTime = 0.0f;
    float additiveWeight = 0.0f;
    AnimBoneMask additiveMask;

    bool extractRootMotion = false;
    std::string rootMotionBoneName;
    Vec3 rootMotionDeltaPos{0.0f};
    Quat rootMotionDeltaRot{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 prevRootBonePos{0.0f};
    Quat prevRootBoneRot{1.0f, 0.0f, 0.0f, 0.0f};
    bool hasPrevRootPose = false;

    struct TwoBoneIkRequest {
        bool enabled = false;
        std::string rootBone;
        std::string midBone;
        std::string endBone;
        Vec3 targetWorldPos{0.0f};
        Vec3 poleWorldPos{0.0f, 0.0f, 1.0f};
        float weight = 1.0f;
    };
    std::vector<TwoBoneIkRequest> ikChains;
    bool enableFootIk = false;
    std::string leftFootBone;
    std::string rightFootBone;
    float footRayHeight = 0.6f;
    float footRayDepth = 0.6f;
    std::uint32_t lodFrameSkip = 1u;

    // 运行期由 AnimationSystem 计算（供 GPU 蒙皮与 BoneAttachment 读取）
    std::vector<std::string> boneNames;
    std::vector<Mat4> boneMatrices;
    std::vector<Mat4> boneModelMatrices;

    // 非序列化运行期缓存（避免每帧查找资产/片段/骨骼字符串并支持距离分帧 LOD）
    struct AnimRuntimeCache {
        std::shared_ptr<const GltfAsset> asset;
        const void* assetMgrPtr = nullptr;
        std::uint64_t assetGen = 0;
        std::string cachedAssetPath;
        int cachedSkeletonIndex = -1;

        std::string cachedCurrentClip;
        int cachedCurrentClipIdx = -1;
        std::string cachedNextClip;
        int cachedNextClipIdx = -1;
        std::string cachedUpperClip;
        int cachedUpperClipIdx = -1;
        std::string cachedUpperRootBone;
        int cachedUpperRootBoneIdx = -1;
        std::string cachedLookAtBone;
        int cachedLookAtBoneIdx = -1;

        std::uint32_t lodFrameCounter = 0;
        bool evaluatedOnce = false;
    } runtimeCache;

    void CrossFade(const std::string& clipName, float durationSec = 0.2f, bool loopNext = true) {
        if (clipName.empty() || clipName == currentClip) return;
        if (durationSec <= 0.001f) {
            currentClip = clipName;
            currentTime = 0.0f;
            loop = loopNext;
            nextClip.clear();
            transitionDuration = 0.0f;
            transitionElapsed = 0.0f;
            return;
        }
        nextClip = clipName;
        nextTime = 0.0f;
        nextLoop = loopNext;
        transitionDuration = durationSec;
        transitionElapsed = 0.0f;
    }
};

/// 14. 骨骼挂点组件（将武器/头盔/特效精准绑定到目标角色骨骼上）
struct BoneAttachmentComponent {
    Entity targetEntity = Entity::Null();
    Uuid targetUuid;
    std::string boneName;
    Vec3 localPosition{0.0f};
    Vec3 localEulerDeg{0.0f};
    Vec3 localScale{1.0f};

    // 非序列化运行期缓存（O(1) 骨骼下标复用）
    int cachedBoneIdx = -1;
    std::string cachedBoneName;
    std::uint64_t cachedTargetPacked = 0;
};

/// 14b. 骨架链接组件（将多图元拆分后的子网格实体关联回父节点/目标实体的 AnimatorComponent）
struct SkeletonLinkComponent {
    Entity animatorEntity = Entity::Null();
    Uuid animatorUuid{};
};

/// 15. 多级细节（LOD）组件（按相机距离自动切换模型并支持远距剔除）
struct LodGroupComponent {
    struct LodLevel {
        std::string meshPath;
        float maxDistance = 50.0f;
    };
    std::vector<LodLevel> levels;
    float cullDistance = 600.0f;
};

/// 16. 虚拟角色控制器组件（基于 JPH::CharacterVirtual：步行/爬墙/滑翔/游泳/飞行与姿态切换）
struct CharacterControllerComponent {
    float radius = 0.35f;
    float standingHeight = 1.80f;
    float crouchHeight = 1.15f;
    float proneHeight = 0.55f;
    float swimHeight = 0.60f;
    float maxSlopeAngleDeg = 45.0f;
    float maxStepHeight = 0.38f;
    float mass = 75.0f;
    float gravityScale = 1.0f;
    float jumpSpeed = 5.5f;
    std::uint16_t collisionLayer = 0x0002;
    std::uint16_t collisionMask = 0xFFFF;
    CharacterStance stance = CharacterStance::Standing;
    CharacterMovementMode movementMode = CharacterMovementMode::Walking;

    // 开放世界与沙盒高级移动参数
    float climbSpeed = 3.2f;
    float glideGravityScale = 0.15f;
    float glideMaxFallSpeed = 2.2f;
    float swimSpeed = 4.0f;
    float flySpeed = 8.0f;
    bool sneakEdgeClamp = false; // 开启潜行防跌落（在方块/悬崖边缘自动制动）

    // 运行期输入与物理回写状态
    Vec3 desiredVelocity{0.0f};
    float desiredVerticalVelocity = 0.0f; // 游泳/飞行模式下的垂直期望速度
    float verticalVelocity = 0.0f;
    bool jumpRequested = false;
    bool isGrounded = false;
    Vec3 groundNormal{0.0f, 1.0f, 0.0f};
    Vec3 wallNormal{0.0f, 0.0f, 1.0f};
    bool isInWater = false;
    float waterSurfaceY = 0.0f;
    float fallDistance = 0.0f;          // 离地后累计下落高度（落地清零前供脚本读取摔落伤害）
    Vec3 knockbackVelocity{0.0f};
    Vec3 windVelocity{0.0f};
    float jumpBufferTimer = 0.0f;
    float coyoteTimer = 0.0f;
};

/// 17. 四轮载具约束组件（基于 JPH::VehicleConstraint + WheeledVehicleController）
struct VehicleComponent {
    struct WheelConfig {
        Vec3 position{0.0f};
        float radius = 0.36f;
        float width = 0.22f;
        float suspensionMinLength = 0.14f;
        float suspensionMaxLength = 0.42f;
        float suspensionFrequency = 1.8f;
        float suspensionDamping = 0.6f;
        bool steerable = false;
        bool driven = true;
        bool hasHandbrake = false;
    };

    std::array<WheelConfig, 4> wheels{
        WheelConfig{Vec3(-0.85f, -0.20f,  1.35f), 0.36f, 0.22f, 0.14f, 0.42f, 1.8f, 0.6f, true,  true, false}, // 左前 FL
        WheelConfig{Vec3( 0.85f, -0.20f,  1.35f), 0.36f, 0.22f, 0.14f, 0.42f, 1.8f, 0.6f, true,  true, false}, // 右前 FR
        WheelConfig{Vec3(-0.85f, -0.20f, -1.35f), 0.36f, 0.22f, 0.14f, 0.42f, 1.8f, 0.6f, false, true, true},  // 左后 RL
        WheelConfig{Vec3( 0.85f, -0.20f, -1.35f), 0.36f, 0.22f, 0.14f, 0.42f, 1.8f, 0.6f, false, true, true}   // 右后 RR
    };

    Vec3 chassisHalfExtents{0.92f, 0.42f, 2.05f};
    float chassisMass = 1250.0f;
    float centerOfMassDrop = -0.35f; // 降低质心提升越野稳定性
    float maxEngineTorque = 580.0f;
    float maxRpm = 6200.0f;
    float maxSteerAngleDeg = 34.0f;
    std::uint16_t collisionLayer = 0x0004;
    std::uint16_t collisionMask = 0xFFFF;

    // 驾驶员控制输入 [-1..1] / [0..1]
    float throttle = 0.0f;
    float steer = 0.0f;     // 正值右转，负值左转
    float brake = 0.0f;
    float handbrake = 0.0f;

    // 运行期回写仪表与轮毂世界位姿
    float speedKmh = 0.0f;
    float engineRpm = 900.0f;
    int currentGear = 1;
    std::array<Vec3, 4> wheelWorldPos{};
    std::array<Quat, 4> wheelWorldRot{Quat{1,0,0,0}, Quat{1,0,0,0}, Quat{1,0,0,0}, Quat{1,0,0,0}};
};

/// 18. 高度图地形组件（支持 8/16-bit 高度图、RGBA 4 层 Splatmap 与 Jolt HeightField 物理）
struct TerrainPatch {
    AABB localBounds;
    std::uint32_t indexOffset = 0;
    std::uint32_t indexCount = 0;
};

struct TerrainComponent {
    std::string heightmapPath;
    std::string splatmapPath;
    std::array<std::string, 4> layerAlbedoPaths{};
    std::array<std::string, 4> layerNormalPaths{};
    Vec4 layerUvScales{24.0f, 24.0f, 24.0f, 24.0f};
    Vec4 layerRoughness{0.85f, 0.90f, 0.78f, 0.88f};

    float sizeX = 256.0f;
    float sizeZ = 256.0f;
    float maxHeight = 48.0f;
    std::uint32_t sampleCount = 64; // 正方形网格分辨率（建议 32/64/128 等 8 的倍数以匹配 Jolt HeightFieldShape）
    std::vector<float> heights;     // 归一化 [0, 1] 高度阵列，长度 = sampleCount * sampleCount
    std::string meshKey;            // 由 TerrainSystem 自动填充的渲染网格键
    bool castShadows = true;
    bool receiveShadows = true;
    bool dirty = true;
    std::vector<TerrainPatch> patches; // 按区块分块预计算的局部 AABB 与索引范围（供渲染裁剪使用）

    // 多 Tile 分块地形与 4 级几何 LOD / 接缝裙边参数
    int tileX = 0;
    int tileZ = 0;
    bool isTiled = false;
    int currentLod = 0;
    int maxLodLevels = 4;
    float skirtDepth = 4.0f;
    std::array<float, 4> lodDistances{250.0f, 600.0f, 1200.0f, 2500.0f};
    std::array<std::string, 4> lodMeshKeys{};
    bool physicsReady = false;
};

/// 19. GPU 公告牌序列帧粒子发射器组件（枪口火焰、烟雾弹、受击火花与环境粒子）
struct ParticleEmitterComponent {
    std::string texturePath;
    int atlasCols = 1;
    int atlasRows = 1;
    bool playing = true;
    bool loop = true;
    bool additive = true;
    float spawnRate = 24.0f;
    std::uint32_t maxParticles = 256;
    std::uint32_t pendingBurst = 0;

    float minLifetime = 0.45f;
    float maxLifetime = 1.10f;
    Vec3 spawnBoxExtents{0.1f, 0.1f, 0.1f};
    Vec3 initialVelocity{0.0f, 2.2f, 0.0f};
    Vec3 velocitySpread{0.9f, 0.5f, 0.9f};
    Vec3 acceleration{0.0f, -1.5f, 0.0f};
    float drag = 0.35f;
    float startSize = 0.35f;
    float endSize = 0.08f;
    Vec4 startColor{1.0f, 0.78f, 0.32f, 1.0f};
    Vec4 endColor{0.35f, 0.35f, 0.38f, 0.0f};
};

/// 20. GPU 硬件实例化网格组件（单次 DrawCall 绘制成千上万花草/树木/道具/弹壳）
struct InstancedMeshComponent {
    std::string meshPath;
    PrimitiveMeshType primitive = PrimitiveMeshType::None;
    PbrMaterialData material;
    std::vector<Mat4> transforms;
    std::vector<Vec4> colors; // 可选每实例染色，留空或长度不足时默认白色
    bool castShadows = false;
    bool receiveShadows = true;
    bool visible = true;
    bool dirty = true;
};

/// 21. 武器刀光 / 运动轨迹拖尾组件（自动生成面向相机的 HDR 连续三角带）
struct TrailRendererComponent {
    float width = 0.35f;
    float lifetime = 0.35f;
    float minVertexDistance = 0.08f;
    std::string texturePath;
    bool additive = true;
    bool emitting = true;
    Vec4 startColor{0.4f, 0.85f, 1.0f, 0.95f};
    Vec4 endColor{0.1f, 0.45f, 1.0f, 0.0f};
};

} // namespace vipterra
