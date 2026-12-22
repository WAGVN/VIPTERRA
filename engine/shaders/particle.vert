#version 450
// =============================================================================
// particle.vert
// 用途：GPU 公告牌粒子渲染顶点着色器（接收 CPU 已对齐相机朝向的世界四边形顶点）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(set = 0, binding = 0) uniform ParticleUBO {
    mat4 viewProj;
    vec4 params; // x = hasTexture
} ubo;

layout(location = 0) out vec2 outUV;
layout(location = 1) out vec4 outColor;

void main() {
    outUV = inUV;
    outColor = inColor;
    gl_Position = ubo.viewProj * vec4(inPos, 1.0);
}
