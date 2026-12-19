#version 450
// =============================================================================
// depth_normal.vert
// 用途：Depth-Normal Prepass，输出视图空间法线与深度，供高质量 SSAO 使用
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;

layout(set = 0, binding = 0) uniform DepthNormalUBO {
    mat4 model;
    mat4 view;
    mat4 proj;
    mat4 normalView; // inverse(transpose(view * model))
} ubo;

layout(location = 0) out vec3 outViewNormal;

void main() {
    vec4 viewPos = ubo.view * ubo.model * vec4(inPos, 1.0);
    outViewNormal = normalize(mat3(ubo.normalView) * inNormal);
    gl_Position = ubo.proj * viewPos;
}
