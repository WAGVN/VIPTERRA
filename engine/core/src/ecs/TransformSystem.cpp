/**
 * @file TransformSystem.cpp
 * @brief 增量层级世界变换矩阵计算与矩阵分解实现
 */

#include "vipterra/ecs/TransformSystem.h"

namespace vipterra {

namespace {
void UpdateSubtreeRecursive(
    World& world,
    ComponentPool<TransformComponent>* tfPool,
    const ComponentPool<HierarchyComponent>* hierPool,
    Entity entity,
    const Mat4& parentWorld,
    bool parentChanged,
    std::size_t depth = 0
) {
    if (depth >= 1024) return;
    TransformComponent* tf = tfPool->Get(entity);
    const Mat4* nextParentWorld = &parentWorld;
    bool nextChanged = parentChanged;
    if (tf) {
        const bool localChanged = tf->RefreshLocalCache();
        const bool needWrite = parentChanged || localChanged || tf->dirty;
        if (needWrite) {
            tf->worldMatrix = parentWorld * tf->cachedLocalMatrix;
            tf->dirty = false;
        }
        nextParentWorld = &tf->worldMatrix;
        nextChanged = needWrite;
    }

    const HierarchyComponent* hier = hierPool ? hierPool->Get(entity) : nullptr;
    if (!hier || hier->children.empty()) return;

    for (Entity child : hier->children) {
        if (world.IsAlive(child)) {
            UpdateSubtreeRecursive(world, tfPool, hierPool, child, *nextParentWorld, nextChanged, depth + 1);
        }
    }
}

bool HasAliveTransformAncestor(
    const World& world,
    const ComponentPool<TransformComponent>* tfPool,
    const ComponentPool<HierarchyComponent>* hierPool,
    const HierarchyComponent* hier
) {
    if (!hier || !hierPool) return false;
    Entity cur = hier->parent;
    std::size_t guard = 0;
    while (world.IsAlive(cur) && guard++ < 1024) {
        if (tfPool->Has(cur)) return true;
        const HierarchyComponent* pHier = hierPool->Get(cur);
        if (!pHier) break;
        cur = pHier->parent;
    }
    return false;
}
} // namespace

void TransformSystem::UpdateAll(World& world) {
    auto* tfPool = world.GetPool<TransformComponent>();
    if (!tfPool || tfPool->Size() == 0) return;

    const auto* hierPool = world.GetPool<HierarchyComponent>();
    auto& entities = tfPool->Entities();
    auto& transforms = tfPool->Data();
    const std::size_t count = entities.size();

    for (std::size_t i = 0; i < count; ++i) {
        const Entity e = entities[i];
        if (!world.IsAlive(e)) continue;

        const HierarchyComponent* hier = hierPool ? hierPool->Get(e) : nullptr;
        if (!hier) {
            // 孤立无层级根叶子：就地快路径，零父查找与函数递归
            TransformComponent& tf = transforms[i];
            if (tf.RefreshLocalCache() || tf.dirty) {
                tf.worldMatrix = tf.cachedLocalMatrix;
                tf.dirty = false;
            }
            continue;
        }

        // 若存在任何存活且含 TransformComponent 的祖先节点（含隔代），将由该祖先自顶向下统一递推
        if (HasAliveTransformAncestor(world, tfPool, hierPool, hier)) {
            continue;
        }

        if (hier->children.empty()) {
            TransformComponent& tf = transforms[i];
            if (tf.RefreshLocalCache() || tf.dirty) {
                tf.worldMatrix = tf.cachedLocalMatrix;
                tf.dirty = false;
            }
        } else {
            TransformComponent& tf = transforms[i];
            const bool changed = tf.RefreshLocalCache() || tf.dirty;
            if (changed) {
                tf.worldMatrix = tf.cachedLocalMatrix;
                tf.dirty = false;
            }
            for (Entity child : hier->children) {
                if (world.IsAlive(child)) {
                    UpdateSubtreeRecursive(world, tfPool, hierPool, child, tf.worldMatrix, changed, 1);
                }
            }
        }
    }
}

void TransformSystem::UpdateSubtree(World& world, Entity root) {
    if (!world.IsAlive(root)) return;
    auto* tfPool = world.GetPool<TransformComponent>();
    if (!tfPool) return;
    const auto* hierPool = world.GetPool<HierarchyComponent>();

    Mat4 parentWorld(1.0f);
    const Entity parent = world.GetParent(root);
    if (world.IsAlive(parent)) {
        parentWorld = ComputeWorldMatrix(world, parent);
    }
    UpdateSubtreeRecursive(world, tfPool, hierPool, root, parentWorld, true);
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
