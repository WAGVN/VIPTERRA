#pragma once
/**
 * @file AnimationTypes.h
 * @brief 骨骼、蒙皮与关键帧动画数据结构（完整兼容 Blender glTF 2.0 导出标准）
 * @details
 *  性能优化设计：
 *   - Skeleton::Finalize() 在加载后一次性预计算 topoOrder（父先于子扁平序列）、
 *     boneNameToIndex、预打包 bindPose 与 128-bit 子树位掩码 subtreeMasks，彻底消除每帧拓扑遍历与掩码构筑。
 */

#include "vipterra/core/Types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

static constexpr std::uint32_t kMaxBones = 128;

enum class AnimInterpolation : std::uint8_t {
    Step = 0,
    Linear = 1,
    CubicSpline = 2
};

enum class AnimTargetProperty : std::uint8_t {
    Translation = 0,
    Rotation = 1,
    Scale = 2,
    Weights = 3
};

struct PoseTrs {
    Vec3 position{0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 scale{1.0f};
};

struct BoneInfo {
    std::string name;
    int nodeIndex = -1;
    int parentIndex = -1; // 在 Skeleton::bones 中的父骨骼下标（-1 表示根）
    Mat4 inverseBindMatrix{1.0f};
    Vec3 bindPosition{0.0f};
    Quat bindRotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 bindScale{1.0f};
};

struct Skeleton {
    std::string name;
    std::vector<BoneInfo> bones;

    // 由 Finalize() 一次性预计算的加速结构
    std::vector<int> topoOrder;
    std::unordered_map<std::string, int> boneNameToIndex;
    std::vector<PoseTrs> bindPose;
    std::vector<std::array<std::uint64_t, 2>> subtreeMasks;

    void Finalize() {
        const std::size_t n = bones.size();
        boneNameToIndex.clear();
        boneNameToIndex.reserve(n);
        bindPose.resize(n);
        topoOrder.clear();
        topoOrder.reserve(n);

        for (std::size_t i = 0; i < n; ++i) {
            boneNameToIndex[bones[i].name] = static_cast<int>(i);
            bindPose[i] = PoseTrs{bones[i].bindPosition, bones[i].bindRotation, bones[i].bindScale};
        }

        // 3 色 DFS 计算拓扑序：先保证无环，遇到回边时打断自环/环边，避免子骨骼先于父骨骼评估
        std::vector<std::uint8_t> state(n, 0); // 0=未访问, 1=访问中, 2=已完成
        auto visit = [&](auto& self, std::size_t idx) -> void {
            if (state[idx] == 2) return;
            state[idx] = 1;
            const int p = bones[idx].parentIndex;
            if (p >= 0 && p < static_cast<int>(n) && p != static_cast<int>(idx)) {
                if (state[static_cast<std::size_t>(p)] == 1) {
                    bones[idx].parentIndex = -1;
                } else if (state[static_cast<std::size_t>(p)] == 0) {
                    self(self, static_cast<std::size_t>(p));
                }
            } else if (p == static_cast<int>(idx)) {
                bones[idx].parentIndex = -1;
            }
            state[idx] = 2;
            topoOrder.push_back(static_cast<int>(idx));
        };
        for (std::size_t i = 0; i < n; ++i) {
            visit(visit, i);
        }

        // 预计算每个骨骼最多 128 根骨骼的子树到达掩码（bitset[b] 含后代节点置位）
        const std::size_t mCount = std::min<std::size_t>(n, kMaxBones);
        subtreeMasks.assign(n, std::array<std::uint64_t, 2>{0ULL, 0ULL});
        for (std::size_t i = 0; i < mCount; ++i) {
            int cur = static_cast<int>(i);
            std::size_t guard = 0;
            while (cur >= 0 && cur < static_cast<int>(n) && guard++ < n) {
                subtreeMasks[static_cast<std::size_t>(cur)][i >> 6] |= (std::uint64_t(1) << (i & 63u));
                const int p = bones[static_cast<std::size_t>(cur)].parentIndex;
                if (p == cur) break;
                cur = p;
            }
        }
    }

    int FindBoneIndex(const std::string& boneName) const {
        if (!boneNameToIndex.empty()) {
            auto it = boneNameToIndex.find(boneName);
            return (it != boneNameToIndex.end()) ? it->second : -1;
        }
        for (std::size_t i = 0; i < bones.size(); ++i) {
            if (bones[i].name == boneName) return static_cast<int>(i);
        }
        return -1;
    }

    bool IsBoneInSubtree(int rootBoneIdx, int candidateIdx) const noexcept {
        if (rootBoneIdx < 0 || static_cast<std::size_t>(rootBoneIdx) >= subtreeMasks.size()) return false;
        if (candidateIdx < 0 || static_cast<std::size_t>(candidateIdx) >= kMaxBones) return false;
        return ((subtreeMasks[static_cast<std::size_t>(rootBoneIdx)][static_cast<std::size_t>(candidateIdx) >> 6]
                >> (static_cast<std::uint32_t>(candidateIdx) & 63u)) & 1ULL) != 0ULL;
    }
};

struct AnimChannel {
    int boneIndex = -1; // 若目标节点属于某骨骼，则 >=0
    int nodeIndex = -1;
    AnimTargetProperty property = AnimTargetProperty::Translation;
    AnimInterpolation interpolation = AnimInterpolation::Linear;
    std::vector<float> times;
    // Translation/Scale 每关键帧 3 float；Rotation 为 4 float (xyzw)；CubicSpline 为 3x 长度；Weights 为 N float
    std::vector<float> values;
};

struct AnimNotifyEvent {
    std::string name;
    float timeSec = 0.0f;
};

struct AnimationClip {
    std::string name = "Clip";
    float duration = 0.0f;
    std::vector<AnimChannel> channels;
    std::vector<AnimNotifyEvent> events;
};

/// 逐骨骼权重遮罩（[0..1]）
struct AnimBoneMask {
    std::vector<float> boneWeights;
};

/// 1D 混合空间（如 Idle/Walk/Run 按速度参数线性混合）
struct AnimBlendSpace1D {
    struct Sample {
        float param = 0.0f;
        std::string clipName;
    };
    std::vector<Sample> samples;
};

/// 2D 混合空间（如 Strafe/Forward 按二维反距离权重混合）
struct AnimBlendSpace2D {
    struct Sample {
        Vec2 param{0.0f};
        std::string clipName;
    };
    std::vector<Sample> samples;
};

/// 动画状态机转换条件
struct AnimStateTransition {
    enum class Op : std::uint8_t {
        Greater = 0,
        Less = 1,
        EqualBool = 2
    };
    std::string fromState;
    std::string toState;
    std::string paramName;
    Op op = Op::Greater;
    float threshold = 0.0f;
    bool boolExpected = true;
    float blendDuration = 0.2f;
};

struct AnimStateNode {
    std::string name;
    std::string clipName;
    bool loop = true;
    bool useBlendSpace1D = false;
    AnimBlendSpace1D blend1D;
    std::string blendParamX;
    bool useBlendSpace2D = false;
    AnimBlendSpace2D blend2D;
    std::string blendParamY;
};

struct AnimStateMachine {
    std::string activeState;
    std::vector<AnimStateNode> states;
    std::vector<AnimStateTransition> transitions;
    std::unordered_map<std::string, float> floatParams;
    std::unordered_map<std::string, bool> boolParams;
};

/// 最小三元法 48-bit 压缩四元数（2-bit 最大分量索引 + 3 个 15-bit 有符号量化分量，6 字节 vs 16 字节）
struct CompressedQuat48 {
    std::uint8_t data[6]{};

    static CompressedQuat48 Pack(Quat q) noexcept {
        const float l2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        if (!(l2 > 1e-12f)) {
            q = Quat(1.0f, 0.0f, 0.0f, 0.0f);
        } else {
            q *= (1.0f / std::sqrt(l2));
        }
        const float comp[4] = {q.x, q.y, q.z, q.w};
        int maxIdx = 0;
        float maxAbs = std::abs(comp[0]);
        for (int i = 1; i < 4; ++i) {
            if (std::abs(comp[i]) > maxAbs) {
                maxAbs = std::abs(comp[i]);
                maxIdx = i;
            }
        }
        const float sign = (comp[maxIdx] < 0.0f) ? -1.0f : 1.0f;
        constexpr float kInvMax = 1.41421356237f; // sqrt(2)
        // 使用偶数满量程 32766 使 0.0f 精确映射至整数 16383，单位四元数解包零漂移
        std::uint16_t q15[3]{};
        int outI = 0;
        for (int i = 0; i < 4; ++i) {
            if (i == maxIdx) continue;
            const float norm = std::clamp(comp[i] * sign * kInvMax, -1.0f, 1.0f);
            const int iv = static_cast<int>(std::lround((norm * 0.5f + 0.5f) * 32766.0f));
            q15[outI++] = static_cast<std::uint16_t>(std::clamp(iv, 0, 32766));
        }
        const std::uint64_t packed =
            (static_cast<std::uint64_t>(maxIdx) & 3ULL) |
            (static_cast<std::uint64_t>(q15[0]) << 2) |
            (static_cast<std::uint64_t>(q15[1]) << 17) |
            (static_cast<std::uint64_t>(q15[2]) << 32);
        CompressedQuat48 out;
        for (int b = 0; b < 6; ++b) {
            out.data[b] = static_cast<std::uint8_t>((packed >> (b * 8)) & 0xFFu);
        }
        return out;
    }

    Quat Unpack() const noexcept {
        std::uint64_t packed = 0;
        for (int b = 0; b < 6; ++b) {
            packed |= (static_cast<std::uint64_t>(data[b]) << (b * 8));
        }
        const int maxIdx = static_cast<int>(packed & 3ULL);
        const std::uint16_t q15[3] = {
            static_cast<std::uint16_t>((packed >> 2) & 0x7FFFu),
            static_cast<std::uint16_t>((packed >> 17) & 0x7FFFu),
            static_cast<std::uint16_t>((packed >> 32) & 0x7FFFu)
        };
        constexpr float kMaxVal = 0.70710678118f; // 1/sqrt(2)
        float comp[4]{};
        float sumSq = 0.0f;
        int inI = 0;
        for (int i = 0; i < 4; ++i) {
            if (i == maxIdx) continue;
            const std::uint16_t clamped = std::min<std::uint16_t>(q15[inI++], 32766u);
            const float v = ((static_cast<float>(clamped) / 32766.0f) * 2.0f - 1.0f) * kMaxVal;
            comp[i] = v;
            sumSq += v * v;
        }
        comp[maxIdx] = std::sqrt(std::max(0.0f, 1.0f - sumSq));
        const float l2 = comp[0] * comp[0] + comp[1] * comp[1] + comp[2] * comp[2] + comp[3] * comp[3];
        if (!(l2 > 1e-12f)) return Quat(1.0f, 0.0f, 0.0f, 0.0f);
        const float invL = 1.0f / std::sqrt(l2);
        return Quat(comp[3] * invL, comp[0] * invL, comp[1] * invL, comp[2] * invL);
    }
};

struct CompressedAnimChannel {
    int boneIndex = -1;
    AnimTargetProperty property = AnimTargetProperty::Translation;
    Vec3 boundsMin{0.0f};
    Vec3 boundsExtent{1.0f};
    std::vector<std::uint16_t> timesU16; // 归一化 [0..duration]
    std::vector<std::uint16_t> vec3U16;  // Translation/Scale 每帧 3 个 uint16
    std::vector<CompressedQuat48> rots48;
};

struct CompressedAnimClip {
    std::string name;
    float duration = 0.0f;
    std::vector<CompressedAnimChannel> channels;

    std::size_t ApproxBytes() const noexcept {
        std::size_t total = sizeof(*this);
        for (const auto& c : channels) {
            total += sizeof(c) + c.timesU16.size() * sizeof(std::uint16_t) +
                     c.vec3U16.size() * sizeof(std::uint16_t) +
                     c.rots48.size() * sizeof(CompressedQuat48);
        }
        return total;
    }
};

CompressedAnimClip CompressAnimationClip(const AnimationClip& src);
void SampleCompressedClip(const CompressedAnimClip& clip, float timeSec, std::vector<PoseTrs>& outPose);

} // namespace vipterra
