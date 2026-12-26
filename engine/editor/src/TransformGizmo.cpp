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
        if (denom != 0.0f) s = std::max(0.0f, (b1 * f - c * e) / denom);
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

Vec3 GetAxisDir(const TransformComponent& tf, GizmoSpace space, GizmoAxis axis) {
    Vec3 local(1, 0, 0);
    if (axis == GizmoAxis::Y) local = Vec3(0, 1, 0);
    else if (axis == GizmoAxis::Z) local = Vec3(0, 0, 1);
    return (space == GizmoSpace::Local) ? glm::normalize(tf.rotation * local) : local;
}

float SnapValue(float value, float step) {
    if (step <= 1e-5f) return value;
    return std::round(value / step) * step;
}

} // namespace

Ray TransformGizmo::BuildPickingRay(const Vec2& viewportUv, const Mat4& view, const Mat4& proj) {
    // 将 [0,1] 视口 UV 转换到 NVRHI Vulkan NDC [-1, 1]（顶部 v=0 对应 ndc.y=+1，depth [0, 1]）
    const Vec2 ndc(viewportUv.x * 2.0f - 1.0f, 1.0f - viewportUv.y * 2.0f);
    const Mat4 invVP = glm::inverse(proj * view);

    Vec4 nearP = invVP * Vec4(ndc.x, ndc.y, 0.0f, 1.0f);
    Vec4 farP  = invVP * Vec4(ndc.x, ndc.y, 1.0f, 1.0f);
    nearP /= std::max(nearP.w, 1e-6f);
    farP  /= std::max(farP.w, 1e-6f);

    Ray ray;
    ray.origin = Vec3(nearP);
    ray.direction = glm::normalize(Vec3(farP) - Vec3(nearP));
    return ray;
}

GizmoAxis TransformGizmo::PickAxis(const Ray& ray, const TransformComponent& tf, float gizmoRadius) const {
    const Vec3 origin = tf.GetWorldPosition();
    const GizmoAxis axes[3] = { GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z };
    GizmoAxis bestAxis = GizmoAxis::None;
    float bestDist = gizmoRadius * 0.22f;

    if (m_mode == GizmoMode::Rotate) {
        // 旋转圆环拾取：求射线与各轴法平面的交点，检查交点到圆心距离是否靠近半径
        for (GizmoAxis a : axes) {
            const Vec3 n = GetAxisDir(tf, m_space, a);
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
            const Vec3 dir = GetAxisDir(tf, m_space, a);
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

void TransformGizmo::Draw(DebugDraw& debugDraw, const TransformComponent& tf, const Vec3& cameraPos) const {
    const Vec3 origin = tf.GetWorldPosition();
    const float camDist = glm::length(cameraPos - origin);
    const float size = std::clamp(camDist * 0.18f, 0.55f, 4.0f);

    const Vec3 ax = GetAxisDir(tf, m_space, GizmoAxis::X);
    const Vec3 ay = GetAxisDir(tf, m_space, GizmoAxis::Y);
    const Vec3 az = GetAxisDir(tf, m_space, GizmoAxis::Z);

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
    TransformComponent* outStartTransform
) {
    const float camDist = glm::length(cameraPos - tf.GetWorldPosition());
    const float size = std::clamp(camDist * 0.18f, 0.55f, 4.0f);

    if (!m_dragging) {
        m_hoveredAxis = PickAxis(ray, tf, size);
        if (mouseJustPressed && m_hoveredAxis != GizmoAxis::None) {
            m_dragging = true;
            m_activeAxis = m_hoveredAxis;
            m_dragStartTransform = tf;
            if (outStartTransform) *outStartTransform = tf;

            const Vec3 origin = tf.GetWorldPosition();
            const Vec3 axisDir = GetAxisDir(tf, m_space, m_activeAxis);
            if (m_mode == GizmoMode::Rotate) {
                m_dragPlaneNormal = axisDir;
            } else {
                const Vec3 viewDir = glm::normalize(cameraPos - origin);
                const Vec3 side = glm::cross(axisDir, viewDir);
                m_dragPlaneNormal = glm::length2(side) > 1e-5f ? glm::normalize(glm::cross(side, axisDir)) : viewDir;
            }
            m_dragPlanePoint = origin;
            RayPlaneIntersect(ray, m_dragPlanePoint, m_dragPlaneNormal, m_dragStartHit);
        }
        return false;
    }

    if (mouseDown) {
        Vec3 currHit;
        if (RayPlaneIntersect(ray, m_dragPlanePoint, m_dragPlaneNormal, currHit)) {
            const Vec3 axisDir = GetAxisDir(m_dragStartTransform, m_space, m_activeAxis);
            if (m_mode == GizmoMode::Translate) {
                float delta = glm::dot(currHit - m_dragStartHit, axisDir);
                if (m_snapEnabled) delta = SnapValue(delta, m_translateSnap);
                tf.position = m_dragStartTransform.position + axisDir * delta;
                tf.dirty = true;
            } else if (m_mode == GizmoMode::Scale) {
                float delta = glm::dot(currHit - m_dragStartHit, axisDir);
                if (m_snapEnabled) delta = SnapValue(delta, m_scaleSnap);
                Vec3 localDelta(0.0f);
                if (m_activeAxis == GizmoAxis::X) localDelta.x = delta;
                else if (m_activeAxis == GizmoAxis::Y) localDelta.y = delta;
                else if (m_activeAxis == GizmoAxis::Z) localDelta.z = delta;
                tf.scale = glm::max(m_dragStartTransform.scale + localDelta, Vec3(0.05f));
                tf.dirty = true;
            } else if (m_mode == GizmoMode::Rotate) {
                const Vec3 v0 = glm::normalize(m_dragStartHit - m_dragPlanePoint);
                const Vec3 v1 = glm::normalize(currHit - m_dragPlanePoint);
                float angle = std::atan2(glm::dot(glm::cross(v0, v1), axisDir), glm::dot(v0, v1));
                if (m_snapEnabled) {
                    angle = glm::radians(SnapValue(glm::degrees(angle), m_rotateSnapDeg));
                }
                const Quat deltaQ = glm::angleAxis(angle, axisDir);
                tf.rotation = glm::normalize(deltaQ * m_dragStartTransform.rotation);
                tf.dirty = true;
            }
        }
    }

    if (mouseJustReleased || !mouseDown) {
        m_dragging = false;
        m_activeAxis = GizmoAxis::None;
        return true;
    }
    return false;
}

void TransformGizmo::ApplyDelta(TransformComponent& tf, GizmoMode mode, GizmoSpace space, const Vec3& delta) {
    if (mode == GizmoMode::Translate) {
        tf.position += (space == GizmoSpace::Local) ? (tf.rotation * delta) : delta;
    } else if (mode == GizmoMode::Rotate) {
        const Quat qDelta = glm::quat(glm::radians(delta));
        tf.rotation = (space == GizmoSpace::Local)
            ? glm::normalize(tf.rotation * qDelta)
            : glm::normalize(qDelta * tf.rotation);
    } else {
        tf.scale = glm::max(tf.scale + delta, Vec3(0.01f));
    }
    tf.dirty = true;
}

} // namespace vipterra::editor
