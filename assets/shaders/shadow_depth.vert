#version 450
// =============================================================================
// shadow_depth.vert
// 用途：方向光阴影贴图深度渲染 Pass
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;

layout(set = 0, binding = 0) uniform ShadowUBO {
    mat4 lightViewProj;
    mat4 model;
} ubo;

void main() {
    gl_Position = ubo.lightViewProj * ubo.model * vec4(inPos, 1.0);
}
