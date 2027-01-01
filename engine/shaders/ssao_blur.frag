#version 450
// =============================================================================
// ssao_blur.frag
// 用途：边缘保持双边滤波（适配 R10G10B10A2_UNORM 编码视图法线）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out float outAo;

layout(set = 0, binding = 0) uniform BlurUBO {
    vec4 texelSize; // xy = 1.0 / resolution
} ubo;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform texture2D uSsaoTex;
layout(set = 0, binding = 3) uniform texture2D uNormalTex;

vec3 SafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : fallback;
}

void main() {
    vec3 centerNormal = SafeNormalize(texture(sampler2D(uNormalTex, uClampSampler), inUV).xyz * 2.0 - 1.0, vec3(0.0, 0.0, 1.0));
    float totalAo = 0.0;
    float totalWeight = 0.0;

    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            vec2 offset = vec2(float(x), float(y)) * ubo.texelSize.xy;
            vec2 sampleUV = clamp(inUV + offset, vec2(0.0), vec2(1.0));
            float sampleAo = texture(sampler2D(uSsaoTex, uClampSampler), sampleUV).r;
            vec3 sampleNormal = SafeNormalize(texture(sampler2D(uNormalTex, uClampSampler), sampleUV).xyz * 2.0 - 1.0, centerNormal);

            float normalWeight = pow(max(dot(centerNormal, sampleNormal), 0.0), 8.0);
            float spatialWeight = 1.0 / (1.0 + float(x * x + y * y) * 0.35);
            float w = max(normalWeight * spatialWeight, 1e-4);

            totalAo += sampleAo * w;
            totalWeight += w;
        }
    }

    outAo = totalAo / max(totalWeight, 1e-4);
}
