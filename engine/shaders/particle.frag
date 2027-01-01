#version 450
// =============================================================================
// particle.frag
// 用途：公告牌粒子片元着色器（支持自定义序列帧图集或内置径向柔光粒子）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 1) in vec4 inColor;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform ParticleUBO {
    mat4 viewProj;
    vec4 params; // x = 0: 无贴图粒子, 1: 贴图粒子/拖尾, 2: 无贴图刀光丝带拖尾
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uParticleTex;

void main() {
    vec4 texCol = vec4(1.0);
    if (ubo.params.x > 1.5) {
        // 无贴图丝带拖尾：横向软边、纵向保持平滑衰减
        float edgeDist = abs(inUV.y - 0.5) * 2.0;
        float ribbonAlpha = pow(clamp(1.0 - edgeDist, 0.0, 1.0), 1.4);
        texCol = vec4(1.0, 1.0, 1.0, ribbonAlpha);
    } else if (ubo.params.x > 0.5) {
        texCol = texture(sampler2D(uParticleTex, uLinearSampler), inUV);
    } else {
        // 无贴图时生成柔和径向发光渐变
        float dist = length(inUV - vec2(0.5)) * 2.0;
        float falloff = pow(clamp(1.0 - dist, 0.0, 1.0), 1.8);
        texCol = vec4(1.0, 1.0, 1.0, falloff);
    }
    vec4 finalCol = texCol * inColor;
    if (finalCol.a < 0.005) discard;
    outColor = finalCol;
}
