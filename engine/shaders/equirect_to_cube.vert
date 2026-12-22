#version 450
// =============================================================================
// equirect_to_cube.vert
// 用途：将等距柱状投影 HDRI 转换为立方体贴图的通用立方体顶点着色器
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 0) out vec3 outLocalDir;

layout(set = 0, binding = 0) uniform CubePassUBO {
    mat4 viewProj;
    vec4 params; // x = roughness 或 exposure
} ubo;

void main() {
    outLocalDir = inPos;
    gl_Position = ubo.viewProj * vec4(inPos, 1.0);
}
