#version 450
// =============================================================================
// tonemap.frag
// 用途：HDR -> LDR 色调映射、CAS 锐化、Bloom 叠加、调色、屏幕色调与渐晕后处理
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform TonemapUBO {
    vec4 params;      // x = exposure, y = mode (0=ACES, 1=Reinhard, 2=Neutral), z = gamma, w = bloomIntensity
    vec4 screenTint;  // rgb = 屏幕色彩叠加, w = vignetteIntensity
    vec4 colorGrade;  // x = saturation, y = contrast, z = sharpenStrength, w = targetIsHardwareSrgb
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uHdrTex;
layout(set = 0, binding = 3) uniform texture2D uBloomTex;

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

vec3 SanitizeHdr(vec3 c) {
    return vec3(
        (isnan(c.r) || isinf(c.r)) ? 0.0 : clamp(c.r, 0.0, 65000.0),
        (isnan(c.g) || isinf(c.g)) ? 0.0 : clamp(c.g, 0.0, 65000.0),
        (isnan(c.b) || isinf(c.b)) ? 0.0 : clamp(c.b, 0.0, 65000.0)
    );
}

vec3 ApplyTonemapOp(vec3 hdr, int mode) {
    if (mode == 1) return TonemapReinhard(hdr);
    if (mode == 2) return TonemapNeutral(hdr);
    return TonemapACES(hdr);
}

void main() {
    vec3 bloomAdd = vec3(0.0);
    if (ubo.params.w > 0.001) {
        bloomAdd = SanitizeHdr(texture(sampler2D(uBloomTex, uLinearSampler), inUV).rgb) * ubo.params.w;
    }

    int mode = int(ubo.params.y + 0.5);
    vec3 hdrCenter = (SanitizeHdr(texture(sampler2D(uHdrTex, uLinearSampler), inUV).rgb) + bloomAdd) * ubo.params.x;
    vec3 mapped = ApplyTonemapOp(hdrCenter, mode);

    // 5-tap LDR CAS（在色调映射后 [0, 1] 区间执行，避免无限大 HDR 导致暗晕与截断伪影）
    float sharpen = clamp(ubo.colorGrade.z, 0.0, 1.0);
    if (sharpen > 0.001) {
        vec2 texel = 1.0 / vec2(max(textureSize(sampler2D(uHdrTex, uLinearSampler), 0), ivec2(1)));
        vec3 n = ApplyTonemapOp((SanitizeHdr(texture(sampler2D(uHdrTex, uLinearSampler), inUV + vec2(0.0, -texel.y)).rgb) + bloomAdd) * ubo.params.x, mode);
        vec3 s = ApplyTonemapOp((SanitizeHdr(texture(sampler2D(uHdrTex, uLinearSampler), inUV + vec2(0.0,  texel.y)).rgb) + bloomAdd) * ubo.params.x, mode);
        vec3 e = ApplyTonemapOp((SanitizeHdr(texture(sampler2D(uHdrTex, uLinearSampler), inUV + vec2( texel.x, 0.0)).rgb) + bloomAdd) * ubo.params.x, mode);
        vec3 w = ApplyTonemapOp((SanitizeHdr(texture(sampler2D(uHdrTex, uLinearSampler), inUV + vec2(-texel.x, 0.0)).rgb) + bloomAdd) * ubo.params.x, mode);
        vec3 mn = min(mapped, min(min(n, s), min(e, w)));
        vec3 mx = max(mapped, max(max(n, s), max(e, w)));
        vec3 amp = clamp(min(mn, vec3(1.0) - mx) / max(mx, vec3(1e-4)), vec3(0.0), vec3(1.0));
        vec3 weight = sqrt(amp) * (-0.18 * sharpen);
        mapped = clamp((mapped + (n + s + e + w) * weight) / max(1.0 + 4.0 * weight, vec3(1e-4)), vec3(0.0), vec3(1.0));
    }

    // 饱和度与对比度调色（默认为 1.0 时保持恒等输出）
    float luma = dot(mapped, vec3(0.2126, 0.7152, 0.0722));
    mapped = mix(vec3(luma), mapped, ubo.colorGrade.x);
    mapped = clamp((mapped - vec3(0.5)) * ubo.colorGrade.y + vec3(0.5), 0.0, 1.0);

    // 应用战术画面色调与暗角渐晕
    mapped *= ubo.screenTint.rgb;
    float vignette = ubo.screenTint.w;
    if (vignette > 0.001) {
        vec2 centered = inUV - vec2(0.5);
        float d2 = dot(centered, centered) * 2.2;
        mapped *= clamp(1.0 - d2 * vignette, 0.15, 1.0);
    }

    vec3 outRgb = clamp(mapped, 0.0, 1.0);
    if (ubo.colorGrade.w < 0.5) {
        float invGamma = 1.0 / max(ubo.params.z, 0.1);
        outRgb = pow(outRgb, vec3(invGamma));
    }
    outColor = vec4(outRgb, 1.0);
}
