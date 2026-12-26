/**
 * @file CameraSystem.cpp
 * @brief 多视角弹簧臂相机控制与自适应防穿墙收缩实现
 */

#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <algorithm>
#include <cmath>

namespace vipterra {
namespace {

inline float NextCamShakeRand(std::uint32_t& s) noexcept {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return (static_cast<float>(s & 0x00FFFFFFu) / static_cast<float>(0x01000000u)) * 2.0f - 1.0f;
}

} // namespace

void CameraSystem::AddShakeTrauma(World& world, Entity cameraEntity, float trauma01) {
    if (auto* rig = world.GetComponent<CameraRigComponent>(cameraEntity)) {
        rig->shakeTrauma = std::clamp(rig->shakeTrauma + trauma01, 0.0f, 1.0f);
    }
}

void CameraSystem::Update(World& world, PhysicsWorld* physics, VoxelWorld* voxels, float deltaTime) {
    auto* rigPool = world.GetPool<CameraRigComponent>();
    if (!rigPool || rigPool->Size() == 0) return;

    const auto& rigEntities = rigPool->Entities();
    auto& rigData = rigPool->Data();

    for (std::size_t i = 0; i < rigEntities.size(); ++i) {
        const Entity e = rigEntities[i];
        if (!world.IsAlive(e)) continue;
        auto* tf = world.GetComponent<TransformComponent>(e);
        if (!tf) continue;
        CameraRigComponent* rig = &rigData[i];

        Entity target = rig->targetEntity;
        if (!world.IsAlive(target) && rig->targetUuid.IsValid()) {
            target = world.FindEntityByUuid(rig->targetUuid);
            rig->targetEntity = target;
        }

        Vec3 rawPivot = tf->position;
        if (world.IsAlive(target)) {
            if (const auto* tTf = world.GetComponent<TransformComponent>(target)) {
                rawPivot = tTf->GetWorldPosition() + rig->pivotOffset;
            }
        }

        if (!rig->hasSmoothedPivot || deltaTime <= 0.0f) {
            rig->smoothedPivot = rawPivot;
            rig->hasSmoothedPivot = true;
        } else {
            const float alpha = 1.0f - std::exp(-std::max(1.0f, rig->followSmoothness) * deltaTime);
            rig->smoothedPivot = glm::mix(rig->smoothedPivot, rawPivot, alpha);
        }

        // 锁敌辅助朝向
        if (world.IsAlive(rig->lockOnTarget)) {
            if (const auto* lTf = world.GetComponent<TransformComponent>(rig->lockOnTarget)) {
                const Vec3 toLock = lTf->GetWorldPosition() + Vec3(0.0f, 1.0f, 0.0f) - rig->smoothedPivot;
                const float horizLen = glm::length(Vec2(toLock.x, toLock.z));
                if (horizLen > 0.1f) {
                    const float desiredYaw = glm::degrees(std::atan2(-toLock.x, -toLock.z));
                    const float desiredPitch = glm::degrees(std::atan2(toLock.y, horizLen));
                    rig->yawDeg = desiredYaw;
                    rig->pitchDeg = std::clamp(desiredPitch, rig->minPitchDeg, rig->maxPitchDeg);
                }
            }
        }

        rig->pitchDeg = std::clamp(rig->pitchDeg, rig->minPitchDeg, rig->maxPitchDeg);
        const float yawRad = glm::radians(rig->yawDeg);
        const float pitchRad = glm::radians(rig->pitchDeg);
        const Vec3 lookDir = glm::normalize(Vec3(
            -std::sin(yawRad) * std::cos(pitchRad),
            std::sin(pitchRad),
            -std::cos(yawRad) * std::cos(pitchRad)
        ));

        Vec3 camPos = rig->smoothedPivot;
        Vec3 camForward = lookDir;

        if (rig->mode == CameraRigMode::FirstPerson) {
            rig->currentArmLength = 0.0f;
            camPos = rig->smoothedPivot;
            camForward = lookDir;
        } else {
            const float desiredArm = std::clamp(rig->armLength, rig->minArmLength, rig->maxArmLength);
            const Vec3 armDir = (rig->mode == CameraRigMode::ThirdPersonFront) ? lookDir : -lookDir;
            camForward = (rig->mode == CameraRigMode::ThirdPersonFront) ? -lookDir : lookDir;

            const bool usePhysics = (physics != nullptr) &&
                (rig->collisionMode != CameraCollisionMode::VoxelOnly);
            const bool useVoxels = (voxels != nullptr) &&
                (voxels->GetChunkCount() > 0) &&
                (rig->collisionMode == CameraCollisionMode::VoxelOnly ||
                 rig->collisionMode == CameraCollisionMode::Both ||
                 (rig->collisionMode == CameraCollisionMode::Auto && !voxels->HasPhysicsCollisionSynced()));

            // 保持瞬间防穿墙拉近，严禁给墙体收缩增加平滑延迟
            float safeArm = desiredArm;
            if (usePhysics) {
                const RaycastHit pHit = physics->SphereCast(
                    rig->smoothedPivot,
                    std::max(0.05f, rig->collisionProbeRadius),
                    armDir,
                    desiredArm,
                    rig->collisionMask,
                    target
                );
                if (pHit.hit) {
                    safeArm = std::max(0.25f, pHit.distance - rig->collisionProbeRadius);
                }
            }
            if (useVoxels) {
                const VoxelRaycastHit vHit = voxels->Raycast(rig->smoothedPivot, armDir, safeArm, false);
                if (vHit.hit) {
                    safeArm = std::max(0.25f, std::min(safeArm, vHit.distance - rig->collisionProbeRadius));
                }
            }

            rig->currentArmLength = safeArm;
            camPos = rig->smoothedPivot + armDir * safeArm;
        }

        // 震屏衰减（Trauma² 平方曲线）
        if (rig->shakeTrauma > 0.001f) {
            const float shakeMag = rig->shakeTrauma * rig->shakeTrauma * rig->shakeMaxOffset;
            camPos += Vec3(
                NextCamShakeRand(m_rngState) * shakeMag,
                NextCamShakeRand(m_rngState) * shakeMag,
                NextCamShakeRand(m_rngState) * shakeMag * 0.5f
            );
            rig->shakeTrauma = std::max(0.0f, rig->shakeTrauma - rig->shakeDecay * std::max(0.0f, deltaTime));
        }

        tf->position = camPos;
        const Vec3 fwdNorm = glm::length2(camForward) > 1e-6f ? glm::normalize(camForward) : Vec3(0.0f, 0.0f, -1.0f);
        const Vec3 upRef = (std::abs(fwdNorm.y) > 0.985f) ? Vec3(0.0f, 0.0f, 1.0f) : Vec3(0.0f, 1.0f, 0.0f);
        tf->rotation = glm::quatLookAt(fwdNorm, upRef);
        tf->dirty = true;

        if (auto* cam = world.GetComponent<CameraComponent>(e)) {
            const float fAlpha = (deltaTime > 0.0f) ? (1.0f - std::exp(-std::max(1.0f, rig->fovSmoothness) * deltaTime)) : 1.0f;
            cam->fovDegrees = glm::mix(cam->fovDegrees, rig->targetFov, fAlpha);
        }
    }
}

void CameraSystem::ShiftOrigin(World& world, const Vec3& shiftDelta) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    if (auto* pool = world.GetPool<CameraRigComponent>()) {
        for (auto& rig : pool->Data()) {
            if (rig.hasSmoothedPivot) {
                rig.smoothedPivot -= shiftDelta;
            }
        }
    }
}

} // namespace vipterra
