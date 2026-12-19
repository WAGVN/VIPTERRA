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

#include "vipterra/core/Types.h"
#include "vipterra/core/Uuid.h"
#include "vipterra/ecs/Entity.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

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
    Box     = 0,
    Sphere  = 1,
    Capsule = 2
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

    // 5 张标准 PBR 贴图路径（支持磁盘路径或 glTF 内嵌缓存键）
    std::string baseColorTexture;
    std::string normalTexture;
    std::string metallicRoughnessTexture;
    std::string occlusionTexture;
    std::string emissiveTexture;
};

// ============================================================================
// 12 大核心组件
// ============================================================================

/// 1. 实体标识与元数据组件
struct TagComponent {
    std::string name = "Entity";
    std::string tag = "Default";
    Uuid uuid = Uuid::Generate();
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

    Mat4 GetLocalMatrix() const {
        return glm::translate(Mat4(1.0f), position)
             * glm::toMat4(glm::normalize(rotation))
             * glm::scale(Mat4(1.0f), scale);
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

/// 7. 环境与 IBL 照明组件（默认接入 Poly Haven HDRI 素材）
struct EnvironmentComponent {
    std::string hdriPath = "assets/hdri/studio_small_08_1k.hdr";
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
    Vec3 centerOffset{0.0f};
    bool isTrigger = false;
};

/// 10. 3D 空间音频源组件（由 miniaudio 驱动）
struct AudioSourceComponent {
    std::string clipPath;
    float volume = 1.0f;
    float pitch = 1.0f;
    float minDistance = 1.0f;
    float maxDistance = 50.0f;
    bool loop = false;
    bool spatial3D = true;
    bool playOnStart = false;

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

} // namespace vipterra
