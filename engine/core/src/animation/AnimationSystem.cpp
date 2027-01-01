/**
 * @file AnimationSystem.cpp
 * @brief 骨骼蒙皮动画评估、拓扑递推、子树掩码融合与骨骼挂点同步实现
 */

#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <limits>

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
    if (n == 0 || ch.values.size() < 3) return Vec3(0.0f);
    const bool isCubic = (ch.interpolation == AnimInterpolation::CubicSpline) &&
                         (ch.values.size() >= static_cast<std::size_t>(n) * 9u);
    const std::size_t stride = isCubic ? 9u : 3u;
    const std::size_t valOff = isCubic ? 3u : 0u;
    auto readV = [&](int idx) noexcept -> Vec3 {
        const std::size_t o = static_cast<std::size_t>(idx) * stride + valOff;
        if (o + 2 < ch.values.size()) return Vec3(ch.values[o], ch.values[o + 1], ch.values[o + 2]);
        return Vec3(0.0f);
    };
    if (n == 1 || t <= ch.times.front()) return readV(0);
    if (t >= ch.times.back()) return readV(n - 1);

    const int i0 = FindKeyframeInterval(ch.times, t);
    const int i1 = std::min(i0 + 1, n - 1);
    const float dt = ch.times[i1] - ch.times[i0];
    const float alpha = (dt > 1e-6f) ? std::clamp((t - ch.times[i0]) / dt, 0.0f, 1.0f) : 0.0f;

    if (ch.interpolation == AnimInterpolation::Step) {
        return readV(i0);
    }
    if (isCubic) {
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

    return glm::mix(readV(i0), readV(i1), alpha);
}

Quat SampleQuatChannel(const AnimChannel& ch, float t) {
    const int n = static_cast<int>(ch.times.size());
    if (n == 0 || ch.values.size() < 4) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
    const bool isCubic = (ch.interpolation == AnimInterpolation::CubicSpline) &&
                         (ch.values.size() >= static_cast<std::size_t>(n) * 12u);
    const std::size_t stride = isCubic ? 12u : 4u;
    const std::size_t valOff = isCubic ? 4u : 0u;
    auto readQuat = [&](std::size_t off) noexcept -> Quat {
        if (off + 3 >= ch.values.size()) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
        Quat q(ch.values[off + 3], ch.values[off + 0], ch.values[off + 1], ch.values[off + 2]);
        const float l2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        return (l2 > 1e-12f) ? (q * (1.0f / std::sqrt(l2))) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
    };

    if (n == 1 || t <= ch.times.front()) return readQuat(valOff);
    if (t >= ch.times.back()) return readQuat(static_cast<std::size_t>(n - 1) * stride + valOff);

    const int i0 = FindKeyframeInterval(ch.times, t);
    const int i1 = std::min(i0 + 1, n - 1);
    const float dt = ch.times[i1] - ch.times[i0];
    const float alpha = (dt > 1e-6f) ? std::clamp((t - ch.times[i0]) / dt, 0.0f, 1.0f) : 0.0f;

    if (ch.interpolation == AnimInterpolation::Step) {
        return readQuat(static_cast<std::size_t>(i0) * stride + valOff);
    }
    if (isCubic) {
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
        if (l2 > 1e-12f) {
            const Vec4 rn = r / std::sqrt(l2);
            return Quat(rn.w, rn.x, rn.y, rn.z);
        }
    }

    const Quat q0 = readQuat(static_cast<std::size_t>(i0) * stride + valOff);
    const Quat q1 = readQuat(static_cast<std::size_t>(i1) * stride + valOff);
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

void EvaluateStateMachineAndBlendSpace(
    AnimatorComponent& anim,
    const GltfAsset& gltf,
    const Skeleton& skel,
    float time,
    std::vector<PoseTrs>& outPose
) {
    auto& sm = anim.stateMachine;
    const AnimStateNode* activeNode = nullptr;
    for (const auto& s : sm.states) {
        if (s.name == sm.activeState) {
            activeNode = &s;
            break;
        }
    }
    if (!activeNode && !sm.states.empty()) {
        activeNode = &sm.states.front();
        sm.activeState = activeNode->name;
    }
    if (!activeNode) return;

    // 检查状态机转移条件
    for (const auto& tr : sm.transitions) {
        if (tr.fromState != sm.activeState) continue;
        bool trigger = false;
        if (tr.op == AnimStateTransition::Op::EqualBool) {
            auto it = sm.boolParams.find(tr.paramName);
            const bool val = (it != sm.boolParams.end()) ? it->second : false;
            trigger = (val == tr.boolExpected);
        } else {
            auto it = sm.floatParams.find(tr.paramName);
            const float val = (it != sm.floatParams.end()) ? it->second : 0.0f;
            trigger = (tr.op == AnimStateTransition::Op::Greater) ? (val > tr.threshold) : (val < tr.threshold);
        }
        if (trigger) {
            sm.activeState = tr.toState;
            for (const auto& s : sm.states) {
                if (s.name == sm.activeState) {
                    activeNode = &s;
                    if (!s.clipName.empty()) {
                        anim.CrossFade(s.clipName, tr.blendDuration, s.loop);
                    }
                    break;
                }
            }
            break;
        }
    }

    if (activeNode->useBlendSpace1D && !activeNode->blend1D.samples.empty()) {
        const auto& samples = activeNode->blend1D.samples;
        const float px = sm.floatParams.count(activeNode->blendParamX) ? sm.floatParams.at(activeNode->blendParamX) : 0.0f;
        std::vector<AnimBlendSpace1D::Sample> sorted = samples;
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.param < b.param; });
        std::size_t i0 = 0, i1 = 0;
        float alpha = 0.0f;
        if (px <= sorted.front().param) {
            i0 = i1 = 0;
        } else if (px >= sorted.back().param) {
            i0 = i1 = sorted.size() - 1u;
        } else {
            for (std::size_t i = 0; i + 1 < sorted.size(); ++i) {
                if (px >= sorted[i].param && px <= sorted[i + 1].param) {
                    i0 = i;
                    i1 = i + 1;
                    const float span = sorted[i1].param - sorted[i0].param;
                    alpha = (span > 1e-5f) ? ((px - sorted[i0].param) / span) : 0.0f;
                    break;
                }
            }
        }
        const int idx0 = gltf.FindClipIndex(sorted[i0].clipName);
        if (idx0 >= 0) {
            const auto& c0 = gltf.animations[static_cast<std::size_t>(idx0)];
            EvaluateClipPose(skel, c0, WrapOrClampTime(time, c0.duration, activeNode->loop), outPose, nullptr);
        }
        if (i1 != i0 && alpha > 1e-4f) {
            const int idx1 = gltf.FindClipIndex(sorted[i1].clipName);
            if (idx1 >= 0) {
                const auto& c1 = gltf.animations[static_cast<std::size_t>(idx1)];
                std::vector<PoseTrs> p1;
                CopyBindPose(skel, p1);
                EvaluateClipPose(skel, c1, WrapOrClampTime(time, c1.duration, activeNode->loop), p1, nullptr);
                const std::size_t bc = std::min(outPose.size(), p1.size());
                for (std::size_t b = 0; b < bc; ++b) {
                    outPose[b].position = glm::mix(outPose[b].position, p1[b].position, alpha);
                    outPose[b].rotation = glm::slerp(outPose[b].rotation, p1[b].rotation, alpha);
                    outPose[b].scale = glm::mix(outPose[b].scale, p1[b].scale, alpha);
                }
            }
        }
    } else if (activeNode->useBlendSpace2D && !activeNode->blend2D.samples.empty()) {
        const float px = sm.floatParams.count(activeNode->blendParamX) ? sm.floatParams.at(activeNode->blendParamX) : 0.0f;
        const float py = sm.floatParams.count(activeNode->blendParamY) ? sm.floatParams.at(activeNode->blendParamY) : 0.0f;
        const Vec2 target(px, py);
        std::vector<float> weights(activeNode->blend2D.samples.size(), 0.0f);
        float totalW = 0.0f;
        int exactIdx = -1;
        for (std::size_t i = 0; i < activeNode->blend2D.samples.size(); ++i) {
            const float d2 = glm::length2(target - activeNode->blend2D.samples[i].param);
            if (d2 < 1e-6f) {
                exactIdx = static_cast<int>(i);
                break;
            }
            weights[i] = 1.0f / d2;
            totalW += weights[i];
        }
        if (exactIdx >= 0) {
            const int ci = gltf.FindClipIndex(activeNode->blend2D.samples[static_cast<std::size_t>(exactIdx)].clipName);
            if (ci >= 0) {
                const auto& c = gltf.animations[static_cast<std::size_t>(ci)];
                EvaluateClipPose(skel, c, WrapOrClampTime(time, c.duration, activeNode->loop), outPose, nullptr);
            }
        } else if (totalW > 1e-6f) {
            std::vector<PoseTrs> accum(skel.bones.size(), PoseTrs{Vec3(0.0f), Quat(0.0f, 0.0f, 0.0f, 0.0f), Vec3(0.0f)});
            std::vector<PoseTrs> samplePose;
            std::vector<Quat> refRot(skel.bones.size(), Quat(1.0f, 0.0f, 0.0f, 0.0f));
            std::vector<std::uint8_t> hasRef(skel.bones.size(), 0u);
            float appliedWeight = 0.0f;
            for (std::size_t i = 0; i < activeNode->blend2D.samples.size(); ++i) {
                const float w = weights[i] / totalW;
                if (w < 1e-4f) continue;
                const int ci = gltf.FindClipIndex(activeNode->blend2D.samples[i].clipName);
                if (ci < 0) continue;
                appliedWeight += w;
                const auto& c = gltf.animations[static_cast<std::size_t>(ci)];
                CopyBindPose(skel, samplePose);
                EvaluateClipPose(skel, c, WrapOrClampTime(time, c.duration, activeNode->loop), samplePose, nullptr);
                for (std::size_t b = 0; b < skel.bones.size(); ++b) {
                    accum[b].position += samplePose[b].position * w;
                    accum[b].scale += samplePose[b].scale * w;
                    Quat q = samplePose[b].rotation;
                    if (!hasRef[b]) {
                        refRot[b] = q;
                        hasRef[b] = 1u;
                    } else if (glm::dot(q, refRot[b]) < 0.0f) {
                        q = -q;
                    }
                    accum[b].rotation.w += q.w * w;
                    accum[b].rotation.x += q.x * w;
                    accum[b].rotation.y += q.y * w;
                    accum[b].rotation.z += q.z * w;
                }
            }
            if (appliedWeight > 1e-5f) {
                const float invW = 1.0f / appliedWeight;
                for (std::size_t b = 0; b < skel.bones.size(); ++b) {
                    outPose[b].position = accum[b].position * invW;
                    outPose[b].scale = accum[b].scale * invW;
                    const float len = glm::length(accum[b].rotation);
                    outPose[b].rotation = (len > 1e-5f) ? (accum[b].rotation / len) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
                }
            }
        }
    } else if (!activeNode->clipName.empty() && anim.nextClip.empty()) {
        const int ci = gltf.FindClipIndex(activeNode->clipName);
        if (ci >= 0) {
            anim.currentClip = activeNode->clipName;
            const auto& c = gltf.animations[static_cast<std::size_t>(ci)];
            EvaluateClipPose(skel, c, WrapOrClampTime(time, c.duration, activeNode->loop), outPose, nullptr);
        }
    }
}

} // namespace

CompressedAnimClip CompressAnimationClip(const AnimationClip& src) {
    CompressedAnimClip out;
    out.name = src.name;
    out.duration = src.duration;
    out.channels.reserve(src.channels.size());
    const float invDur = (src.duration > 1e-5f) ? (1.0f / src.duration) : 0.0f;

    for (const auto& ch : src.channels) {
        if (ch.property == AnimTargetProperty::Weights || ch.times.empty()) continue;
        CompressedAnimChannel dst;
        dst.boneIndex = ch.boneIndex;
        dst.property = ch.property;
        dst.timesU16.resize(ch.times.size());
        for (std::size_t i = 0; i < ch.times.size(); ++i) {
            const float t01 = std::clamp(ch.times[i] * invDur, 0.0f, 1.0f);
            dst.timesU16[i] = static_cast<std::uint16_t>(std::lround(t01 * 65535.0f));
        }

        if (ch.property == AnimTargetProperty::Rotation) {
            const std::size_t stride = (ch.interpolation == AnimInterpolation::CubicSpline) ? 12u : 4u;
            const std::size_t valOffset = (ch.interpolation == AnimInterpolation::CubicSpline) ? 4u : 0u;
            dst.rots48.resize(ch.times.size());
            for (std::size_t i = 0; i < ch.times.size(); ++i) {
                if (i * stride + valOffset + 3 < ch.values.size()) {
                    const Quat q(
                        ch.values[i * stride + valOffset + 3],
                        ch.values[i * stride + valOffset + 0],
                        ch.values[i * stride + valOffset + 1],
                        ch.values[i * stride + valOffset + 2]
                    );
                    dst.rots48[i] = CompressedQuat48::Pack(q);
                }
            }
        } else {
            const std::size_t stride = (ch.interpolation == AnimInterpolation::CubicSpline) ? 9u : 3u;
            const std::size_t valOffset = (ch.interpolation == AnimInterpolation::CubicSpline) ? 3u : 0u;
            Vec3 mn(std::numeric_limits<float>::max());
            Vec3 mx(std::numeric_limits<float>::lowest());
            for (std::size_t i = 0; i < ch.times.size(); ++i) {
                if (i * stride + valOffset + 2 < ch.values.size()) {
                    const Vec3 v(
                        ch.values[i * stride + valOffset + 0],
                        ch.values[i * stride + valOffset + 1],
                        ch.values[i * stride + valOffset + 2]
                    );
                    mn = glm::min(mn, v);
                    mx = glm::max(mx, v);
                }
            }
            dst.boundsMin = mn;
            dst.boundsExtent = glm::max(mx - mn, Vec3(1e-5f));
            dst.vec3U16.resize(ch.times.size() * 3u);
            for (std::size_t i = 0; i < ch.times.size(); ++i) {
                if (i * stride + valOffset + 2 < ch.values.size()) {
                    const Vec3 v(
                        ch.values[i * stride + valOffset + 0],
                        ch.values[i * stride + valOffset + 1],
                        ch.values[i * stride + valOffset + 2]
                    );
                    const Vec3 u01 = glm::clamp((v - dst.boundsMin) / dst.boundsExtent, Vec3(0.0f), Vec3(1.0f));
                    dst.vec3U16[i * 3 + 0] = static_cast<std::uint16_t>(std::lround(u01.x * 65535.0f));
                    dst.vec3U16[i * 3 + 1] = static_cast<std::uint16_t>(std::lround(u01.y * 65535.0f));
                    dst.vec3U16[i * 3 + 2] = static_cast<std::uint16_t>(std::lround(u01.z * 65535.0f));
                }
            }
        }
        out.channels.push_back(std::move(dst));
    }
    return out;
}

void SampleCompressedClip(const CompressedAnimClip& clip, float timeSec, std::vector<PoseTrs>& outPose) {
    const float t01 = (clip.duration > 1e-5f) ? std::clamp(timeSec / clip.duration, 0.0f, 1.0f) : 0.0f;
    const float tTarget = t01 * 65535.0f;
    for (const auto& ch : clip.channels) {
        if (ch.boneIndex < 0 || static_cast<std::size_t>(ch.boneIndex) >= outPose.size() || ch.timesU16.empty()) continue;
        std::size_t i0 = 0, i1 = 0;
        float alpha = 0.0f;
        const std::size_t n = ch.timesU16.size();
        if (n > 1) {
            if (tTarget <= static_cast<float>(ch.timesU16.front())) {
                i0 = i1 = 0u;
            } else if (tTarget >= static_cast<float>(ch.timesU16.back())) {
                i0 = i1 = n - 1u;
            } else {
                const std::uint16_t keyTarget = static_cast<std::uint16_t>(std::clamp(tTarget, 0.0f, 65535.0f));
                auto it = std::upper_bound(ch.timesU16.begin(), ch.timesU16.end(), keyTarget);
                const std::size_t hi = static_cast<std::size_t>(it - ch.timesU16.begin());
                if (hi == 0) {
                    i0 = i1 = 0u;
                } else if (hi >= n) {
                    i0 = i1 = n - 1u;
                } else {
                    i0 = hi - 1u;
                    i1 = hi;
                    const float span = static_cast<float>(ch.timesU16[i1] - ch.timesU16[i0]);
                    alpha = (span > 1e-4f) ? std::clamp((tTarget - static_cast<float>(ch.timesU16[i0])) / span, 0.0f, 1.0f) : 0.0f;
                }
            }
        }
        PoseTrs& p = outPose[static_cast<std::size_t>(ch.boneIndex)];
        if (ch.property == AnimTargetProperty::Rotation) {
            if (i1 >= ch.rots48.size()) continue;
            const Quat q0 = ch.rots48[i0].Unpack();
            const Quat q1 = ch.rots48[i1].Unpack();
            p.rotation = (i0 == i1) ? q0 : glm::slerp(q0, q1, alpha);
        } else {
            if (i1 * 3u + 2u >= ch.vec3U16.size()) continue;
            auto readV = [&](std::size_t idx) {
                return ch.boundsMin + Vec3(
                    static_cast<float>(ch.vec3U16[idx * 3 + 0]) / 65535.0f,
                    static_cast<float>(ch.vec3U16[idx * 3 + 1]) / 65535.0f,
                    static_cast<float>(ch.vec3U16[idx * 3 + 2]) / 65535.0f
                ) * ch.boundsExtent;
            };
            const Vec3 v = (i0 == i1) ? readV(i0) : glm::mix(readV(i0), readV(i1), alpha);
            if (ch.property == AnimTargetProperty::Translation) p.position = v;
            else p.scale = v;
        }
    }
}

void AnimationSystem::SolveTwoBoneIK(
    std::vector<Mat4>& boneModelMatrices,
    const Skeleton& skel,
    const Mat4& entityWorld,
    int rootIdx,
    int midIdx,
    int endIdx,
    const Vec3& targetWorldPos,
    const Vec3& poleWorldPos,
    float weight
) {
    if (rootIdx < 0 || midIdx < 0 || endIdx < 0) return;
    const std::size_t n = boneModelMatrices.size();
    if (static_cast<std::size_t>(rootIdx) >= n ||
        static_cast<std::size_t>(midIdx) >= n ||
        static_cast<std::size_t>(endIdx) >= n) return;
    if (weight <= 0.001f || std::fabs(glm::determinant(Mat3(entityWorld))) < 1e-12f) return;

    const Mat4 invEntity = glm::inverse(entityWorld);
    const Vec3 targetModel = Vec3(invEntity * Vec4(targetWorldPos, 1.0f));
    const Vec3 poleModel = Vec3(invEntity * Vec4(poleWorldPos, 1.0f));

    const Vec3 a = Vec3(boneModelMatrices[static_cast<std::size_t>(rootIdx)][3]);
    const Vec3 b = Vec3(boneModelMatrices[static_cast<std::size_t>(midIdx)][3]);
    const Vec3 c = Vec3(boneModelMatrices[static_cast<std::size_t>(endIdx)][3]);

    const float lenAB = glm::length(b - a);
    const float lenBC = glm::length(c - b);
    if (lenAB < 1e-4f || lenBC < 1e-4f) return;

    const Vec3 toTarget = targetModel - a;
    const float rawDist = glm::length(toTarget);
    if (rawDist < 1e-4f) return;
    const float maxReach = std::max(1e-4f, (lenAB + lenBC) * 0.999f);
    const float minReach = std::min(maxReach, std::max(1e-4f, std::abs(lenAB - lenBC) + 1e-3f));
    const float d = std::clamp(rawDist, minReach, maxReach);
    const Vec3 dir = toTarget / rawDist;

    // 余弦定理求 Root->Mid 与 Root->Target 夹角
    const float cosAngleA = std::clamp((lenAB * lenAB + d * d - lenBC * lenBC) / (2.0f * lenAB * d), -1.0f, 1.0f);
    const float sinAngleA = std::sqrt(std::max(0.0f, 1.0f - cosAngleA * cosAngleA));

    Vec3 bendNormal = glm::cross(dir, poleModel - a);
    if (glm::length2(bendNormal) < 1e-6f) {
        bendNormal = glm::cross(dir, Vec3(0.0f, 1.0f, 0.0f));
        if (glm::length2(bendNormal) < 1e-6f) bendNormal = Vec3(1.0f, 0.0f, 0.0f);
    }
    bendNormal = glm::normalize(bendNormal);
    const Vec3 perpDir = glm::normalize(glm::cross(bendNormal, dir));

    const Vec3 desiredB = a + (dir * cosAngleA + perpDir * sinAngleA) * lenAB;
    const Vec3 desiredC = a + dir * d;

    auto rotBetween = [](const Vec3& fromDir, const Vec3& toDir) -> Quat {
        const float l1 = glm::length(fromDir);
        const float l2 = glm::length(toDir);
        if (l1 < 1e-5f || l2 < 1e-5f) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
        const Vec3 u = fromDir / l1;
        const Vec3 v = toDir / l2;
        const float dotVal = std::clamp(glm::dot(u, v), -1.0f, 1.0f);
        if (dotVal > 0.9999f) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
        if (dotVal < -0.9999f) {
            Vec3 ortho = glm::cross(u, Vec3(1.0f, 0.0f, 0.0f));
            if (glm::length2(ortho) < 1e-4f) ortho = glm::cross(u, Vec3(0.0f, 1.0f, 0.0f));
            return glm::angleAxis(3.14159265f, glm::normalize(ortho));
        }
        return glm::normalize(glm::quat(u, v));
    };

    const float w = std::clamp(weight, 0.0f, 1.0f);
    const Quat rootDeltaQ = glm::slerp(Quat(1.0f, 0.0f, 0.0f, 0.0f), rotBetween(b - a, desiredB - a), w);
    const Mat4 rootDeltaM = glm::translate(Mat4(1.0f), a) * glm::toMat4(rootDeltaQ) * glm::translate(Mat4(1.0f), -a);
    for (std::size_t bi = 0; bi < n; ++bi) {
        if (skel.IsBoneInSubtree(rootIdx, static_cast<int>(bi))) {
            boneModelMatrices[bi] = rootDeltaM * boneModelMatrices[bi];
        }
    }

    const Vec3 newB = Vec3(boneModelMatrices[static_cast<std::size_t>(midIdx)][3]);
    const Vec3 newC = Vec3(boneModelMatrices[static_cast<std::size_t>(endIdx)][3]);
    const Quat midDeltaQ = glm::slerp(Quat(1.0f, 0.0f, 0.0f, 0.0f), rotBetween(newC - newB, desiredC - newB), w);
    const Mat4 midDeltaM = glm::translate(Mat4(1.0f), newB) * glm::toMat4(midDeltaQ) * glm::translate(Mat4(1.0f), -newB);
    for (std::size_t bi = 0; bi < n; ++bi) {
        if (skel.IsBoneInSubtree(midIdx, static_cast<int>(bi))) {
            boneModelMatrices[bi] = midDeltaM * boneModelMatrices[bi];
        }
    }
}

void AnimationSystem::Update(
    World& world,
    AssetManager& assets,
    float deltaTime,
    const PhysicsWorld* physics,
    const Vec3* cameraPosOverride
) {
    auto* animPool = world.GetPool<AnimatorComponent>();
    auto* attachPool = world.GetPool<BoneAttachmentComponent>();
    const bool hasAnim = (animPool && animPool->Size() > 0);
    const bool hasAttach = (attachPool && attachPool->Size() > 0);
    if (!hasAnim && !hasAttach) return;

    bool hasCamera = (cameraPosOverride != nullptr);
    Vec3 camPos = cameraPosOverride ? *cameraPosOverride : Vec3(0.0f);
    if (!hasCamera) {
        const Entity camEnt = world.GetPrimaryCamera();
        if (world.IsAlive(camEnt)) {
            if (const auto* camTf = world.GetComponent<TransformComponent>(camEnt)) {
                camPos = camTf->GetWorldPosition();
                hasCamera = true;
            }
        }
    }

    const std::uint64_t curAssetGen = assets.GetGeneration();

    // 1. 主线程预解析全部 glTF 资产句柄与世界矩阵，随后通过 JobSystem::ParallelFor 并行评估全部骨骼
    if (hasAnim) {
        const auto& animEntities = animPool->Entities();
        auto& animData = animPool->Data();

        std::vector<Mat4> entityWorlds(animEntities.size(), Mat4(1.0f));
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
            entityWorlds[ai] = TransformSystem::ComputeWorldMatrix(world, e);
        }

        JobSystem::Instance().ParallelFor(animEntities.size(), 8u, [&](std::size_t begin, std::size_t end) {
            thread_local std::vector<PoseTrs> tlPose;
            thread_local std::vector<PoseTrs> tlBlend;
            thread_local std::vector<PoseTrs> tlUpper;
            thread_local std::vector<PoseTrs> tlAdd;

            for (std::size_t ai = begin; ai < end; ++ai) {
                const Entity e = animEntities[ai];
                if (!world.IsAlive(e)) continue;
                AnimatorComponent* anim = &animData[ai];
                if (anim->assetPath.empty()) continue;

                auto& rc = anim->runtimeCache;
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

                anim->firedEvents.clear();
                anim->rootMotionDeltaPos = Vec3(0.0f);
                anim->rootMotionDeltaRot = Quat(1.0f, 0.0f, 0.0f, 0.0f);
                float effectiveDt = deltaTime;
                if (anim->hitstopTimer > 0.0f) {
                    anim->hitstopTimer = std::max(0.0f, anim->hitstopTimer - deltaTime);
                    effectiveDt = 0.0f;
                }

                const AnimationClip* baseClip = ResolveCachedClip(
                    *gltf, anim->currentClip, rc.cachedCurrentClip, rc.cachedCurrentClipIdx
                );
                const float prevTime = anim->currentTime;
                const bool firstEval = !rc.evaluatedOnce;
                const bool playingForward = (anim->playbackSpeed >= 0.0f);
                bool wrappedLoop = false;
                if (baseClip && anim->playing && effectiveDt > 0.0f) {
                    anim->currentTime = WrapOrClampTime(
                        anim->currentTime + effectiveDt * anim->playbackSpeed,
                        baseClip->duration,
                        anim->loop
                    );
                    if (anim->loop) {
                        wrappedLoop = playingForward ? (anim->currentTime < prevTime) : (anim->currentTime > prevTime);
                    }
                } else if (anim->useStateMachine && anim->playing && effectiveDt > 0.0f) {
                    anim->currentTime += effectiveDt * anim->playbackSpeed;
                }
                if (baseClip && effectiveDt > 0.0f && anim->playing) {
                    auto checkEvents = [&](const std::vector<AnimNotifyEvent>& evList) {
                        for (const auto& ev : evList) {
                            bool fired = false;
                            if (playingForward) {
                                if (wrappedLoop) {
                                    fired = (ev.timeSec > prevTime) || (ev.timeSec >= 0.0f && ev.timeSec <= anim->currentTime);
                                } else if (firstEval) {
                                    fired = (ev.timeSec >= prevTime && ev.timeSec <= anim->currentTime);
                                } else {
                                    fired = (ev.timeSec > prevTime && ev.timeSec <= anim->currentTime);
                                }
                            } else {
                                if (wrappedLoop) {
                                    fired = (ev.timeSec < prevTime) || (ev.timeSec >= anim->currentTime);
                                } else if (firstEval) {
                                    fired = (ev.timeSec <= prevTime && ev.timeSec >= anim->currentTime);
                                } else {
                                    fired = (ev.timeSec < prevTime && ev.timeSec >= anim->currentTime);
                                }
                            }
                            if (fired) {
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

                // 距离分帧 LOD 判定（支持显式 lodFrameSkip）
                if (rc.evaluatedOnce) {
                    int lodInterval = static_cast<int>(std::max<std::uint32_t>(1u, anim->lodFrameSkip));
                    if (hasCamera) {
                        const Vec3 actorPos(entityWorlds[ai][3]);
                        const float distSq = glm::length2(actorPos - camPos);
                        if (distSq > 70.0f * 70.0f) lodInterval = std::max(lodInterval, 4);
                        else if (distSq > 30.0f * 30.0f) lodInterval = std::max(lodInterval, 2);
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
                CopyBindPose(skel, tlPose);

                if (anim->useStateMachine) {
                    EvaluateStateMachineAndBlendSpace(*anim, *gltf, skel, anim->currentTime, tlPose);
                } else if (baseClip) {
                    EvaluateClipPose(skel, *baseClip, anim->currentTime, tlPose, &anim->morphWeights);
                }

                if (nextClip) {
                    CopyBindPose(skel, tlBlend);
                    EvaluateClipPose(skel, *nextClip, anim->nextTime, tlBlend, nullptr);
                    for (std::size_t i = 0; i < boneCount; ++i) {
                        tlPose[i].position = glm::mix(tlPose[i].position, tlBlend[i].position, blendWeight);
                        tlPose[i].rotation = glm::slerp(tlPose[i].rotation, tlBlend[i].rotation, blendWeight);
                        tlPose[i].scale    = glm::mix(tlPose[i].scale, tlBlend[i].scale, blendWeight);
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
                        CopyBindPose(skel, tlUpper);
                        EvaluateClipPose(skel, *upperClip, anim->upperBodyTime, tlUpper, nullptr);
                        const float baseW = std::clamp(anim->upperBodyWeight, 0.0f, 1.0f);
                        const bool hasMask = !anim->upperBodyMask.boneWeights.empty();
                        for (std::size_t i = 0; i < boneCount; ++i) {
                            float w = 0.0f;
                            if (hasMask) {
                                w = (i < anim->upperBodyMask.boneWeights.size())
                                    ? (baseW * std::clamp(anim->upperBodyMask.boneWeights[i], 0.0f, 1.0f))
                                    : 0.0f;
                            } else if (skel.IsBoneInSubtree(rootBone, static_cast<int>(i))) {
                                w = baseW;
                            }
                            if (w <= 0.001f) continue;
                            tlPose[i].position = glm::mix(tlPose[i].position, tlUpper[i].position, w);
                            tlPose[i].rotation = glm::slerp(tlPose[i].rotation, tlUpper[i].rotation, w);
                            tlPose[i].scale    = glm::mix(tlPose[i].scale, tlUpper[i].scale, w);
                        }
                    }
                }

                // 叠加动画层（Additive Layer：相对于绑定姿势的增量叠加）
                if (!anim->additiveClip.empty() && anim->additiveWeight > 0.001f) {
                    const int addIdx = gltf->FindClipIndex(anim->additiveClip);
                    if (addIdx >= 0) {
                        const auto& addClip = gltf->animations[static_cast<std::size_t>(addIdx)];
                        if (anim->playing && effectiveDt > 0.0f) {
                            anim->additiveTime = WrapOrClampTime(anim->additiveTime + effectiveDt * anim->playbackSpeed, addClip.duration, true);
                        }
                        CopyBindPose(skel, tlAdd);
                        EvaluateClipPose(skel, addClip, anim->additiveTime, tlAdd, nullptr);
                        const float baseW = std::clamp(anim->additiveWeight, 0.0f, 1.0f);
                        const bool hasAddMask = !anim->additiveMask.boneWeights.empty();
                        for (std::size_t i = 0; i < boneCount; ++i) {
                            const float w = hasAddMask
                                ? (i < anim->additiveMask.boneWeights.size() ? baseW * std::clamp(anim->additiveMask.boneWeights[i], 0.0f, 1.0f) : 0.0f)
                                : baseW;
                            if (w <= 0.001f) continue;
                            const PoseTrs& bindP = (i < skel.bindPose.size()) ? skel.bindPose[i] : PoseTrs{};
                            tlPose[i].position += (tlAdd[i].position - bindP.position) * w;
                            const Quat deltaQ = tlAdd[i].rotation * glm::inverse(bindP.rotation);
                            tlPose[i].rotation = glm::normalize(glm::slerp(Quat(1.0f, 0.0f, 0.0f, 0.0f), deltaQ, w) * tlPose[i].rotation);
                        }
                    }
                }

                // 根运动（Root Motion）位移/旋转增量提取（循环回绕跨接首尾，避免归零突变回弹）
                if (anim->extractRootMotion) {
                    const int rmIdx = anim->rootMotionBoneName.empty() ? 0 : skel.FindBoneIndex(anim->rootMotionBoneName);
                    if (rmIdx >= 0 && static_cast<std::size_t>(rmIdx) < boneCount) {
                        const Vec3 curP = tlPose[static_cast<std::size_t>(rmIdx)].position;
                        const Quat curR = tlPose[static_cast<std::size_t>(rmIdx)].rotation;
                        if (anim->hasPrevRootPose) {
                            if (wrappedLoop && baseClip) {
                                std::vector<PoseTrs> endPose, startPose;
                                CopyBindPose(skel, endPose);
                                CopyBindPose(skel, startPose);
                                const float tWrapA = playingForward ? baseClip->duration : 0.0f;
                                const float tWrapB = playingForward ? 0.0f : baseClip->duration;
                                EvaluateClipPose(skel, *baseClip, tWrapA, endPose, nullptr);
                                EvaluateClipPose(skel, *baseClip, tWrapB, startPose, nullptr);
                                const Vec3 wrapEndP = endPose[static_cast<std::size_t>(rmIdx)].position;
                                const Quat wrapEndR = endPose[static_cast<std::size_t>(rmIdx)].rotation;
                                const Vec3 wrapStartP = startPose[static_cast<std::size_t>(rmIdx)].position;
                                const Quat wrapStartR = startPose[static_cast<std::size_t>(rmIdx)].rotation;
                                anim->rootMotionDeltaPos = (wrapEndP - anim->prevRootBonePos) + (curP - wrapStartP);
                                anim->rootMotionDeltaRot = (curR * glm::inverse(wrapStartR)) * (wrapEndR * glm::inverse(anim->prevRootBoneRot));
                            } else {
                                anim->rootMotionDeltaPos = curP - anim->prevRootBonePos;
                                anim->rootMotionDeltaRot = curR * glm::inverse(anim->prevRootBoneRot);
                            }
                        }
                        anim->prevRootBonePos = curP;
                        anim->prevRootBoneRot = curR;
                        anim->hasPrevRootPose = true;
                        // 归零骨骼水平位移，由游戏角色控制器消费 rootMotionDeltaPos
                        const Vec3 bindPos = (static_cast<std::size_t>(rmIdx) < skel.bindPose.size())
                            ? skel.bindPose[static_cast<std::size_t>(rmIdx)].position : Vec3(0.0f);
                        tlPose[static_cast<std::size_t>(rmIdx)].position.x = bindPos.x;
                        tlPose[static_cast<std::size_t>(rmIdx)].position.z = bindPos.z;
                    }
                }

                if (anim->boneNames.size() != skel.bones.size() || !rc.evaluatedOnce) {
                    anim->boneNames.resize(skel.bones.size());
                    for (std::size_t i = 0; i < skel.bones.size(); ++i) {
                        anim->boneNames[i] = skel.bones[i].name;
                    }
                }

                anim->boneModelMatrices.resize(skel.bones.size());
                anim->boneMatrices.resize(boneCount);

                if (skel.topoOrder.size() == skel.bones.size()) {
                    for (int idx : skel.topoOrder) {
                        const std::size_t bi = static_cast<std::size_t>(idx);
                        const Mat4 localM = ComposeLocalMatrixFast(tlPose[bi]);
                        const int p = skel.bones[bi].parentIndex;
                        anim->boneModelMatrices[bi] = (p >= 0 && p < static_cast<int>(skel.bones.size()))
                            ? (anim->boneModelMatrices[static_cast<std::size_t>(p)] * localM)
                            : localM;
                    }
                } else {
                    for (std::size_t bi = 0; bi < skel.bones.size(); ++bi) {
                        const Mat4 localM = ComposeLocalMatrixFast(tlPose[bi]);
                        const int p = skel.bones[bi].parentIndex;
                        anim->boneModelMatrices[bi] = (p >= 0 && p < static_cast<int>(bi))
                            ? (anim->boneModelMatrices[static_cast<std::size_t>(p)] * localM)
                            : localM;
                    }
                }

                // 头部 / 瞄准注视 IK
                if (anim->lookAtEnabled && anim->lookAtWeight > 0.001f) {
                    if (rc.cachedLookAtBone != anim->lookAtBoneName) {
                        rc.cachedLookAtBone = anim->lookAtBoneName;
                        rc.cachedLookAtBoneIdx = skel.FindBoneIndex(anim->lookAtBoneName);
                    }
                    const int lookIdx = rc.cachedLookAtBoneIdx;
                    if (lookIdx >= 0 && static_cast<std::size_t>(lookIdx) < skel.bones.size()) {
                        const Mat4& entityWorld = entityWorlds[ai];
                        const Mat4 boneWorld = entityWorld * anim->boneModelMatrices[static_cast<std::size_t>(lookIdx)];
                        const Vec3 bonePos(boneWorld[3]);
                        const Vec3 toTarget = anim->lookAtWorldTarget - bonePos;
                        if (glm::length2(toTarget) > 1e-6f && std::fabs(glm::determinant(Mat3(entityWorld))) > 1e-12f) {
                            const Vec3 rawFwd = Mat3(boneWorld) * Vec3(0.0f, 0.0f, 1.0f);
                            if (glm::length2(rawFwd) > 1e-6f) {
                                const Vec3 curFwd = glm::normalize(rawFwd);
                                const Vec3 desFwd = glm::normalize(toTarget);
                                const float cosA = std::clamp(glm::dot(curFwd, desFwd), -1.0f, 1.0f);
                                const float angle = std::acos(cosA);
                                const float maxRad = glm::radians(std::clamp(anim->lookAtMaxAngleDeg, 1.0f, 175.0f));
                                if (angle > 1e-4f) {
                                    const float clampedAngle = std::min(angle, maxRad) * std::clamp(anim->lookAtWeight, 0.0f, 1.0f);
                                    Vec3 worldAxis = glm::cross(curFwd, desFwd);
                                    if (glm::length2(worldAxis) <= 1e-8f) {
                                        Vec3 upRef = Mat3(entityWorld) * Vec3(0.0f, 1.0f, 0.0f);
                                        if (glm::length2(upRef) <= 1e-8f) upRef = Vec3(0.0f, 1.0f, 0.0f);
                                        worldAxis = glm::cross(curFwd, glm::normalize(upRef));
                                        if (glm::length2(worldAxis) <= 1e-8f) worldAxis = Vec3(0.0f, 1.0f, 0.0f);
                                    }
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

                // 2-Bone IK 链求解
                for (const auto& ik : anim->ikChains) {
                    if (!ik.enabled) continue;
                    SolveTwoBoneIK(
                        anim->boneModelMatrices, skel, entityWorlds[ai],
                        skel.FindBoneIndex(ik.rootBone),
                        skel.FindBoneIndex(ik.midBone),
                        skel.FindBoneIndex(ik.endBone),
                        ik.targetWorldPos, ik.poleWorldPos, ik.weight
                    );
                }

                // 脚部地面贴合 Foot IK（射线查询地形高度并调用 2-Bone IK）
                if (anim->enableFootIk && physics) {
                    auto solveFoot = [&](const std::string& footName) {
                        const int endIdx = skel.FindBoneIndex(footName);
                        if (endIdx < 0) return;
                        const int midIdx = skel.bones[static_cast<std::size_t>(endIdx)].parentIndex;
                        if (midIdx < 0) return;
                        const int rootIdx = skel.bones[static_cast<std::size_t>(midIdx)].parentIndex;
                        if (rootIdx < 0) return;
                        const Vec3 footWorld = Vec3(entityWorlds[ai] * anim->boneModelMatrices[static_cast<std::size_t>(endIdx)][3]);
                        const RaycastHit hit = physics->Raycast(
                            footWorld + Vec3(0.0f, anim->footRayHeight, 0.0f),
                            Vec3(0.0f, -1.0f, 0.0f),
                            anim->footRayHeight + anim->footRayDepth,
                            true, 0xFFFF, e
                        );
                        if (hit.hit) {
                            Vec3 charFwd(entityWorlds[ai][2]);
                            charFwd.y = 0.0f;
                            charFwd = (glm::length2(charFwd) > 1e-6f) ? glm::normalize(charFwd) : Vec3(0.0f, 0.0f, 1.0f);
                            const Vec3 poleWorld = Vec3(entityWorlds[ai] * anim->boneModelMatrices[static_cast<std::size_t>(midIdx)][3]) + charFwd * 0.5f;
                            SolveTwoBoneIK(
                                anim->boneModelMatrices, skel, entityWorlds[ai],
                                rootIdx, midIdx, endIdx, hit.point, poleWorld, 1.0f
                            );
                        }
                    };
                    if (!anim->leftFootBone.empty()) solveFoot(anim->leftFootBone);
                    if (!anim->rightFootBone.empty()) solveFoot(anim->rightFootBone);
                }

                for (std::size_t i = 0; i < boneCount; ++i) {
                    anim->boneMatrices[i] = anim->boneModelMatrices[i] * skel.bones[i].inverseBindMatrix;
                }
                rc.evaluatedOnce = true;
            }
        });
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
