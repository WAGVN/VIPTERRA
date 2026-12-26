#version 450
// =============================================================================
// depth_normal.frag
// 用途：写入编码后的归一化视图空间法线（R10G10B10A2_UNORM，[0, 1] 映射 [-1, 1]）
// =============================================================================

layout(location = 0) in vec3 inViewNormal;
layout(location = 0) out vec4 outNormal;

void main() {
    outNormal = vec4(normalize(inViewNormal) * 0.5 + 0.5, 1.0);
}
