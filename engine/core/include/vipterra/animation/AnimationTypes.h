#pragma once
/**
 * @file AnimationTypes.h
 * @brief 骨骼、蒙皮与关键帧动画数据结构（完整兼容 Blender glTF 2.0 导出标准）
 * @details
 *  支持：
 *   - 最多 kMaxBones (128) 根骨骼的层级骨架与逆绑定矩阵（Inverse Bind Matrices）
 *   - Translation / Rotation / Scale / MorphWeights 通道
 *   - STEP / LINEAR / CUBICSPLINE 三种 glTF 2.0 插值模式
 */

#include "vipterra/core/Types.h"

#include <cstdint>
#include <string>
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

    int FindBoneIndex(const std::string& boneName) const {
        for (std::size_t i = 0; i < bones.size(); ++i) {
            if (bones[i].name == boneName) return static_cast<int>(i);
        }
        return -1;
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
