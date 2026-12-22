#version 450
// =============================================================================
// skybox.frag
// 用途：采样烘焙后的 Poly Haven HDR 环境立方体贴图
// =============================================================================

layout(location = 0) in vec3 inDir;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform SkyboxUBO {
    mat4 viewNoTranslation;
    mat4 proj;
    vec4 params; // x = exposure, y = envRotationRad
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform textureCube uEnvCube;

vec3 RotateY(vec3 v, float rad) {
    float c = cos(rad);
    float s = sin(rad);
    return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

void main() {
    vec3 dir = RotateY(normalize(inDir), ubo.params.y);
    vec3 color = texture(samplerCube(uEnvCube, uLinearSampler), dir).rgb * ubo.params.x;
    outColor = vec4(color, 1.0);
}
