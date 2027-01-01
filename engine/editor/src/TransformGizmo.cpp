/**
 * @file TransformGizmo.cpp
 * @brief 内置 3D 变换 Gizmo 绘制、精确射线拾取与交互拖拽实现
 */

#include "vipterra/editor/TransformGizmo.h"

#include <algorithm>
#include <cmath>

namespace vipterra::editor {

namespace {

/// 计算射线与有限线段 [a, b] 的最短距离（用于 Translate/Scale 轴拾取）
float RaySegmentDistance(const Ray& ray, const Vec3& a, const Vec3& b, float& outSegT) {
    const Vec3 d1 = ray.direction;
    const Vec3 d2 = b - a;
    const Vec3 r = ray.origin - a;
    const float a1 = glm::dot(d1, d1);
    const float e = glm::dot(d2, d2);
    const float f = glm::dot(d2, r);
    float s = 0.0f, t = 0.0f;

    if (e <= 1e-6f) {
        t = 0.0f;
        s = std::max(0.0f, -glm::dot(d1, r) / std::max(a1, 1e-6f));
    } else {
        const float c = glm::dot(d1, r);
        const float b1 = glm::dot(d1, d2);
        const float denom = a1 * e - b1 * b1;
        // 射线与线段近似平行时退化比较两个端点距离，防止除以接近零的分母
        if (denom <= 1e-6f * a1 * e) {
            const float invA = 1.0f / std::max(a1, 1e-6f);
            const float s0 = std::max(0.0f, -glm::dot(d1, ray.origin - a) * invA);
            const float s1 = std::max(0.0f, -glm::dot(d1, ray.origin - b) * invA);
            const float d0 = glm::length((ray.origin + d1 * s0) - a);
            const float d1p = glm::length((ray.origin + d1 * s1) - b);
            outSegT = (d0 <= d1p) ? 0.0f : 1.0f;
            return std::min(d0, d1p);
        }
        s = std::max(0.0f, (b1 * f - c * e) / denom);
        t = (b1 * s + f) / e;
        t = std::clamp(t, 0.0f, 1.0f);
        s = std::max(0.0f, (b1 * t - c) / std::max(a1, 1e-6f));
    }
    outSegT = t;
    const Vec3 c1 = ray.origin + d1 * s;
    const Vec3 c2 = a + d2 * t;
    return glm::length(c1 - c2);
}

/// 射线与平面求交
bool RayPlaneIntersect(const Ray& ray, const Vec3& planePoint, const Vec3& planeNormal, Vec3& outHit) {
    const float denom = glm::dot(ray.direction, planeNormal);
    if (std::fabs(denom) < 1e-5f) return false;
    const float t = glm::dot(planePoint - ray.origin, planeNormal) / denom;
    if (t < 0.0f) return false;
    outHit = ray.origin + ray.direction * t;
    return true;
}

Quat SafeNormalizeQuat(const Quat& q) {
    const float len2 = glm::dot(q, q);
    if (!std::isfinite(len2) || len2 <= 1e-12f) {
        return Quat(1.0f, 0.0f, 0.0f, 0.0f);
    }
    return q * (1.0f / std::sqrt(len2));
}

Mat3 ExtractOrthonormalBasis(const Mat4& m) {
    Vec3 x(m[0]);
    Vec3 y(m[1]);
    Vec3 z(m[2]);
    x = glm::length2(x) > 1e-10f ? glm::normalize(x) : Vec3(1.0f, 0.0f, 0.0f);
    y = y - x * glm::dot(y, x);
    y = glm::length2(y) > 1e-10f ? glm::normalize(y) : (std::fabs(x.y) < 0.9f ? glm::normalize(glm::cross(Vec3(0, 1, 0), x)) : glm::normalize(glm::cross(Vec3(1, 0, 0), x)));
    z = glm::cross(x, y);
    if (glm::dot(Vec3(m[2]), z) < 0.0f) z = -z;
    return Mat3(x, y, z);
}

Quat ExtractParentWorldRotation(const Mat4& parentWorld) {
    return SafeNormalizeQuat(glm::quat_cast(ExtractOrthonormalBasis(parentWorld)));
}

Vec3 GetWorldOrigin(const TransformComponent& tf, const Mat4& parentWorld) {
    return Vec3(parentWorld * Vec4(tf.position, 1.0f));
}

Vec3 GetAxisDir(const TransformComponent& tf, const Mat4& parentWorld, GizmoSpace space, GizmoAxis axis) {
    Vec3 local(1, 0, 0);
    if (axis == GizmoAxis::Y) local = Vec3(0, 1, 0);
    else if (axis == GizmoAxis::Z) local = Vec3(0, 0, 1);
    if (space != GizmoSpace::Local) return local;
    const Quat worldRot = SafeNormalizeQuat(ExtractParentWorldRotation(parentWorld) * SafeNormalizeQuat(tf.rotation));
    const Vec3 dir = worldRot * local;
    return glm::length2(dir) > 1e-12f ? glm::normalize(dir) : local;
}

float SnapValue(float value, float step) {
    if (step <= 1e-5f) return value;
    return std::round(value / step) * step;
}

} // namespace

Ray TransformGizmo::BuildPickingRay(const Vec2& viewportUv, const Mat4& view, const Mat4& proj) {
    // 将 [0,1] 视口 UV 转换到 NVRHI Vulkan NDC [-1, 1]（顶部 v=0 对应 ndc.y=+1，depth [0, 1]）
    const Vec2 ndc(viewportUv.x * 2.0f - 1.0f, 1.0f - viewportUv.y * 2.0f);
    const Mat4 vp = proj * view;
    if (std::fabs(glm::determinant(vp)) < 1e-8f) {
        return Ray{};
    }
    const Mat4 invVP = glm::inverse(vp);

    Vec4 nearP = invVP * Vec4(ndc.x, ndc.y, 0.0f, 1.0f);
    Vec4 farP  = invVP * Vec4(ndc.x, ndc.y, 1.0f, 1.0f);
    if (std::fabs(nearP.w) < 1e-6f || std::fabs(farP.w) < 1e-6f) {
        return Ray{};
    }
    nearP /= nearP.w;
    farP  /= farP.w;

    const Vec3 diff = Vec3(farP) - Vec3(nearP);
    const float len2 = glm::length2(diff);
    if (!std::isfinite(len2) || len2 <= 1e-12f) {
        return Ray{};
    }

    Ray ray;
    ray.origin = Vec3(nearP);
    ray.direction = diff * (1.0f / std::sqrt(len2));
    return ray;
}

GizmoAxis TransformGizmo::PickAxis(const Ray& ray, const TransformComponent& tf, float gizmoRadius, const Mat4& parentWorld) const {
    const Vec3 origin = GetWorldOrigin(tf, parentWorld);
    const GizmoAxis axes[3] = { GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z };
    GizmoAxis bestAxis = GizmoAxis::None;
    float bestDist = gizmoRadius * 0.22f;

    if (m_mode == GizmoMode::Rotate) {
        // 旋转圆环拾取：求射线与各轴法平面的交点，检查交点到圆心距离是否靠近半径
        for (GizmoAxis a : axes) {
            const Vec3 n = GetAxisDir(tf, parentWorld, m_space, a);
            Vec3 hit;
            if (!RayPlaneIntersect(ray, origin, n, hit)) continue;
            const float radialErr = std::fabs(glm::length(hit - origin) - gizmoRadius * 0.85f);
            if (radialErr < bestDist) {
                bestDist = radialErr;
                bestAxis = a;
            }
        }
    } else {
        // 平移/缩放轴拾取：计算射线到 X/Y/Z 轴线段最短距离
        for (GizmoAxis a : axes) {
            const Vec3 dir = GetAxisDir(tf, parentWorld, m_space, a);
            float t = 0.0f;
            const float d = RaySegmentDistance(ray, origin + dir * 0.1f, origin + dir * gizmoRadius, t);
            if (d < bestDist) {
                bestDist = d;
                bestAxis = a;
            }
        }
    }
    return bestAxis;
}

void TransformGizmo::Draw(DebugDraw& debugDraw, const TransformComponent& tf, const Vec3& cameraPos, const Mat4& parentWorld) const {
    const Vec3 origin = GetWorldOrigin(tf, parentWorld);
    const float camDist = glm::length(cameraPos - origin);
    const float size = std::clamp(camDist * 0.18f, 0.55f, 4.0f);

    const Vec3 ax = GetAxisDir(tf, parentWorld, m_space, GizmoAxis::X);
    const Vec3 ay = GetAxisDir(tf, parentWorld, m_space, GizmoAxis::Y);
    const Vec3 az = GetAxisDir(tf, parentWorld, m_space, GizmoAxis::Z);

    auto pickColor = [&](GizmoAxis axis, const Vec4& base) {
        if (m_activeAxis == axis || m_hoveredAxis == axis) {
            return Vec4(1.0f, 0.92f, 0.25f, 1.0f); // 高亮选中/悬停轴为亮黄
        }
        return base;
    };

    const Vec4 colX = pickColor(GizmoAxis::X, Vec4(0.95f, 0.22f, 0.22f, 1.0f));
    const Vec4 colY = pickColor(GizmoAxis::Y, Vec4(0.22f, 0.92f, 0.30f, 1.0f));
    const Vec4 colZ = pickColor(GizmoAxis::Z, Vec4(0.25f, 0.52f, 0.98f, 1.0f));

    if (m_mode == GizmoMode::Translate) {
        debugDraw.AddLine(origin, origin + ax * size, colX, true);
        debugDraw.AddConeTip(origin + ax * size * 0.85f, ax, size * 0.22f, size * 0.06f, colX, 12, true);
        debugDraw.AddLine(origin, origin + ay * size, colY, true);
        debugDraw.AddConeTip(origin + ay * size * 0.85f, ay, size * 0.22f, size * 0.06f, colY, 12, true);
        debugDraw.AddLine(origin, origin + az * size, colZ, true);
        debugDraw.AddConeTip(origin + az * size * 0.85f, az, size * 0.22f, size * 0.06f, colZ, 12, true);
    } else if (m_mode == GizmoMode::Rotate) {
        const float r = size * 0.85f;
        debugDraw.AddCircle(origin, ay, az, r, colX, 48, true);
        debugDraw.AddCircle(origin, ax, az, r, colY, 48, true);
        debugDraw.AddCircle(origin, ax, ay, r, colZ, 48, true);
    } else {
        debugDraw.AddLine(origin, origin + ax * size, colX, true);
        debugDraw.AddBoxWireframe(glm::translate(Mat4(1.0f), origin + ax * size), Vec3(size * 0.06f), colX, true);
        debugDraw.AddLine(origin, origin + ay * size, colY, true);
        debugDraw.AddBoxWireframe(glm::translate(Mat4(1.0f), origin + ay * size), Vec3(size * 0.06f), colY, true);
        debugDraw.AddLine(origin, origin + az * size, colZ, true);
        debugDraw.AddBoxWireframe(glm::translate(Mat4(1.0f), origin + az * size), Vec3(size * 0.06f), colZ, true);
    }
}

bool TransformGizmo::UpdateInteraction(
    const Ray& ray,
    bool mouseDown,
    bool mouseJustPressed,
    bool mouseJustReleased,
    TransformComponent& tf,
    const Vec3& cameraPos,
    TransformComponent* outStartTransform,
    const Mat4& parentWorld
) {
    const Vec3 origin = GetWorldOrigin(tf, parentWorld);
    const float camDist = glm::length(cameraPos - origin);
    const float size = std::clamp(camDist * 0.18f, 0.55f, 4.0f);

    if (!m_dragging) {
        m_hoveredAxis = PickAxis(ray, tf, size, parentWorld);
        if (mouseJustPressed && m_hoveredAxis != GizmoAxis::None) {
            m_dragging = true;
            m_activeAxis = m_hoveredAxis;
            m_dragStartTransform = tf;
            if (outStartTransform) *outStartTransform = tf;

            const Vec3 axisDir = GetAxisDir(tf, parentWorld, m_space, m_activeAxis);
            if (m_mode == GizmoMode::Rotate) {
                m_dragPlaneNormal = axisDir;
            } else {
                const Vec3 camOffset = cameraPos - origin;
                Vec3 viewDir(0.0f, 0.0f, 1.0f);
                if (glm::length2(camOffset) > 1e-8f) {
                    viewDir = glm::normalize(camOffset);
                } else {
                    const Vec3 alt = (std::fabs(axisDir.y) < 0.9f) ? Vec3(0.0f, 1.0f, 0.0f) : Vec3(1.0f, 0.0f, 0.0f);
                    viewDir = glm::normalize(glm::cross(axisDir, alt));
                }
                const Vec3 side = glm::cross(axisDir, viewDir);
                m_dragPlaneNormal = glm::length2(side) > 1e-5f ? glm::normalize(glm::cross(side, axisDir)) : viewDir;
            }
            m_dragPlanePoint = origin;
            m_dragStartHitValid = RayPlaneIntersect(ray, m_dragPlanePoint, m_dragPlaneNormal, m_dragStartHit);
        }
        return false;
    }

    if (mouseDown && m_dragStartHitValid) {
        Vec3 currHit;
        if (RayPlaneIntersect(ray, m_dragPlanePoint, m_dragPlaneNormal, currHit)) {
            const Vec3 axisDir = GetAxisDir(m_dragStartTransform, parentWorld, m_space, m_activeAxis);
            if (m_mode == GizmoMode::Translate) {
                float delta = glm::dot(currHit - m_dragStartHit, axisDir);
                if (m_snapEnabled) delta = SnapValue(delta, m_translateSnap);
                const Vec3 worldNewOrigin = GetWorldOrigin(m_dragStartTransform, parentWorld) + axisDir * delta;
                if (std::fabs(glm::determinant(parentWorld)) > 1e-8f) {
                    tf.position = Vec3(glm::inverse(parentWorld) * Vec4(worldNewOrigin, 1.0f));
                } else {
                    tf.position = m_dragStartTransform.position + axisDir * delta;
                }
                tf.InvalidateLocalCache();
            } else if (m_mode == GizmoMode::Scale) {
                float delta = glm::dot(currHit - m_dragStartHit, axisDir);
                if (m_snapEnabled) delta = SnapValue(delta, m_scaleSnap);
                Vec3 localDelta(0.0f);
                if (m_activeAxis == GizmoAxis::X) localDelta.x = delta;
                else if (m_activeAxis == GizmoAxis::Y) localDelta.y = delta;
                else if (m_activeAxis == GizmoAxis::Z) localDelta.z = delta;
                tf.scale = glm::max(m_dragStartTransform.scale + localDelta, Vec3(0.05f));
                tf.InvalidateLocalCache();
            } else if (m_mode == GizmoMode::Rotate) {
                const Vec3 d0 = m_dragStartHit - m_dragPlanePoint;
                const Vec3 d1 = currHit - m_dragPlanePoint;
                if (glm::length2(d0) > 1e-8f && glm::length2(d1) > 1e-8f) {
                    const Vec3 v0 = glm::normalize(d0);
                    const Vec3 v1 = glm::normalize(d1);
                    float angle = std::atan2(glm::dot(glm::cross(v0, v1), axisDir), glm::dot(v0, v1));
                    if (m_snapEnabled) {
                        angle = glm::radians(SnapValue(glm::degrees(angle), m_rotateSnapDeg));
                    }
                    const Quat parentRot = ExtractParentWorldRotation(parentWorld);
                    const Quat invParentRot = glm::conjugate(parentRot);
                    const Quat startLocalRot = SafeNormalizeQuat(m_dragStartTransform.rotation);
                    const Quat startWorldRot = SafeNormalizeQuat(parentRot * startLocalRot);
                    const Quat deltaQ = glm::angleAxis(angle, axisDir);
                    tf.rotation = SafeNormalizeQuat(invParentRot * deltaQ * startWorldRot);
                    tf.InvalidateLocalCache();
                }
            }
        }
    }

    if (mouseJustReleased || !mouseDown) {
        m_dragging = false;
        m_dragStartHitValid = false;
        m_activeAxis = GizmoAxis::None;
        return true;
    }
    return false;
}

void TransformGizmo::ApplyDelta(TransformComponent& tf, GizmoMode mode, GizmoSpace space, const Vec3& delta, const Mat4& parentWorld) {
    const Quat parentRot = ExtractParentWorldRotation(parentWorld);
    const Quat invParentRot = glm::conjugate(parentRot);
    const Quat localRot = SafeNormalizeQuat(tf.rotation);
    if (mode == GizmoMode::Translate) {
        const Vec3 worldDelta = (space == GizmoSpace::Local)
            ? (SafeNormalizeQuat(parentRot * localRot) * delta)
            : delta;
        const Vec3 worldNewOrigin = GetWorldOrigin(tf, parentWorld) + worldDelta;
        if (std::fabs(glm::determinant(parentWorld)) > 1e-8f) {
            tf.position = Vec3(glm::inverse(parentWorld) * Vec4(worldNewOrigin, 1.0f));
        } else {
            tf.position += worldDelta;
        }
    } else if (mode == GizmoMode::Rotate) {
        const Quat qDelta = SafeNormalizeQuat(glm::quat(glm::radians(delta)));
        const Quat worldRot = SafeNormalizeQuat(parentRot * localRot);
        const Quat nextWorldRot = (space == GizmoSpace::Local)
            ? SafeNormalizeQuat(worldRot * qDelta)
            : SafeNormalizeQuat(qDelta * worldRot);
        tf.rotation = SafeNormalizeQuat(invParentRot * nextWorldRot);
    } else {
        tf.scale = glm::max(tf.scale + delta, Vec3(0.01f));
    }
    tf.InvalidateLocalCache();
}

} // namespace vipterra::editor
