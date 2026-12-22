#version 450
// =============================================================================
// skybox.vert
// 用途：天空盒顶点着色器（移除平移分量，并将深度锁定在远平面 z=w）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 0) out vec3 outDir;

layout(set = 0, binding = 0) uniform SkyboxUBO {
    mat4 viewNoTranslation;
    mat4 proj;
    vec4 params;
    vec4 sunDir;
    vec4 zenithColor;
    vec4 horizonColor;
    vec4 groundColor;
    vec4 sunColor;
} ubo;

void main() {
    outDir = inPos;
    vec4 clipPos = ubo.proj * ubo.viewNoTranslation * vec4(inPos, 1.0);
    // 将深度置为 w，经透视除法后 depth = 1.0，仅填充未被几何体遮挡的背景像素
    gl_Position = vec4(clipPos.xy, clipPos.w, clipPos.w);
}
