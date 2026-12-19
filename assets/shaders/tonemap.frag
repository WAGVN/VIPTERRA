#version 450
// =============================================================================
// tonemap.frag
// 用途：HDR -> LDR 色调映射与 Gamma 编码（支持 ACES Filmic / Reinhard / Neutral）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform TonemapUBO {
    vec4 params; // x = exposure, y = mode (0=ACES, 1=Reinhard, 2=Neutral), z = gamma
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uHdrTex;

// Krzysztof Narkowicz 拟合版 ACES Filmic 曲线（电影级高光滚降）
vec3 TonemapACES(vec3 x) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);
}

vec3 TonemapReinhard(vec3 x) {
    return x / (x + vec3(1.0));
}

// Khronos PBR Neutral 色调映射（忠实保留材质原始色相）
vec3 TonemapNeutral(vec3 color) {
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;
    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    color -= offset;
    float peak = max(color.r, max(color.g, color.b));
    if (peak < startCompression) return clamp(color, 0.0, 1.0);
    float d = 1.0 - startCompression;
    float newPeak = 1.0 - d * d / (peak + d - startCompression);
    color *= newPeak / peak;
    float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
    return clamp(mix(color, vec3(newPeak), g), 0.0, 1.0);
}

void main() {
    vec3 hdr = max(texture(sampler2D(uHdrTex, uLinearSampler), inUV).rgb, vec3(0.0));
    hdr *= ubo.params.x;

    int mode = int(ubo.params.y + 0.5);
    vec3 mapped;
    if (mode == 1) mapped = TonemapReinhard(hdr);
    else if (mode == 2) mapped = TonemapNeutral(hdr);
    else mapped = TonemapACES(hdr);

    float invGamma = 1.0 / max(ubo.params.z, 0.1);
    vec3 srgb = pow(clamp(mapped, 0.0, 1.0), vec3(invGamma));
    outColor = vec4(srgb, 1.0);
}
