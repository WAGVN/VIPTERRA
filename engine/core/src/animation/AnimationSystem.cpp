/**
 * @file AnimationSystem.cpp
 * @brief 骨骼蒙皮动画评估、交叉淡入融合、上下半身分层叠加与骨骼挂点同步实现
 */

#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/ecs/TransformSystem.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace vipterra {

namespace {

struct PoseTrs {
    Vec3 position{0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 scale{1.0f};
};

float WrapOrClampTime(float time, float duration, bool loop) {
    if (duration <= 1e-5f) return 0.0f;
    if (loop) {
        float t = std::fmod(time, duration);
        if (t < 0.0f) t += duration;
        return t;
    }
    return std::clamp(time, 0.0f, duration);
}

int FindKeyframeInterval(const std::vector<float>& times, float t) {
    const int n = static_cast<int>(times.size());
    if (n <= 1 || t <= times.front()) return 0;
    if (t >= times.back()) return n - 1;
    auto it = std::upper_bound(times.begin(), times.end(), t);
    int idx = static_cast<int>(it - times.begin()) - 1;
    return std::clamp(idx, 0, n - 2);
}

Vec3 SampleVec3Channel(const AnimChannel& ch, float t) {
    const int n = static_cast<int>(ch.times.size());
    if (n == 0 || ch.values.empty()) return Vec3(0.0f);
    if (n == 1 || t <= ch.times.front()) {
        const std::size_t off = (ch.interpolation == AnimInterpolation::CubicSpline) ? 3 : 0;
        if (off + 2 < ch.values.size()) return Vec3(ch.values[off], ch.values[off + 1], ch.values[off + 2]);
        return Vec3(ch.values[0], ch.values[1], ch.values[2]);
    }
    if (t >= ch.times.back()) {
        const std::size_t stride = (ch.interpolation == AnimInterpolation::CubicSpline) ? 9 : 3;
        const std::size_t off = static_cast<std::size_t>(n - 1) * stride + ((ch.interpolation == AnimInterpolation::CubicSpline) ? 3 : 0);
        if (off + 2 < ch.values.size()) return Vec3(ch.values[off], ch.values[off + 1], ch.values[off + 2]);
    }

    const int i0 = FindKeyframeInterval(ch.times, t);
    const int i1 = std::min(i0 + 1, n - 1);
    const float dt = ch.times[i1] - ch.times[i0];
    const float alpha = (dt > 1e-6f) ? std::clamp((t - ch.times[i0]) / dt, 0.0f, 1.0f) : 0.0f;

    if (ch.interpolation == AnimInterpolation::Step) {
        const std::size_t o = static_cast<std::size_t>(i0) * 3;
        return Vec3(ch.values[o], ch.values[o + 1], ch.values[o + 2]);
    }
    if (ch.interpolation == AnimInterpolation::CubicSpline && ch.values.size() >= static_cast<std::size_t>(n) * 9) {
        const float t2 = alpha * alpha;
        const float t3 = t2 * alpha;
        const float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
        const float h10 = t3 - 2.0f * t2 + alpha;
        const float h01 = -2.0f * t3 + 3.0f * t2;
        const float h11 = t3 - t2;

        const float* p0 = &ch.values[static_cast<std::size_t>(i0) * 9];
        const float* p1 = &ch.values[static_cast<std::size_t>(i1) * 9];
        const Vec3 v0(p0[3], p0[4], p0[5]);
        const Vec3 b0(p0[6], p0[7], p0[8]);
        const Vec3 a1(p1[0], p1[1], p1[2]);
        const Vec3 v1(p1[3], p1[4], p1[5]);
        return h00 * v0 + h10 * dt * b0 + h01 * v1 + h11 * dt * a1;
    }

    const std::size_t o0 = static_cast<std::size_t>(i0) * 3;
    const std::size_t o1 = static_cast<std::size_t>(i1) * 3;
    const Vec3 a(ch.values[o0], ch.values[o0 + 1], ch.values[o0 + 2]);
    const Vec3 b(ch.values[o1], ch.values[o1 + 1], ch.values[o1 + 2]);
    return glm::mix(a, b, alpha);
}

Quat SampleQuatChannel(const AnimChannel& ch, float t) {
    const int n = static_cast<int>(ch.times.size());
    if (n == 0 || ch.values.size() < 4) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
    auto readQuat = [&](std::size_t off) {
        return glm::normalize(Quat(ch.values[off + 3], ch.values[off + 0], ch.values[off + 1], ch.values[off + 2]));
    };

    if (n == 1 || t <= ch.times.front()) {
        return readQuat((ch.interpolation == AnimInterpolation::CubicSpline) ? 4 : 0);
    }
    if (t >= ch.times.back()) {
        const std::size_t stride = (ch.interpolation == AnimInterpolation::CubicSpline) ? 12 : 4;
        const std::size_t off = static_cast<std::size_t>(n - 1) * stride + ((ch.interpolation == AnimInterpolation::CubicSpline) ? 4 : 0);
        if (off + 3 < ch.values.size()) return readQuat(off);
    }

    const int i0 = FindKeyframeInterval(ch.times, t);
    const int i1 = std::min(i0 + 1, n - 1);
    const float dt = ch.times[i1] - ch.times[i0];
    const float alpha = (dt > 1e-6f) ? std::clamp((t - ch.times[i0]) / dt, 0.0f, 1.0f) : 0.0f;

    if (ch.interpolation == AnimInterpolation::Step) {
        return readQuat(static_cast<std::size_t>(i0) * 4);
    }
    if (ch.interpolation == AnimInterpolation::CubicSpline && ch.values.size() >= static_cast<std::size_t>(n) * 12) {
        const float t2 = alpha * alpha;
        const float t3 = t2 * alpha;
        const float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
        const float h10 = t3 - 2.0f * t2 + alpha;
        const float h01 = -2.0f * t3 + 3.0f * t2;
        const float h11 = t3 - t2;

        const float* p0 = &ch.values[static_cast<std::size_t>(i0) * 12];
        const float* p1 = &ch.values[static_cast<std::size_t>(i1) * 12];
        const Vec4 v0(p0[4], p0[5], p0[6], p0[7]);
        const Vec4 b0(p0[8], p0[9], p0[10], p0[11]);
        const Vec4 a1(p1[0], p1[1], p1[2], p1[3]);
        const Vec4 v1(p1[4], p1[5], p1[6], p1[7]);
        const Vec4 r = h00 * v0 + h10 * dt * b0 + h01 * v1 + h11 * dt * a1;
        const float l2 = glm::dot(r, r);
        if (l2 > 1e-8f) {
            const Vec4 rn = r / std::sqrt(l2);
            return glm::normalize(Quat(rn.w, rn.x, rn.y, rn.z));
        }
    }

    const Quat q0 = readQuat(static_cast<std::size_t>(i0) * 4);
    const Quat q1 = readQuat(static_cast<std::size_t>(i1) * 4);
    return glm::slerp(q0, q1, alpha);
}

const AnimationClip* FindClip(const GltfAsset& asset, const std::string& name) {
    if (asset.animations.empty()) return nullptr;
    if (name.empty()) return &asset.animations.front();
    for (const auto& c : asset.animations) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

void EvaluateClipPose(
    const Skeleton& skel,
    const AnimationClip& clip,
    float time,
    std::vector<PoseTrs>& outPose,
    std::vector<float>* outMorphWeights = nullptr
) {
    for (const auto& ch : clip.channels) {
        if (ch.property == AnimTargetProperty::Weights) {
            if (outMorphWeights && !ch.times.empty() && !ch.values.empty()) {
                const std::size_t nKeys = ch.times.size();
                const std::size_t comps = ch.values.size() / std::max<std::size_t>(1, nKeys);
                if (comps > 0) {
                    const int i0 = FindKeyframeInterval(ch.times, time);
                    const int i1 = std::min(i0 + 1, static_cast<int>(nKeys) - 1);
                    const float dt = ch.times[i1] - ch.times[i0];
                    const float alpha = (dt > 1e-6f && ch.interpolation != AnimInterpolation::Step)
                        ? std::clamp((time - ch.times[i0]) / dt, 0.0f, 1.0f) : 0.0f;
                    outMorphWeights->resize(comps, 0.0f);
                    for (std::size_t k = 0; k < comps; ++k) {
                        const float v0 = ch.values[static_cast<std::size_t>(i0) * comps + k];
                        const float v1 = ch.values[static_cast<std::size_t>(i1) * comps + k];
                        (*outMorphWeights)[k] = v0 + (v1 - v0) * alpha;
                    }
                }
            }
            continue;
        }
        if (ch.boneIndex < 0 || ch.boneIndex >= static_cast<int>(skel.bones.size())) continue;
        PoseTrs& p = outPose[ch.boneIndex];
        switch (ch.property) {
            case AnimTargetProperty::Translation: p.position = SampleVec3Channel(ch, time); break;
            case AnimTargetProperty::Rotation:    p.rotation = SampleQuatChannel(ch, time); break;
            case AnimTargetProperty::Scale:       p.scale    = SampleVec3Channel(ch, time); break;
            default: break;
        }
    }
}

void BuildSubtreeMask(const Skeleton& skel, int rootBoneIdx, std::vector<bool>& outMask) {
    outMask.assign(skel.bones.size(), false);
    if (rootBoneIdx < 0 || rootBoneIdx >= static_cast<int>(skel.bones.size())) return;
    outMask[rootBoneIdx] = true;
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t i = 0; i < skel.bones.size(); ++i) {
            const int p = skel.bones[i].parentIndex;
            if (!outMask[i] && p >= 0 && p < static_cast<int>(skel.bones.size()) && outMask[p]) {
                outMask[i] = true;
                changed = true;
            }
        }
    }
}

} // namespace

void AnimationSystem::Update(World& world, AssetManager& assets, float deltaTime) {
    // 1. 评估每个挂载了 AnimatorComponent 的实体姿势并计算蒙皮矩阵
    for (Entity e : world.View<AnimatorComponent>()) {
        auto* anim = world.GetComponent<AnimatorComponent>(e);
        if (!anim || anim->assetPath.empty()) continue;

        const auto gltf = assets.LoadGltf(anim->assetPath);
        if (!gltf || gltf->skeletons.empty()) continue;
        const int skelIdx = std::clamp(anim->skeletonIndex, 0, static_cast<int>(gltf->skeletons.size()) - 1);
        const Skeleton& skel = gltf->skeletons[skelIdx];
        if (skel.bones.empty()) continue;

        const std::size_t boneCount = std::min<std::size_t>(skel.bones.size(), kMaxBones);
        std::vector<PoseTrs> pose(skel.bones.size());
        for (std::size_t i = 0; i < skel.bones.size(); ++i) {
            pose[i] = { skel.bones[i].bindPosition, skel.bones[i].bindRotation, skel.bones[i].bindScale };
        }

        // 顿帧（Hitstop）倒计时：冻结动画推进以强化重击命中手感
        anim->firedEvents.clear();
        float effectiveDt = deltaTime;
        if (anim->hitstopTimer > 0.0f) {
            anim->hitstopTimer = std::max(0.0f, anim->hitstopTimer - deltaTime);
            effectiveDt = 0.0f;
        }

        const AnimationClip* baseClip = FindClip(*gltf, anim->currentClip);
        const float prevTime = anim->currentTime;
        if (baseClip && anim->playing && effectiveDt > 0.0f) {
            anim->currentTime = WrapOrClampTime(anim->currentTime + effectiveDt * anim->playbackSpeed,
                                                baseClip->duration, anim->loop);
        }
        if (baseClip) {
            EvaluateClipPose(skel, *baseClip, anim->currentTime, pose, &anim->morphWeights);
            // 检测本帧跨过的动画通知事件（来自剪辑自带或组件外挂事件列表）
            if (effectiveDt > 0.0f && anim->playing) {
                auto checkEvents = [&](const std::vector<AnimNotifyEvent>& evList) {
                    for (const auto& ev : evList) {
                        const bool crossedForward = (anim->currentTime >= prevTime)
                            ? (ev.timeSec > prevTime && ev.timeSec <= anim->currentTime)
                            : (ev.timeSec > prevTime || ev.timeSec <= anim->currentTime);
                        if (crossedForward) {
                            anim->firedEvents.push_back(ev.name);
                        }
                    }
                };
                checkEvents(baseClip->events);
                checkEvents(anim->events);
            }
        }

        // 交叉淡入混合目标剪辑
        if (!anim->nextClip.empty()) {
            const AnimationClip* nextClip = FindClip(*gltf, anim->nextClip);
            if (nextClip) {
                anim->transitionElapsed += effectiveDt;
                anim->nextTime = WrapOrClampTime(anim->nextTime + effectiveDt * anim->playbackSpeed,
                                                 nextClip->duration, anim->nextLoop);
                const float blendW = (anim->transitionDuration > 1e-5f)
                    ? std::clamp(anim->transitionElapsed / anim->transitionDuration, 0.0f, 1.0f)
                    : 1.0f;
                std::vector<PoseTrs> nextPose = pose;
                for (std::size_t i = 0; i < skel.bones.size(); ++i) {
                    nextPose[i] = { skel.bones[i].bindPosition, skel.bones[i].bindRotation, skel.bones[i].bindScale };
                }
                EvaluateClipPose(skel, *nextClip, anim->nextTime, nextPose, nullptr);
                for (std::size_t i = 0; i < boneCount; ++i) {
                    pose[i].position = glm::mix(pose[i].position, nextPose[i].position, blendW);
                    pose[i].rotation = glm::slerp(pose[i].rotation, nextPose[i].rotation, blendW);
                    pose[i].scale    = glm::mix(pose[i].scale, nextPose[i].scale, blendW);
                }
                if (blendW >= 1.0f) {
                    anim->currentClip = anim->nextClip;
                    anim->currentTime = anim->nextTime;
                    anim->loop = anim->nextLoop;
                    anim->nextClip.clear();
                    anim->transitionDuration = 0.0f;
                    anim->transitionElapsed = 0.0f;
                }
            } else {
                anim->nextClip.clear();
            }
        }

        // 上半身独立混合层（如奔跑同时换弹/举枪）
        if (!anim->upperBodyClip.empty() && anim->upperBodyWeight > 0.001f) {
            const AnimationClip* upperClip = FindClip(*gltf, anim->upperBodyClip);
            if (upperClip) {
                if (anim->playing && effectiveDt > 0.0f) {
                    anim->upperBodyTime = WrapOrClampTime(anim->upperBodyTime + effectiveDt * anim->playbackSpeed,
                                                          upperClip->duration, anim->upperBodyLoop);
                }
                const int rootBone = anim->upperBodyRootBone.empty()
                    ? 0
                    : skel.FindBoneIndex(anim->upperBodyRootBone);
                if (rootBone >= 0) {
                    std::vector<bool> mask;
                    BuildSubtreeMask(skel, rootBone, mask);
                    std::vector<PoseTrs> upperPose(skel.bones.size());
                    for (std::size_t i = 0; i < skel.bones.size(); ++i) {
                        upperPose[i] = { skel.bones[i].bindPosition, skel.bones[i].bindRotation, skel.bones[i].bindScale };
                    }
                    EvaluateClipPose(skel, *upperClip, anim->upperBodyTime, upperPose, nullptr);
                    const float w = std::clamp(anim->upperBodyWeight, 0.0f, 1.0f);
                    for (std::size_t i = 0; i < boneCount; ++i) {
                        if (!mask[i]) continue;
                        pose[i].position = glm::mix(pose[i].position, upperPose[i].position, w);
                        pose[i].rotation = glm::slerp(pose[i].rotation, upperPose[i].rotation, w);
                        pose[i].scale    = glm::mix(pose[i].scale, upperPose[i].scale, w);
                    }
                }
            }
        }

        // 由局部 TRS 递推全部骨骼模型空间矩阵与 GPU 蒙皮矩阵
        anim->boneNames.resize(skel.bones.size());
        for (std::size_t i = 0; i < skel.bones.size(); ++i) {
            anim->boneNames[i] = skel.bones[i].name;
        }
        anim->boneModelMatrices.assign(skel.bones.size(), Mat4(1.0f));
        anim->boneMatrices.assign(boneCount, Mat4(1.0f));
        std::vector<bool> computed(skel.bones.size(), false);
        auto computeBone = [&](auto& self, std::size_t idx) -> const Mat4& {
            if (computed[idx]) return anim->boneModelMatrices[idx];
            const Mat4 localM = glm::translate(Mat4(1.0f), pose[idx].position)
                              * glm::toMat4(glm::normalize(pose[idx].rotation))
                              * glm::scale(Mat4(1.0f), pose[idx].scale);
            const int p = skel.bones[idx].parentIndex;
            anim->boneModelMatrices[idx] = (p >= 0 && p < static_cast<int>(skel.bones.size()))
                ? (self(self, static_cast<std::size_t>(p)) * localM)
                : localM;
            computed[idx] = true;
            return anim->boneModelMatrices[idx];
        };

        for (std::size_t i = 0; i < skel.bones.size(); ++i) {
            computeBone(computeBone, i);
        }

        // 头部 / 瞄准注视 IK（Look-At 限制最大偏转角并同步影响后代骨骼）
        if (anim->lookAtEnabled && anim->lookAtWeight > 0.001f) {
            const int lookIdx = skel.FindBoneIndex(anim->lookAtBoneName);
            if (lookIdx >= 0 && static_cast<std::size_t>(lookIdx) < skel.bones.size()) {
                const Mat4 entityWorld = TransformSystem::ComputeWorldMatrix(world, e);
                const Mat4 boneWorld = entityWorld * anim->boneModelMatrices[static_cast<std::size_t>(lookIdx)];
                const Vec3 bonePos(boneWorld[3]);
                const Vec3 toTarget = anim->lookAtWorldTarget - bonePos;
                if (glm::length2(toTarget) > 1e-6f && std::fabs(glm::determinant(Mat3(entityWorld))) > 1e-6f) {
                    const Vec3 rawFwd = Mat3(boneWorld) * Vec3(0.0f, 0.0f, 1.0f);
                    if (glm::length2(rawFwd) > 1e-6f) {
                        const Vec3 curFwd = glm::normalize(rawFwd);
                        const Vec3 desFwd = glm::normalize(toTarget);
                        const float cosA = std::clamp(glm::dot(curFwd, desFwd), -1.0f, 1.0f);
                        const float angle = std::acos(cosA);
                        const float maxRad = glm::radians(std::clamp(anim->lookAtMaxAngleDeg, 1.0f, 175.0f));
                        if (angle > 1e-4f) {
                            const float clampedAngle = std::min(angle, maxRad) * std::clamp(anim->lookAtWeight, 0.0f, 1.0f);
                            const Vec3 worldAxis = glm::cross(curFwd, desFwd);
                            if (glm::length2(worldAxis) > 1e-8f) {
                                const Mat3 invEntity = glm::inverse(Mat3(entityWorld));
                                const Vec3 rawModelAxis = invEntity * worldAxis;
                                const Mat4 oldModel = anim->boneModelMatrices[static_cast<std::size_t>(lookIdx)];
                                if (glm::length2(rawModelAxis) > 1e-8f && std::fabs(glm::determinant(Mat3(oldModel))) > 1e-6f) {
                                    const Vec3 modelAxis = glm::normalize(rawModelAxis);
                                    const Mat4 rotDelta = glm::toMat4(glm::angleAxis(clampedAngle, modelAxis));
                                    const Vec3 modelPos(oldModel[3]);
                                    const Mat4 newModel = glm::translate(Mat4(1.0f), modelPos)
                                                        * rotDelta
                                                        * glm::translate(Mat4(1.0f), -modelPos)
                                                        * oldModel;
                                    const Mat4 deltaFromOld = newModel * glm::inverse(oldModel);
                                    std::vector<bool> mask;
                                    BuildSubtreeMask(skel, lookIdx, mask);
                                    for (std::size_t bi = 0; bi < skel.bones.size(); ++bi) {
                                        if (mask[bi]) {
                                            anim->boneModelMatrices[bi] = deltaFromOld * anim->boneModelMatrices[bi];
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        for (std::size_t i = 0; i < boneCount; ++i) {
            anim->boneMatrices[i] = anim->boneModelMatrices[i] * skel.bones[i].inverseBindMatrix;
        }
    }

    TransformSystem::UpdateAll(world);

    // 2. 更新全部骨骼挂点（BoneAttachmentComponent -> 世界位姿对齐骨骼）
    for (Entity e : world.View<TransformComponent, BoneAttachmentComponent>()) {
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* att = world.GetComponent<BoneAttachmentComponent>(e);
        if (!tf || !att || att->boneName.empty()) continue;

        Entity target = att->targetEntity;
        if (!world.IsAlive(target) && att->targetUuid.IsValid()) {
            target = world.FindEntityByUuid(att->targetUuid);
            att->targetEntity = target;
        }
        if (!world.IsAlive(target)) {
            target = world.GetParent(e);
        }
        if (!world.IsAlive(target)) continue;

        Mat4 boneWorld{1.0f};
        if (!GetBoneWorldMatrix(world, target, att->boneName, boneWorld)) continue;

        const Mat4 localOffset = glm::translate(Mat4(1.0f), att->localPosition)
                               * glm::toMat4(glm::quat(glm::radians(att->localEulerDeg)))
                               * glm::scale(Mat4(1.0f), att->localScale);
        const Mat4 desiredWorld = boneWorld * localOffset;

        Mat4 localToSet = desiredWorld;
        const Entity parent = world.GetParent(e);
        if (world.IsAlive(parent)) {
            if (const auto* ptf = world.GetComponent<TransformComponent>(parent)) {
                if (std::fabs(glm::determinant(Mat3(ptf->worldMatrix))) > 1e-6f) {
                    localToSet = glm::inverse(ptf->worldMatrix) * desiredWorld;
                }
            }
        }
        Vec3 p, s;
        Quat r;
        if (TransformSystem::DecomposeMatrix(localToSet, p, r, s)) {
            tf->position = p;
            tf->rotation = r;
            tf->scale = s;
            tf->dirty = true;
        }
    }

    TransformSystem::UpdateAll(world);
}

bool AnimationSystem::GetBoneWorldMatrix(
    const World& world,
    Entity animatorEntity,
    const std::string& boneName,
    Mat4& outWorldMatrix
) {
    if (!world.IsAlive(animatorEntity)) return false;
    const auto* anim = world.GetComponent<AnimatorComponent>(animatorEntity);
    const auto* tf = world.GetComponent<TransformComponent>(animatorEntity);
    if (!anim || !tf || anim->boneModelMatrices.empty()) return false;

    for (std::size_t i = 0; i < anim->boneNames.size() && i < anim->boneModelMatrices.size(); ++i) {
        if (anim->boneNames[i] == boneName) {
            outWorldMatrix = tf->worldMatrix * anim->boneModelMatrices[i];
            return true;
        }
    }
    return false;
}

} // namespace vipterra
