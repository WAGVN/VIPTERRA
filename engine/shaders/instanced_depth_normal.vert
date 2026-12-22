#version 450
// =============================================================================
// instanced_depth_normal.vert
// 用途：GPU 硬件实例化网格 Depth-Normal Prepass 顶点着色器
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

layout(set = 0, binding = 0) uniform DepthNormalUBO {
    mat4 model;
    mat4 view;
    mat4 proj;
    mat4 normalView;
} ubo;

layout(location = 0) out vec3 outViewNormal;

void main() {
    mat4 instMat = mat4(inInstCol0, inInstCol1, inInstCol2, inInstCol3);
    mat4 fullModel = ubo.model * instMat;
    mat3 mvRot = mat3(ubo.view * fullModel);
    vec4 viewPos = ubo.view * fullModel * vec4(inPos, 1.0);
    outViewNormal = normalize(transpose(inverse(mvRot)) * inNormal);
    gl_Position = ubo.proj * viewPos;
}
