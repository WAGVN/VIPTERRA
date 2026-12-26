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

#include <array>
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

        // 计算保证所有父节点严格排在子节点之前的平坦拓扑序
        std::vector<std::uint8_t> visited(n, 0);
        auto visit = [&](auto& self, std::size_t idx, int depthGuard) -> void {
            if (visited[idx] || depthGuard > static_cast<int>(n) + 4) return;
            const int p = bones[idx].parentIndex;
            if (p >= 0 && p < static_cast<int>(n) && p != static_cast<int>(idx)) {
                self(self, static_cast<std::size_t>(p), depthGuard + 1);
            }
            visited[idx] = 1;
            topoOrder.push_back(static_cast<int>(idx));
        };
        for (std::size_t i = 0; i < n; ++i) {
            visit(visit, i, 0);
        }

        // 预计算每个骨骼最多 128 根骨骼的子树到达掩码（bitset[b] 含后代节点置位）
        const std::size_t mCount = std::min<std::size_t>(n, kMaxBones);
        subtreeMasks.assign(n, std::array<std::uint64_t, 2>{0ULL, 0ULL});
        for (std::size_t i = 0; i < mCount; ++i) {
            int cur = static_cast<int>(i);
            int guard = 0;
            while (cur >= 0 && cur < static_cast<int>(n) && guard++ <= static_cast<int>(n)) {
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

} // namespace vipterra
