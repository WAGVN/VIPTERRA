#pragma once
/**
 * @file TransformSystem.h
 * @brief 层级世界变换矩阵更新系统
 * @details 按父到子顺序递推计算 TransformComponent::worldMatrix，确保所有渲染/物理/音频读取到一致的世界位姿
 */

#include "vipterra/ecs/World.h"

namespace vipterra {

class TransformSystem {
public:
    /// 更新世界内所有实体的 worldMatrix
    static void UpdateAll(World& world);

    /// 计算单个实体的即时世界矩阵（即使本帧尚未调用 UpdateAll）
    static Mat4 ComputeWorldMatrix(const World& world, Entity entity);

    /// 从世界矩阵分解出局部位置、旋转与缩放
    static bool DecomposeMatrix(const Mat4& matrix, Vec3& outPos, Quat& outRot, Vec3& outScale);
};

} // namespace vipterra
