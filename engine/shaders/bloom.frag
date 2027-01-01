#version 450
// =============================================================================
// bloom.frag
// 用途：HDR 辉光亮部提取（passMode=0）与双方向可分离柔和模糊（passMode=1/2）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform BloomUBO {
    vec4 texelMode; // xy = invTexSize, z = threshold, w = passMode (0=BrightExtract, 1=BlurH, 2=BlurV)
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uSourceTex;

vec3 SanitizeHdr(vec3 c) {
    return vec3(
        (isnan(c.r) || isinf(c.r)) ? 0.0 : clamp(c.r, 0.0, 65000.0),
        (isnan(c.g) || isinf(c.g)) ? 0.0 : clamp(c.g, 0.0, 65000.0),
        (isnan(c.b) || isinf(c.b)) ? 0.0 : clamp(c.b, 0.0, 65000.0)
    );
}

void main() {
    vec2 ts = ubo.texelMode.xy;
    int mode = int(ubo.texelMode.w + 0.5);

    if (mode == 0) {
        // 4 点降采样 + 软膝高光提取，抑制单像素高光闪烁与 NaN/Inf 传染
        vec3 c0 = SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV + vec2(-0.5, -0.5) * ts).rgb);
        vec3 c1 = SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV + vec2( 0.5, -0.5) * ts).rgb);
        vec3 c2 = SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV + vec2(-0.5,  0.5) * ts).rgb);
        vec3 c3 = SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV + vec2( 0.5,  0.5) * ts).rgb);
        vec3 hdr = (c0 + c1 + c2 + c3) * 0.25;
        float lum = dot(hdr, vec3(0.2126, 0.7152, 0.0722));
        float threshold = max(ubo.texelMode.z, 0.05);
        float knee = threshold * 0.35;
        float soft = clamp(lum - threshold + knee, 0.0, 2.0 * knee);
        soft = (soft * soft) / max(4.0 * knee, 1e-4);
        float contrib = max(soft, lum - threshold) / max(lum, 1e-4);
        outColor = vec4(hdr * max(contrib, 0.0), 1.0);
        return;
    }

    // 5-tap 高斯卷积核（weights: 0.227, 0.194, 0.121, 0.054, 0.016）
    const float w[5] = float[](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);
    vec2 dir = (mode == 1) ? vec2(ts.x, 0.0) : vec2(0.0, ts.y);
    vec3 acc = SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV).rgb) * w[0];
    for (int i = 1; i < 5; ++i) {
        vec2 off = dir * float(i) * 1.35;
        acc += SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV + off).rgb) * w[i];
        acc += SanitizeHdr(texture(sampler2D(uSourceTex, uLinearSampler), inUV - off).rgb) * w[i];
    }
    outColor = vec4(acc, 1.0);
}
