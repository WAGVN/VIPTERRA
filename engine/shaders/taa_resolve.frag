#version 450
// =============================================================================
// taa_resolve.frag
// 用途：时域抗锯齿（TAA）重投影与 3x3 YCoCg 方差裁剪融合着色器
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform TaaUBO {
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 params; // x = blendFactor, y = historyValid (0/1), z = invW, w = invH
} taa;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform texture2D uCurrentHdrTex;
layout(set = 0, binding = 3) uniform texture2D uHistoryHdrTex;
layout(set = 0, binding = 4) uniform texture2D uDepthTex;

vec3 RgbToYCoCg(vec3 c) {
    return vec3(
         0.25 * c.r + 0.5 * c.g + 0.25 * c.b,
         0.5  * c.r             - 0.5  * c.b,
        -0.25 * c.r + 0.5 * c.g - 0.25 * c.b
    );
}

vec3 YCoCgToRgb(vec3 ycc) {
    float tmp = ycc.x - ycc.z;
    return max(vec3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y), vec3(0.0));
}

void main() {
    vec4 curSample = texture(sampler2D(uCurrentHdrTex, uClampSampler), inUV);
    vec3 current = curSample.rgb;
    if (taa.params.y < 0.5) {
        outColor = vec4(current, curSample.a);
        return;
    }

    float depth = texture(sampler2D(uDepthTex, uClampSampler), inUV).r;
    vec4 ndc = vec4(inUV * 2.0 - 1.0, depth, 1.0);
    vec4 worldPos = taa.invViewProj * ndc;
    worldPos /= max(abs(worldPos.w), 1e-5);
    vec4 prevClip = taa.prevViewProj * worldPos;
    vec2 prevUV = (prevClip.xy / max(abs(prevClip.w), 1e-5)) * 0.5 + 0.5;

    if (any(lessThan(prevUV, vec2(0.0))) || any(greaterThan(prevUV, vec2(1.0)))) {
        outColor = vec4(current, curSample.a);
        return;
    }

    vec2 texel = taa.params.zw;
    vec3 m1 = vec3(0.0);
    vec3 m2 = vec3(0.0);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec3 s = RgbToYCoCg(texture(sampler2D(uCurrentHdrTex, uClampSampler), inUV + vec2(dx, dy) * texel).rgb);
            m1 += s;
            m2 += s * s;
        }
    }
    vec3 mean = m1 / 9.0;
    vec3 sigma = sqrt(max(m2 / 9.0 - mean * mean, vec3(0.0)));
    vec3 boxMin = mean - 1.25 * sigma;
    vec3 boxMax = mean + 1.25 * sigma;

    vec3 history = texture(sampler2D(uHistoryHdrTex, uClampSampler), prevUV).rgb;
    vec3 historyYcc = clamp(RgbToYCoCg(history), boxMin, boxMax);
    vec3 clampedHistory = YCoCgToRgb(historyYcc);

    float blend = clamp(taa.params.x, 0.02, 0.5);
    vec3 resolved = mix(clampedHistory, current, blend);
    outColor = vec4(resolved, curSample.a);
}
