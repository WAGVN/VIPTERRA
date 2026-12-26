/**
 * @file AnimationSystem.cpp
 * @brief 骨骼蒙皮动画评估、拓扑递推、子树掩码融合与骨骼挂点同步实现
 */

#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/ecs/TransformSystem.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

namespace {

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

inline Mat4 ComposeLocalMatrixFast(const PoseTrs& p) noexcept {
    const Mat3 rot = glm::toMat3(glm::normalize(p.rotation));
    Mat4 m(1.0f);
    m[0] = Vec4(rot[0] * p.scale.x, 0.0f);
    m[1] = Vec4(rot[1] * p.scale.y, 0.0f);
    m[2] = Vec4(rot[2] * p.scale.z, 0.0f);
    m[3] = Vec4(p.position, 1.0f);
    return m;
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

void CopyBindPose(const Skeleton& skel, std::vector<PoseTrs>& dst) {
    if (skel.bindPose.size() == skel.bones.size()) {
        dst = skel.bindPose;
        return;
    }
    dst.resize(skel.bones.size());
    for (std::size_t i = 0; i < skel.bones.size(); ++i) {
        dst[i] = PoseTrs{skel.bones[i].bindPosition, skel.bones[i].bindRotation, skel.bones[i].bindScale};
    }
}

const AnimationClip* ResolveCachedClip(
    const GltfAsset& asset,
    const std::string& clipName,
    std::string& cachedName,
    int& cachedIdx
) {
    if (asset.animations.empty()) return nullptr;
    if (cachedName != clipName || cachedIdx < 0 || static_cast<std::size_t>(cachedIdx) >= asset.animations.size()) {
        cachedIdx = asset.FindClipIndex(clipName);
        cachedName = clipName;
    }
    return (cachedIdx >= 0 && static_cast<std::size_t>(cachedIdx) < asset.animations.size())
        ? &asset.animations[static_cast<std::size_t>(cachedIdx)]
        : nullptr;
}

} // namespace

void AnimationSystem::Update(World& world, AssetManager& assets, float deltaTime) {
    auto* animPool = world.GetPool<AnimatorComponent>();
    auto* attachPool = world.GetPool<BoneAttachmentComponent>();
    const bool hasAnim = (animPool && animPool->Size() > 0);
    const bool hasAttach = (attachPool && attachPool->Size() > 0);
    if (!hasAnim && !hasAttach) return;

    // 若场景存在主相机，启用远距离分帧矩阵 LOD（仍保证首帧及全部计时器/事件全速推进）
    bool hasCamera = false;
    Vec3 camPos(0.0f);
    const Entity camEnt = world.GetPrimaryCamera();
    if (world.IsAlive(camEnt)) {
        if (const auto* camTf = world.GetComponent<TransformComponent>(camEnt)) {
            camPos = camTf->GetWorldPosition();
            hasCamera = true;
        }
    }

    const std::uint64_t curAssetGen = assets.GetGeneration();

    // 1. 评估全部 AnimatorComponent 姿势与蒙皮矩阵
    if (hasAnim) {
        const auto& animEntities = animPool->Entities();
        auto& animData = animPool->Data();

        for (std::size_t ai = 0; ai < animEntities.size(); ++ai) {
            const Entity e = animEntities[ai];
            if (!world.IsAlive(e)) continue;
            AnimatorComponent* anim = &animData[ai];
            if (anim->assetPath.empty()) continue;

            auto& rc = anim->runtimeCache;
            if (!rc.asset ||
                rc.assetMgrPtr != &assets ||
                rc.assetGen != curAssetGen ||
                rc.cachedAssetPath != anim->assetPath) {
                rc.asset = assets.LoadGltf(anim->assetPath);
                rc.assetMgrPtr = &assets;
                rc.assetGen = curAssetGen;
                rc.cachedAssetPath = anim->assetPath;
                rc.cachedSkeletonIndex = -1;
                rc.cachedCurrentClip.clear(); rc.cachedCurrentClipIdx = -1;
                rc.cachedNextClip.clear();    rc.cachedNextClipIdx = -1;
                rc.cachedUpperClip.clear();   rc.cachedUpperClipIdx = -1;
                rc.cachedUpperRootBone.clear(); rc.cachedUpperRootBoneIdx = -1;
                rc.cachedLookAtBone.clear();  rc.cachedLookAtBoneIdx = -1;
                rc.evaluatedOnce = false;
            }
            const GltfAsset* gltf = rc.asset.get();
            if (!gltf || gltf->skeletons.empty()) continue;

            const int skelIdx = std::clamp(anim->skeletonIndex, 0, static_cast<int>(gltf->skeletons.size()) - 1);
            const Skeleton& skel = gltf->skeletons[static_cast<std::size_t>(skelIdx)];
            if (skel.bones.empty()) continue;
            if (rc.cachedSkeletonIndex != skelIdx) {
                rc.cachedSkeletonIndex = skelIdx;
                rc.cachedUpperRootBone.clear(); rc.cachedUpperRootBoneIdx = -1;
                rc.cachedLookAtBone.clear();    rc.cachedLookAtBoneIdx = -1;
                rc.evaluatedOnce = false;
            }

            // 顿帧（Hitstop）倒计时与时间步推进（始终每帧精确推进计时器与事件）
            anim->firedEvents.clear();
            float effectiveDt = deltaTime;
            if (anim->hitstopTimer > 0.0f) {
                anim->hitstopTimer = std::max(0.0f, anim->hitstopTimer - deltaTime);
                effectiveDt = 0.0f;
            }

            const AnimationClip* baseClip = ResolveCachedClip(
                *gltf, anim->currentClip, rc.cachedCurrentClip, rc.cachedCurrentClipIdx
            );
            const float prevTime = anim->currentTime;
            if (baseClip && anim->playing && effectiveDt > 0.0f) {
                anim->currentTime = WrapOrClampTime(
                    anim->currentTime + effectiveDt * anim->playbackSpeed,
                    baseClip->duration,
                    anim->loop
                );
            }
            if (baseClip && effectiveDt > 0.0f && anim->playing) {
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

            const AnimationClip* nextClip = nullptr;
            bool finishCrossfade = false;
            float blendWeight = 0.0f;
            if (!anim->nextClip.empty()) {
                nextClip = ResolveCachedClip(*gltf, anim->nextClip, rc.cachedNextClip, rc.cachedNextClipIdx);
                if (nextClip) {
                    anim->transitionElapsed += effectiveDt;
                    anim->nextTime = WrapOrClampTime(
                        anim->nextTime + effectiveDt * anim->playbackSpeed,
                        nextClip->duration,
                        anim->nextLoop
                    );
                    blendWeight = (anim->transitionDuration > 1e-5f)
                        ? std::clamp(anim->transitionElapsed / anim->transitionDuration, 0.0f, 1.0f)
                        : 1.0f;
                    finishCrossfade = (blendWeight >= 1.0f);
                } else {
                    anim->nextClip.clear();
                }
            }

            const AnimationClip* upperClip = nullptr;
            if (!anim->upperBodyClip.empty() && anim->upperBodyWeight > 0.001f) {
                upperClip = ResolveCachedClip(*gltf, anim->upperBodyClip, rc.cachedUpperClip, rc.cachedUpperClipIdx);
                if (upperClip && anim->playing && effectiveDt > 0.0f) {
                    anim->upperBodyTime = WrapOrClampTime(
                        anim->upperBodyTime + effectiveDt * anim->playbackSpeed,
                        upperClip->duration,
                        anim->upperBodyLoop
                    );
                }
            }

            // 距离分帧 LOD 判定：近距离(<30m)每帧、中距(30..70m)隔帧、远距(>70m)每 4 帧评估矩阵
            if (hasCamera && rc.evaluatedOnce) {
                int lodInterval = 1;
                if (const auto* tf = world.GetComponent<TransformComponent>(e)) {
                    const float distSq = glm::length2(tf->GetWorldPosition() - camPos);
                    if (distSq > 70.0f * 70.0f) lodInterval = 4;
                    else if (distSq > 30.0f * 30.0f) lodInterval = 2;
                }
                const std::uint32_t tickIdx = rc.lodFrameCounter++;
                if (lodInterval > 1 && ((tickIdx + static_cast<std::uint32_t>(e.index)) % static_cast<std::uint32_t>(lodInterval)) != 0) {
                    if (finishCrossfade) {
                        anim->currentClip = anim->nextClip;
                        anim->currentTime = anim->nextTime;
                        anim->loop = anim->nextLoop;
                        anim->nextClip.clear();
                        anim->transitionDuration = 0.0f;
                        anim->transitionElapsed = 0.0f;
                    }
                    continue;
                }
            }

            const std::size_t boneCount = std::min<std::size_t>(skel.bones.size(), kMaxBones);
            CopyBindPose(skel, m_poseScratch);

            if (baseClip) {
                EvaluateClipPose(skel, *baseClip, anim->currentTime, m_poseScratch, &anim->morphWeights);
            }

            if (nextClip) {
                CopyBindPose(skel, m_blendScratch);
                EvaluateClipPose(skel, *nextClip, anim->nextTime, m_blendScratch, nullptr);
                for (std::size_t i = 0; i < boneCount; ++i) {
                    m_poseScratch[i].position = glm::mix(m_poseScratch[i].position, m_blendScratch[i].position, blendWeight);
                    m_poseScratch[i].rotation = glm::slerp(m_poseScratch[i].rotation, m_blendScratch[i].rotation, blendWeight);
                    m_poseScratch[i].scale    = glm::mix(m_poseScratch[i].scale, m_blendScratch[i].scale, blendWeight);
                }
                if (finishCrossfade) {
                    anim->currentClip = anim->nextClip;
                    anim->currentTime = anim->nextTime;
                    anim->loop = anim->nextLoop;
                    anim->nextClip.clear();
                    anim->transitionDuration = 0.0f;
                    anim->transitionElapsed = 0.0f;
                }
            }

            if (upperClip) {
                if (rc.cachedUpperRootBone != anim->upperBodyRootBone || rc.cachedUpperRootBoneIdx < 0) {
                    rc.cachedUpperRootBone = anim->upperBodyRootBone;
                    rc.cachedUpperRootBoneIdx = anim->upperBodyRootBone.empty()
                        ? 0
                        : skel.FindBoneIndex(anim->upperBodyRootBone);
                }
                const int rootBone = rc.cachedUpperRootBoneIdx;
                if (rootBone >= 0) {
                    CopyBindPose(skel, m_upperScratch);
                    EvaluateClipPose(skel, *upperClip, anim->upperBodyTime, m_upperScratch, nullptr);
                    const float w = std::clamp(anim->upperBodyWeight, 0.0f, 1.0f);
                    for (std::size_t i = 0; i < boneCount; ++i) {
                        if (!skel.IsBoneInSubtree(rootBone, static_cast<int>(i))) continue;
                        m_poseScratch[i].position = glm::mix(m_poseScratch[i].position, m_upperScratch[i].position, w);
                        m_poseScratch[i].rotation = glm::slerp(m_poseScratch[i].rotation, m_upperScratch[i].rotation, w);
                        m_poseScratch[i].scale    = glm::mix(m_poseScratch[i].scale, m_upperScratch[i].scale, w);
                    }
                }
            }

            // 仅在骨架变更时更新 boneNames 字符串列表
            if (anim->boneNames.size() != skel.bones.size() || !rc.evaluatedOnce) {
                anim->boneNames.resize(skel.bones.size());
                for (std::size_t i = 0; i < skel.bones.size(); ++i) {
                    anim->boneNames[i] = skel.bones[i].name;
                }
            }

            anim->boneModelMatrices.resize(skel.bones.size());
            anim->boneMatrices.resize(boneCount);

            // 按预先排好的父先于子拓扑序扁平递推（零递归与 computed 标志分配）
            if (skel.topoOrder.size() == skel.bones.size()) {
                for (int idx : skel.topoOrder) {
                    const std::size_t bi = static_cast<std::size_t>(idx);
                    const Mat4 localM = ComposeLocalMatrixFast(m_poseScratch[bi]);
                    const int p = skel.bones[bi].parentIndex;
                    anim->boneModelMatrices[bi] = (p >= 0 && p < static_cast<int>(skel.bones.size()))
                        ? (anim->boneModelMatrices[static_cast<std::size_t>(p)] * localM)
                        : localM;
                }
            } else {
                for (std::size_t bi = 0; bi < skel.bones.size(); ++bi) {
                    const Mat4 localM = ComposeLocalMatrixFast(m_poseScratch[bi]);
                    const int p = skel.bones[bi].parentIndex;
                    anim->boneModelMatrices[bi] = (p >= 0 && p < static_cast<int>(bi))
                        ? (anim->boneModelMatrices[static_cast<std::size_t>(p)] * localM)
                        : localM;
                }
            }

            // 头部 / 瞄准注视 IK（Look-At：直接计算 deltaFromOld = T(p) * R * T(-p)，免去 inverse(oldModel)）
            if (anim->lookAtEnabled && anim->lookAtWeight > 0.001f) {
                if (rc.cachedLookAtBone != anim->lookAtBoneName) {
                    rc.cachedLookAtBone = anim->lookAtBoneName;
                    rc.cachedLookAtBoneIdx = skel.FindBoneIndex(anim->lookAtBoneName);
                }
                const int lookIdx = rc.cachedLookAtBoneIdx;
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
                                    const Mat4& oldModel = anim->boneModelMatrices[static_cast<std::size_t>(lookIdx)];
                                    if (glm::length2(rawModelAxis) > 1e-8f) {
                                        const Vec3 modelAxis = glm::normalize(rawModelAxis);
                                        const Mat4 rotDelta = glm::toMat4(glm::angleAxis(clampedAngle, modelAxis));
                                        const Vec3 modelPos(oldModel[3]);
                                        const Mat4 deltaFromOld = glm::translate(Mat4(1.0f), modelPos)
                                                                * rotDelta
                                                                * glm::translate(Mat4(1.0f), -modelPos);
                                        for (std::size_t bi = 0; bi < skel.bones.size(); ++bi) {
                                            if (skel.IsBoneInSubtree(lookIdx, static_cast<int>(bi))) {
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
            rc.evaluatedOnce = true;
        }
    }

    // 2. 更新全部骨骼挂点（利用 O(1) 缓存骨骼下标与即时世界矩阵计算）
    if (hasAttach) {
        const auto& attEntities = attachPool->Entities();
        auto& attData = attachPool->Data();

        for (std::size_t i = 0; i < attEntities.size(); ++i) {
            const Entity e = attEntities[i];
            if (!world.IsAlive(e)) continue;
            auto* tf = world.GetComponent<TransformComponent>(e);
            if (!tf) continue;
            BoneAttachmentComponent* att = &attData[i];
            if (att->boneName.empty()) continue;

            Entity target = att->targetEntity;
            if (!world.IsAlive(target) && att->targetUuid.IsValid()) {
                target = world.FindEntityByUuid(att->targetUuid);
                att->targetEntity = target;
            }
            if (!world.IsAlive(target)) {
                target = world.GetParent(e);
            }
            const Entity resolvedTarget = ResolveAnimatorEntity(world, target, true);
            if (!world.IsAlive(resolvedTarget)) continue;

            const auto* targetAnim = world.GetComponent<AnimatorComponent>(resolvedTarget);
            if (!targetAnim || targetAnim->boneModelMatrices.empty()) continue;

            // 缓存查找骨骼下标
            const std::uint64_t tPacked = resolvedTarget.Pack();
            if (att->cachedBoneIdx < 0 ||
                att->cachedBoneName != att->boneName ||
                att->cachedTargetPacked != tPacked ||
                static_cast<std::size_t>(att->cachedBoneIdx) >= targetAnim->boneModelMatrices.size() ||
                (static_cast<std::size_t>(att->cachedBoneIdx) < targetAnim->boneNames.size() &&
                 targetAnim->boneNames[static_cast<std::size_t>(att->cachedBoneIdx)] != att->boneName)) {
                att->cachedBoneName = att->boneName;
                att->cachedTargetPacked = tPacked;
                att->cachedBoneIdx = -1;
                if (targetAnim->runtimeCache.asset &&
                    !targetAnim->runtimeCache.asset->skeletons.empty() &&
                    targetAnim->runtimeCache.cachedSkeletonIndex >= 0 &&
                    static_cast<std::size_t>(targetAnim->runtimeCache.cachedSkeletonIndex) < targetAnim->runtimeCache.asset->skeletons.size()) {
                    att->cachedBoneIdx = targetAnim->runtimeCache.asset->skeletons[
                        static_cast<std::size_t>(targetAnim->runtimeCache.cachedSkeletonIndex)
                    ].FindBoneIndex(att->boneName);
                } else {
                    for (std::size_t bi = 0; bi < targetAnim->boneNames.size(); ++bi) {
                        if (targetAnim->boneNames[bi] == att->boneName) {
                            att->cachedBoneIdx = static_cast<int>(bi);
                            break;
                        }
                    }
                }
            }

            if (att->cachedBoneIdx < 0 ||
                static_cast<std::size_t>(att->cachedBoneIdx) >= targetAnim->boneModelMatrices.size()) {
                continue;
            }

            const Mat4 targetWorld = TransformSystem::ComputeWorldMatrix(world, resolvedTarget);
            const Mat4 boneWorld = targetWorld * targetAnim->boneModelMatrices[static_cast<std::size_t>(att->cachedBoneIdx)];

            const Mat4 localOffset = glm::translate(Mat4(1.0f), att->localPosition)
                                   * glm::toMat4(glm::quat(glm::radians(att->localEulerDeg)))
                                   * glm::scale(Mat4(1.0f), att->localScale);
            const Mat4 desiredWorld = boneWorld * localOffset;

            Mat4 localToSet = desiredWorld;
            const Entity parent = world.GetParent(e);
            if (world.IsAlive(parent)) {
                const Mat4 parentWorld = TransformSystem::ComputeWorldMatrix(world, parent);
                if (std::fabs(glm::determinant(Mat3(parentWorld))) > 1e-6f) {
                    localToSet = glm::inverse(parentWorld) * desiredWorld;
                }
            }
            Vec3 p, s;
            Quat r;
            if (TransformSystem::DecomposeMatrix(localToSet, p, r, s)) {
                tf->position = p;
                tf->rotation = r;
                tf->scale = s;
                tf->dirty = true;
                if (world.GetChildrenRaw(e).empty()) {
                    tf->RefreshLocalCache();
                    tf->worldMatrix = desiredWorld;
                    tf->dirty = false;
                } else {
                    TransformSystem::UpdateSubtree(world, e);
                }
            }
        }
    }
}

bool AnimationSystem::GetBoneWorldMatrix(
    const World& world,
    Entity animatorEntity,
    const std::string& boneName,
    Mat4& outWorldMatrix
) {
    const Entity resolved = ResolveAnimatorEntity(world, animatorEntity, true);
    if (!world.IsAlive(resolved)) return false;
    const auto* anim = world.GetComponent<AnimatorComponent>(resolved);
    if (!anim || anim->boneModelMatrices.empty()) return false;

    const Mat4 entityWorld = TransformSystem::ComputeWorldMatrix(world, resolved);
    if (anim->runtimeCache.asset &&
        !anim->runtimeCache.asset->skeletons.empty() &&
        anim->runtimeCache.cachedSkeletonIndex >= 0 &&
        static_cast<std::size_t>(anim->runtimeCache.cachedSkeletonIndex) < anim->runtimeCache.asset->skeletons.size()) {
        const int idx = anim->runtimeCache.asset->skeletons[
            static_cast<std::size_t>(anim->runtimeCache.cachedSkeletonIndex)
        ].FindBoneIndex(boneName);
        if (idx >= 0 && static_cast<std::size_t>(idx) < anim->boneModelMatrices.size()) {
            outWorldMatrix = entityWorld * anim->boneModelMatrices[static_cast<std::size_t>(idx)];
            return true;
        }
    }

    for (std::size_t i = 0; i < anim->boneNames.size() && i < anim->boneModelMatrices.size(); ++i) {
        if (anim->boneNames[i] == boneName) {
            outWorldMatrix = entityWorld * anim->boneModelMatrices[i];
            return true;
        }
    }
    return false;
}

Entity AnimationSystem::FindFirstAnimator(const World& world, Entity root) {
    if (!world.IsAlive(root)) return Entity::Null();
    if (world.HasComponent<AnimatorComponent>(root)) return root;

    std::vector<Entity> queue;
    queue.push_back(root);
    for (std::size_t head = 0; head < queue.size(); ++head) {
        const Entity cur = queue[head];
        for (Entity child : world.GetChildrenRaw(cur)) {
            if (!world.IsAlive(child)) continue;
            if (world.HasComponent<AnimatorComponent>(child)) return child;
            queue.push_back(child);
        }
    }
    return Entity::Null();
}

Entity AnimationSystem::ResolveAnimatorEntity(const World& world, Entity entity, bool allowDescendantSearch) {
    if (!world.IsAlive(entity)) return Entity::Null();
    if (world.HasComponent<AnimatorComponent>(entity)) return entity;

    if (const auto* link = world.GetComponent<SkeletonLinkComponent>(entity)) {
        if (world.IsAlive(link->animatorEntity) && world.HasComponent<AnimatorComponent>(link->animatorEntity)) {
            return link->animatorEntity;
        }
        if (link->animatorUuid.IsValid()) {
            const Entity byUuid = world.FindEntityByUuid(link->animatorUuid);
            if (world.IsAlive(byUuid) && world.HasComponent<AnimatorComponent>(byUuid)) {
                return byUuid;
            }
        }
    }

    Entity cur = world.GetParent(entity);
    std::size_t guard = 0;
    while (world.IsAlive(cur) && guard++ < 64u) {
        if (world.HasComponent<AnimatorComponent>(cur)) return cur;
        if (const auto* link = world.GetComponent<SkeletonLinkComponent>(cur)) {
            if (world.IsAlive(link->animatorEntity) && world.HasComponent<AnimatorComponent>(link->animatorEntity)) {
                return link->animatorEntity;
            }
        }
        cur = world.GetParent(cur);
    }

    return allowDescendantSearch ? FindFirstAnimator(world, entity) : Entity::Null();
}

} // namespace vipterra
