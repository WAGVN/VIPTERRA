#pragma once
/**
 * @file TransformGizmo.h
 * @brief 编辑器内置 3D 变换 Gizmo（平移 / 旋转 / 缩放 + 射线拾取 + 坐标系切换 + 吸附）
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"
#include "vipterra/renderer/DebugDraw.h"

namespace vipterra::editor {

enum class GizmoMode : std::uint8_t {
    Translate = 0,
    Rotate    = 1,
    Scale     = 2
};

enum class GizmoSpace : std::uint8_t {
    World = 0,
    Local = 1
};

enum class GizmoAxis : std::uint8_t {
    None = 0,
    X    = 1,
    Y    = 2,
    Z    = 3
};

struct Ray {
    Vec3 origin{0.0f};
    Vec3 direction{0.0f, 0.0f, -1.0f};
};

class TransformGizmo {
public:
    void SetMode(GizmoMode mode) noexcept { m_mode = mode; }
    GizmoMode GetMode() const noexcept { return m_mode; }

    void SetSpace(GizmoSpace space) noexcept { m_space = space; }
    GizmoSpace GetSpace() const noexcept { return m_space; }

    void SetSnapEnabled(bool enabled) noexcept { m_snapEnabled = enabled; }
    bool IsSnapEnabled() const noexcept { return m_snapEnabled; }
    void SetTranslateSnap(float value) noexcept { m_translateSnap = value; }
    void SetRotateSnapDeg(float value) noexcept { m_rotateSnapDeg = value; }
    void SetScaleSnap(float value) noexcept { m_scaleSnap = value; }

    GizmoAxis GetActiveAxis() const noexcept { return m_activeAxis; }
    GizmoAxis GetHoveredAxis() const noexcept { return m_hoveredAxis; }
    bool IsDragging() const noexcept { return m_dragging; }

    /// 根据视口归一化坐标 [0,1] 与相机矩阵生成世界空间射线
    static Ray BuildPickingRay(const Vec2& viewportUv, const Mat4& view, const Mat4& proj);

    /// 检测射线命中的 Gizmo 轴（X / Y / Z / None）
    GizmoAxis PickAxis(const Ray& ray, const TransformComponent& tf, float gizmoRadius = 1.15f,
                       const Mat4& parentWorld = Mat4(1.0f)) const;

    /// 将当前 Gizmo 可视化手柄绘制到 DebugDraw 穿透层
    void Draw(DebugDraw& debugDraw, const TransformComponent& tf, const Vec3& cameraPos,
              const Mat4& parentWorld = Mat4(1.0f)) const;

    /// 在鼠标按下/拖拽/松开时交互式修改目标实体变换；当一次拖拽结束时返回 true
    bool UpdateInteraction(
        const Ray& ray,
        bool mouseDown,
        bool mouseJustPressed,
        bool mouseJustReleased,
        TransformComponent& tf,
        const Vec3& cameraPos,
        TransformComponent* outStartTransform = nullptr,
        const Mat4& parentWorld = Mat4(1.0f)
    );

    /// 程序化直接施加增量变换（供 AI JSON-RPC gizmo.apply_delta 与单元测试调用）
    static void ApplyDelta(TransformComponent& tf, GizmoMode mode, GizmoSpace space, const Vec3& delta,
                           const Mat4& parentWorld = Mat4(1.0f));

private:
    GizmoMode m_mode = GizmoMode::Translate;
    GizmoSpace m_space = GizmoSpace::World;
    GizmoAxis m_hoveredAxis = GizmoAxis::None;
    GizmoAxis m_activeAxis = GizmoAxis::None;

    bool m_snapEnabled = false;
    float m_translateSnap = 0.25f;
    float m_rotateSnapDeg = 15.0f;
    float m_scaleSnap = 0.1f;

    bool m_dragging = false;
    bool m_dragStartHitValid = false;
    Vec3 m_dragPlanePoint{0.0f};
    Vec3 m_dragPlaneNormal{0.0f, 1.0f, 0.0f};
    Vec3 m_dragStartHit{0.0f};
    TransformComponent m_dragStartTransform{};
};

} // namespace vipterra::editor
