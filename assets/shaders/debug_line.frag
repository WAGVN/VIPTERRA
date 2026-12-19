#version 450
// =============================================================================
// debug_line.frag
// 用途：直接输出线性顶点颜色（用于 DebugDraw 与 Gizmo）
// =============================================================================

layout(location = 0) in vec4 inColor;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = inColor;
}
