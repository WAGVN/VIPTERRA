#pragma once
/**
 * @file AnimationSystem.h
 * @brief 骨骼蒙皮动画评估、交叉淡入融合、上下半身分离叠加与骨骼挂点同步系统
 */

#include "vipterra/animation/AnimationTypes.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/ecs/World.h"

#include <string>
#include <vector>

namespace vipterra {

class PhysicsWorld;

class AnimationSystem {
public:
    /// 每帧并行评估全部实体的 AnimatorComponent，计算蒙皮矩阵并更新 BoneAttachmentComponent 挂点
    void Update(
        World& world,
        AssetManager& assets,
        float deltaTime,
        const PhysicsWorld* physics = nullptr,
        const Vec3* cameraPosOverride = nullptr
    );

    /// 解析 2-Bone IK（余弦定理 + Pole 扭转对齐）并刷新子树模型矩阵
    static void SolveTwoBoneIK(
        std::vector<Mat4>& boneModelMatrices,
        const Skeleton& skel,
        const Mat4& entityWorld,
        int rootIdx,
        int midIdx,
        int endIdx,
        const Vec3& targetWorldPos,
        const Vec3& poleWorldPos,
        float weight = 1.0f
    );

    /// 获取指定动画实体上某骨骼当前的世界空间变换矩阵（可供武器/头盔挂载与游戏查询）
    static bool GetBoneWorldMatrix(
        const World& world,
        Entity animatorEntity,
        const std::string& boneName,
        Mat4& outWorldMatrix
    );

    /// 从根节点或其子孙中查找第一个带 AnimatorComponent 的实体
    static Entity FindFirstAnimator(const World& world, Entity root);

    /// 统一解析网格/挂点实体对应的 AnimatorComponent 实体（支持自身、SkeletonLink、父链及可选子孙查找）
    static Entity ResolveAnimatorEntity(const World& world, Entity entity, bool allowDescendantSearch = false);

private:
    std::vector<PoseTrs> m_poseScratch;
    std::vector<PoseTrs> m_blendScratch;
    std::vector<PoseTrs> m_upperScratch;
};

} // namespace vipterra
