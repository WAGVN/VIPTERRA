/**
 * @file DebugDraw.cpp
 * @brief 3D 调试线条、网格、包围框与 Gizmo 辅助几何绘制实现
 */

#include "vipterra/renderer/DebugDraw.h"

#include <glm/gtc/constants.hpp>
#include <cmath>

namespace vipterra {

void DebugDraw::AddBoxWireframe(const Mat4& worldMatrix, const Vec3& halfExtents, const Vec4& color, bool overlay) {
    const Vec3 corners[8] = {
        {-halfExtents.x, -halfExtents.y, -halfExtents.z},
        { halfExtents.x, -halfExtents.y, -halfExtents.z},
        { halfExtents.x,  halfExtents.y, -halfExtents.z},
        {-halfExtents.x,  halfExtents.y, -halfExtents.z},
        {-halfExtents.x, -halfExtents.y,  halfExtents.z},
        { halfExtents.x, -halfExtents.y,  halfExtents.z},
        { halfExtents.x,  halfExtents.y,  halfExtents.z},
        {-halfExtents.x,  halfExtents.y,  halfExtents.z}
    };
    Vec3 w[8];
    for (int i = 0; i < 8; ++i) {
        w[i] = Vec3(worldMatrix * Vec4(corners[i], 1.0f));
    }
    static const int kEdges[12][2] = {
        {0,1},{1,2},{2,3},{3,0},
        {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };
    for (const auto& e : kEdges) {
        AddLine(w[e[0]], w[e[1]], color, overlay);
    }
}

void DebugDraw::AddSphereWireframe(const Vec3& center, float radius, const Vec4& color, int segments, bool overlay) {
    AddCircle(center, Vec3(1, 0, 0), Vec3(0, 1, 0), radius, color, segments, overlay);
    AddCircle(center, Vec3(1, 0, 0), Vec3(0, 0, 1), radius, color, segments, overlay);
    AddCircle(center, Vec3(0, 1, 0), Vec3(0, 0, 1), radius, color, segments, overlay);
}

void DebugDraw::AddCircle(const Vec3& center, const Vec3& axisU, const Vec3& axisV, float radius, const Vec4& color, int segments, bool overlay) {
    if (segments < 6) segments = 6;
    const float uLen2 = glm::dot(axisU, axisU);
    const float vLen2 = glm::dot(axisV, axisV);
    if (uLen2 < 1e-12f || vLen2 < 1e-12f || std::fabs(radius) < 1e-6f) return;
    const Vec3 u = (axisU / std::sqrt(uLen2)) * radius;
    const Vec3 v = (axisV / std::sqrt(vLen2)) * radius;
    Vec3 prev = center + u;
    for (int i = 1; i <= segments; ++i) {
        const float angle = (static_cast<float>(i) / static_cast<float>(segments)) * glm::two_pi<float>();
        const Vec3 curr = center + u * std::cos(angle) + v * std::sin(angle);
        AddLine(prev, curr, color, overlay);
        prev = curr;
    }
}

void DebugDraw::AddConeTip(const Vec3& base, const Vec3& dir, float length, float radius, const Vec4& color, int segments, bool overlay) {
    if (segments < 3) segments = 3;
    const float dLen2 = glm::dot(dir, dir);
    if (dLen2 < 1e-12f) return;
    const Vec3 d = dir / std::sqrt(dLen2);
    const Vec3 ref = (std::fabs(d.y) < 0.99f) ? Vec3(0, 1, 0) : Vec3(1, 0, 0);
    const Vec3 uDir = glm::normalize(glm::cross(d, ref));
    const Vec3 vDir = glm::normalize(glm::cross(d, uDir));
    const Vec3 u = uDir * radius;
    const Vec3 v = vDir * radius;
    const Vec3 tip = base + d * length;

    Vec3 prev = base + u;
    for (int i = 1; i <= segments; ++i) {
        const float angle = (static_cast<float>(i) / static_cast<float>(segments)) * glm::two_pi<float>();
        const Vec3 curr = base + u * std::cos(angle) + v * std::sin(angle);
        AddLine(prev, curr, color, overlay);
        AddLine(curr, tip, color, overlay);
        prev = curr;
    }
}

void DebugDraw::AddGrid(float halfSize, float step) {
    if (halfSize <= 0.0f || step <= 1e-4f) return;
    const Vec4 minorColor(0.28f, 0.30f, 0.34f, 0.7f);
    const Vec4 majorColorX(0.75f, 0.25f, 0.25f, 0.9f);
    const Vec4 majorColorZ(0.25f, 0.35f, 0.85f, 0.9f);

    const int count = std::min(1024, static_cast<int>(halfSize / step));
    for (int i = -count; i <= count; ++i) {
        const float coord = static_cast<float>(i) * step;
        if (i == 0) {
            AddLine(Vec3(-halfSize, 0.0f, 0.0f), Vec3(halfSize, 0.0f, 0.0f), majorColorX, false);
            AddLine(Vec3(0.0f, 0.0f, -halfSize), Vec3(0.0f, 0.0f, halfSize), majorColorZ, false);
        } else {
            AddLine(Vec3(coord, 0.0f, -halfSize), Vec3(coord, 0.0f, halfSize), minorColor, false);
            AddLine(Vec3(-halfSize, 0.0f, coord), Vec3(halfSize, 0.0f, coord), minorColor, false);
        }
    }
}

} // namespace vipterra
