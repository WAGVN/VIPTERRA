#version 450
// =============================================================================
// debug_line.vert
// 用途：3D 调试线条、网格地板、碰撞体线框与内置变换 Gizmo 顶点着色器
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec4 inColor;

layout(set = 0, binding = 0) uniform DebugUBO {
    mat4 viewProj;
} ubo;

layout(location = 0) out vec4 outColor;

void main() {
    outColor = inColor;
    gl_Position = ubo.viewProj * vec4(inPos, 1.0);
}
