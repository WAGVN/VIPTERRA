#pragma once
/**
 * @file DebugDraw.h
 * @brief 3D 调试线条与内置变换 Gizmo 几何批次收集器
 * @details 支持深度测试与穿透叠加两套队列（Gizmo 穿透显示确保任何角度都清晰可操控）
 */

#include "vipterra/core/Types.h"

#include <vector>

namespace vipterra {

struct DebugVertex {
    Vec3 position{0.0f};
    Vec4 color{1.0f};
};

class DebugDraw {
public:
    void Clear() {
        m_depthLines.clear();
        m_overlayLines.clear();
    }

    void AddLine(const Vec3& a, const Vec3& b, const Vec4& color, bool overlay = false) {
        auto& target = overlay ? m_overlayLines : m_depthLines;
        target.push_back({a, color});
        target.push_back({b, color});
    }

    void AddBoxWireframe(const Mat4& worldMatrix, const Vec3& halfExtents, const Vec4& color, bool overlay = false);
    void AddSphereWireframe(const Vec3& center, float radius, const Vec4& color, int segments = 24, bool overlay = false);
    void AddCircle(const Vec3& center, const Vec3& axisU, const Vec3& axisV, float radius, const Vec4& color, int segments = 48, bool overlay = true);
    void AddConeTip(const Vec3& base, const Vec3& dir, float length, float radius, const Vec4& color, int segments = 12, bool overlay = true);
    void AddGrid(float halfSize = 20.0f, float step = 1.0f);

    const std::vector<DebugVertex>& GetDepthLines() const noexcept { return m_depthLines; }
    const std::vector<DebugVertex>& GetOverlayLines() const noexcept { return m_overlayLines; }

    bool Empty() const noexcept { return m_depthLines.empty() && m_overlayLines.empty(); }

private:
    std::vector<DebugVertex> m_depthLines;
    std::vector<DebugVertex> m_overlayLines;
};

} // namespace vipterra
