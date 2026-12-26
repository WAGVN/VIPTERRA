#pragma once
/**
 * @file CameraSystem.h
 * @brief 通用多视角弹簧臂相机控制器（第一人称 / 第三人称 / 自由轨道 / 自适应防穿墙 / 锁敌 / 震屏）
 */

#include "vipterra/core/Types.h"
#include "vipterra/core/Uuid.h"
#include "vipterra/ecs/World.h"

#include <cstdint>

namespace vipterra {

class PhysicsWorld;
class VoxelWorld;

enum class CameraRigMode : std::uint8_t {
    FirstPerson      = 0,
    ThirdPersonBack  = 1,
    ThirdPersonFront = 2,
    FreeOrbit        = 3
};

/// 弹簧臂防穿墙射线检测模式
enum class CameraCollisionMode : std::uint8_t {
    Auto        = 0, // 自动：当体素世界为空或已同步至物理引擎时跳过冗余体素射线
    PhysicsOnly = 1,
    VoxelOnly   = 2,
    Both        = 3
};

struct CameraRigComponent {
    CameraRigMode mode = CameraRigMode::ThirdPersonBack;
    CameraCollisionMode collisionMode = CameraCollisionMode::Auto;
    Entity targetEntity = Entity::Null();
    Uuid targetUuid;
    Vec3 pivotOffset{0.0f, 1.55f, 0.0f};
    float armLength = 4.2f;
    float minArmLength = 0.6f;
    float maxArmLength = 12.0f;
    float yawDeg = 0.0f;
    float pitchDeg = -15.0f;
    float minPitchDeg = -85.0f;
    float maxPitchDeg = 85.0f;
    float followSmoothness = 16.0f;
    float collisionProbeRadius = 0.22f;
    std::uint16_t collisionMask = 0xFFFF;

    Entity lockOnTarget = Entity::Null();
    float baseFov = 60.0f;
    float targetFov = 60.0f;
    float fovSmoothness = 10.0f;

    float shakeTrauma = 0.0f;
    float shakeDecay = 2.2f;
    float shakeMaxOffset = 0.35f;

    // 运行期平滑状态
    Vec3 smoothedPivot{0.0f};
    bool hasSmoothedPivot = false;
    float currentArmLength = 4.2f;
};

class CameraSystem {
public:
    /// 每帧更新全部 CameraRigComponent，完成目标追踪、瞬间防穿墙收缩、FOV 过渡与震屏衰减
    void Update(World& world, PhysicsWorld* physics, VoxelWorld* voxels, float deltaTime);

    static void AddShakeTrauma(World& world, Entity cameraEntity, float trauma01);
    static void ShiftOrigin(World& world, const Vec3& shiftDelta);

private:
    std::uint32_t m_rngState = 0xCAFEBABEu;
};

} // namespace vipterra
