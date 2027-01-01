/**
 * @file CameraSystem.cpp
 * @brief 多视角弹簧臂相机控制与自适应防穿墙收缩实现
 */

#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/ecs/Components.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <glm/gtc/constants.hpp>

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

        Vec3 rawPivot = tf->dirty
            ? Vec3(TransformSystem::ComputeWorldMatrix(world, e)[3])
            : tf->GetWorldPosition();
        if (world.IsAlive(target)) {
            if (const auto* tTf = world.GetComponent<TransformComponent>(target)) {
                const Vec3 targetWorldPos = tTf->dirty
                    ? Vec3(TransformSystem::ComputeWorldMatrix(world, target)[3])
                    : tTf->GetWorldPosition();
                rawPivot = targetWorldPos + rig->pivotOffset;
            }
        }

        if (!rig->hasSmoothedPivot || deltaTime <= 0.0f) {
            rig->smoothedPivot = rawPivot;
            rig->hasSmoothedPivot = true;
        } else {
            const float alpha = 1.0f - std::exp(-std::max(1.0f, rig->followSmoothness) * deltaTime);
            rig->smoothedPivot = glm::mix(rig->smoothedPivot, rawPivot, alpha);
        }

        const float minPitch = std::min(rig->minPitchDeg, rig->maxPitchDeg);
        const float maxPitch = std::max(rig->minPitchDeg, rig->maxPitchDeg);

        // 锁敌辅助朝向
        if (world.IsAlive(rig->lockOnTarget)) {
            if (const auto* lTf = world.GetComponent<TransformComponent>(rig->lockOnTarget)) {
                const Vec3 lockWorldPos = lTf->dirty
                    ? Vec3(TransformSystem::ComputeWorldMatrix(world, rig->lockOnTarget)[3])
                    : lTf->GetWorldPosition();
                const Vec3 toLock = lockWorldPos + Vec3(0.0f, 1.0f, 0.0f) - rig->smoothedPivot;
                const float horizLen = glm::length(Vec2(toLock.x, toLock.z));
                if (horizLen > 0.1f) {
                    const float desiredYaw = glm::degrees(std::atan2(-toLock.x, -toLock.z));
                    const float desiredPitch = glm::degrees(std::atan2(toLock.y, horizLen));
                    rig->yawDeg = desiredYaw;
                    rig->pitchDeg = std::clamp(desiredPitch, minPitch, maxPitch);
                }
            }
        }

        rig->pitchDeg = std::clamp(rig->pitchDeg, minPitch, maxPitch);
        const float yawRad = glm::radians(rig->yawDeg);
        const float pitchRad = glm::radians(rig->pitchDeg);
        const Vec3 lookDir = glm::normalize(Vec3(
            -std::sin(yawRad) * std::cos(pitchRad),
            std::sin(pitchRad),
            -std::cos(yawRad) * std::cos(pitchRad)
        ));

        Vec3 camPos = rig->smoothedPivot;
        float camYawRad = yawRad;
        float camPitchRad = pitchRad;

        if (rig->mode == CameraRigMode::FirstPerson) {
            rig->currentArmLength = 0.0f;
            camPos = rig->smoothedPivot;
        } else {
            const float minArm = std::max(0.0f, std::min(rig->minArmLength, rig->maxArmLength));
            const float maxArm = std::max(minArm, rig->maxArmLength);
            const float desiredArm = std::clamp(rig->armLength, minArm, maxArm);
            const Vec3 armDir = (rig->mode == CameraRigMode::ThirdPersonFront) ? lookDir : -lookDir;
            if (rig->mode == CameraRigMode::ThirdPersonFront) {
                camYawRad = yawRad + glm::pi<float>();
                camPitchRad = -pitchRad;
            }

            const bool usePhysics = (physics != nullptr) &&
                (rig->collisionMode != CameraCollisionMode::VoxelOnly);
            const bool useVoxels = (voxels != nullptr) &&
                (voxels->GetChunkCount() > 0) &&
                (rig->collisionMode == CameraCollisionMode::VoxelOnly ||
                 rig->collisionMode == CameraCollisionMode::Both ||
                 (rig->collisionMode == CameraCollisionMode::Auto && !voxels->HasPhysicsCollisionSynced()));

            // 保持瞬间防穿墙拉近：SphereCast 的 pHit.distance 已为球心安全距离，不可重复扣减探球半径或强制 0.25m 下限
            float safeArm = desiredArm;
            const float probeR = std::max(0.05f, rig->collisionProbeRadius);
            if (usePhysics) {
                const RaycastHit pHit = physics->SphereCast(
                    rig->smoothedPivot,
                    probeR,
                    armDir,
                    desiredArm,
                    rig->collisionMask,
                    target
                );
                if (pHit.hit) {
                    safeArm = std::clamp(pHit.distance, 0.0f, desiredArm);
                }
            }
            if (useVoxels) {
                const VoxelRaycastHit vHit = voxels->Raycast(rig->smoothedPivot, armDir, safeArm, false);
                if (vHit.hit) {
                    const float voxelSafe = std::max(0.0f, vHit.distance - probeR);
                    safeArm = std::min(safeArm, voxelSafe);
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

        // 连续欧拉四元数构造视角朝向，避免俯仰角接近 ±90° 时 quatLookAt 发生滚转跳变
        const Quat worldRot = glm::normalize(
            glm::angleAxis(camYawRad, Vec3(0.0f, 1.0f, 0.0f)) *
            glm::angleAxis(camPitchRad, Vec3(1.0f, 0.0f, 0.0f))
        );
        const Entity parent = world.GetParent(e);
        if (parent.IsNull()) {
            tf->position = camPos;
            tf->rotation = worldRot;
        } else {
            const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
            const Mat4 invParent = glm::inverse(parentWorld);
            tf->position = Vec3(invParent * Vec4(camPos, 1.0f));
            Vec3 pPos{0.0f}, pScale{1.0f};
            Quat pRot{1.0f, 0.0f, 0.0f, 0.0f};
            TransformSystem::DecomposeMatrix(parentWorld, pPos, pRot, pScale);
            tf->rotation = glm::normalize(glm::inverse(pRot) * worldRot);
        }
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
