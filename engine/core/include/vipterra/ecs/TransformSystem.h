#pragma once
/**
 * @file TransformSystem.h
 * @brief 增量式层级世界变换矩阵更新系统
 * @details
 *  - UpdateAll 使用增量脏判定：静态无父子变更实体完全跳过矩阵计算；
 *  - UpdateSubtree 仅更新新建预制体或局部子树，避免触发全场景刷新；
 *  - 同时支持 C++/Lua 直接修改 position/rotation/scale 而未显式标 dirty 的自动检测。
 */

#include "vipterra/ecs/World.h"

namespace vipterra {

class TransformSystem {
public:
    /// 增量更新世界内所有脏实体及其子树的 worldMatrix
    static void UpdateAll(World& world);

    /// 仅更新指定根节点及其后代的世界矩阵
    static void UpdateSubtree(World& world, Entity root);

    /// 计算单个实体的即时世界矩阵（即使本帧尚未调用 UpdateAll）
    static Mat4 ComputeWorldMatrix(const World& world, Entity entity);

    /// 从世界矩阵分解出局部位置、旋转与缩放
    static bool DecomposeMatrix(const Mat4& matrix, Vec3& outPos, Quat& outRot, Vec3& outScale);
};

} // namespace vipterra
