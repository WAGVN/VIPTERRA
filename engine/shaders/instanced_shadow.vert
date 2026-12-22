#version 450
// =============================================================================
// instanced_shadow.vert
// 用途：GPU 硬件实例化网格级联阴影深度渲染顶点着色器
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

layout(location = 7)  in vec4 inInstCol0;
layout(location = 8)  in vec4 inInstCol1;
layout(location = 9)  in vec4 inInstCol2;
layout(location = 10) in vec4 inInstCol3;
layout(location = 11) in vec4 inInstColor;

layout(set = 0, binding = 0) uniform ShadowUBO {
    mat4 lightViewProj;
    mat4 model;
} ubo;

void main() {
    mat4 instMat = mat4(inInstCol0, inInstCol1, inInstCol2, inInstCol3);
    vec4 worldPos = ubo.model * (instMat * vec4(inPos, 1.0));
    gl_Position = ubo.lightViewProj * worldPos;
}
