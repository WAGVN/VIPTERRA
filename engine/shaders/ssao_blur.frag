#version 450
// =============================================================================
// ssao_blur.frag
// 用途：边缘保持双边滤波（根据视图空间法线相似度抑制 SSAO 噪点并保留轮廓）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out float outAo;

layout(set = 0, binding = 0) uniform BlurUBO {
    vec4 texelSize; // xy = 1.0 / resolution
} ubo;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform texture2D uSsaoTex;
layout(set = 0, binding = 3) uniform texture2D uNormalTex;

void main() {
    vec3 centerNormal = normalize(texture(sampler2D(uNormalTex, uClampSampler), inUV).xyz);
    float totalAo = 0.0;
    float totalWeight = 0.0;

    for (int x = -2; x <= 2; ++x) {
        for (int y = -2; y <= 2; ++y) {
            vec2 offset = vec2(float(x), float(y)) * ubo.texelSize.xy;
            vec2 sampleUV = clamp(inUV + offset, vec2(0.0), vec2(1.0));
            float sampleAo = texture(sampler2D(uSsaoTex, uClampSampler), sampleUV).r;
            vec3 sampleNormal = normalize(texture(sampler2D(uNormalTex, uClampSampler), sampleUV).xyz);

            float normalWeight = pow(max(dot(centerNormal, sampleNormal), 0.0), 8.0);
            float spatialWeight = 1.0 / (1.0 + float(x * x + y * y) * 0.35);
            float w = max(normalWeight * spatialWeight, 1e-4);

            totalAo += sampleAo * w;
            totalWeight += w;
        }
    }

    outAo = totalAo / max(totalWeight, 1e-4);
}
