/**
 * @file TransformSystem.cpp
 * @brief 层级世界变换矩阵计算与矩阵分解实现
 */

#include "vipterra/ecs/TransformSystem.h"

namespace vipterra {

namespace {
void UpdateSubtree(World& world, Entity entity, const Mat4& parentWorld) {
    auto* tf = world.GetComponent<TransformComponent>(entity);
    if (!tf) return;

    tf->worldMatrix = parentWorld * tf->GetLocalMatrix();
    tf->dirty = false;

    if (const auto* hier = world.GetComponent<HierarchyComponent>(entity)) {
        // 复制子节点列表避免极端情况下迭代器风险
        const auto children = hier->children;
        for (Entity child : children) {
            if (world.IsAlive(child)) {
                UpdateSubtree(world, child, tf->worldMatrix);
            }
        }
    }
}
} // namespace

void TransformSystem::UpdateAll(World& world) {
    const auto entities = world.GetAliveEntities();
    for (Entity e : entities) {
        if (!world.IsAlive(e)) continue;
        // 仅从根节点向下递归更新，保证父节点矩阵先于子节点就绪
        if (world.GetParent(e).IsNull()) {
            UpdateSubtree(world, e, Mat4(1.0f));
        }
    }
}

Mat4 TransformSystem::ComputeWorldMatrix(const World& world, Entity entity) {
    if (!world.IsAlive(entity)) return Mat4(1.0f);
    const auto* tf = world.GetComponent<TransformComponent>(entity);
    if (!tf) return Mat4(1.0f);

    Mat4 result = tf->GetLocalMatrix();
    Entity parent = world.GetParent(entity);
    std::size_t guard = 0;
    while (world.IsAlive(parent) && guard++ < 1024) {
        if (const auto* ptf = world.GetComponent<TransformComponent>(parent)) {
            result = ptf->GetLocalMatrix() * result;
        }
        parent = world.GetParent(parent);
    }
    return result;
}

bool TransformSystem::DecomposeMatrix(const Mat4& matrix, Vec3& outPos, Quat& outRot, Vec3& outScale) {
    Vec3 skew{0.0f};
    Vec4 perspective{0.0f};
    Quat orientation{1.0f, 0.0f, 0.0f, 0.0f};
    const bool ok = glm::decompose(matrix, outScale, orientation, outPos, skew, perspective);
    if (!ok) return false;
    outRot = glm::normalize(orientation);
    return true;
}

} // namespace vipterra
