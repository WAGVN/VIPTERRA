#version 450
// =============================================================================
// depth_normal.frag
// 用途：写入归一化视图空间法线（RGBA16F）
// =============================================================================

layout(location = 0) in vec3 inViewNormal;
layout(location = 0) out vec4 outNormal;

void main() {
    outNormal = vec4(normalize(inViewNormal), 1.0);
}
