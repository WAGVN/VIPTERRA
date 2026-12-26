#version 450
// =============================================================================
// skybox.frag
// 用途：支持 Poly Haven HDRI 立方体贴图与程序化昼夜大气天空（云层/太阳/星空）
// =============================================================================

layout(location = 0) in vec3 inDir;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform SkyboxUBO {
    mat4 viewNoTranslation;
    mat4 proj;
    vec4 params;       // x = exposure, y = envRotationRad, z = skyMode(0=HDRI,1=Atmos), w = timeOfDay
    vec4 sunDir;       // xyz = 指向太阳方向, w = elapsedTime
    vec4 zenithColor;  // rgb = 天顶色, w = cloudCoverage
    vec4 horizonColor; // rgb = 地平线色, w = cloudSpeed
    vec4 groundColor;  // rgb = 地面色, w = starIntensity
    vec4 sunColor;     // rgb = 太阳光色, w = 1.0
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform textureCube uEnvCube;

vec3 RotateY(vec3 v, float rad) {
    float c = cos(rad);
    float s = sin(rad);
    return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

float Hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float ValueNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = Hash21(i);
    float b = Hash21(i + vec2(1.0, 0.0));
    float c = Hash21(i + vec2(0.0, 1.0));
    float d = Hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float FbmClouds(vec2 p) {
    float v = 0.0;
    float a = 0.5;
    for (int i = 0; i < 4; ++i) {
        v += a * ValueNoise(p);
        p *= 2.05;
        a *= 0.5;
    }
    return v;
}

void main() {
    vec3 dir = RotateY(normalize(inDir), ubo.params.y);
    if (ubo.params.z < 0.5) {
        vec3 color = texture(samplerCube(uEnvCube, uLinearSampler), dir).rgb * ubo.params.x;
        outColor = vec4(color, 1.0);
        return;
    }

    // 将 sRGB 天空色参数转换到线性 HDR 空间，避免经 Tonemap 伽马编码后整体发灰
    vec3 zenithLin = pow(max(ubo.zenithColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 horizonLin = pow(max(ubo.horizonColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 groundLin = pow(max(ubo.groundColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 sunLin = pow(max(ubo.sunColor.rgb, vec3(0.0)), vec3(2.2));

    // 程序化大气梯度
    float y = dir.y;
    vec3 skyCol = (y >= 0.0)
        ? mix(horizonLin, zenithLin, pow(clamp(y, 0.0, 1.0), 0.55))
        : mix(horizonLin, groundLin, pow(clamp(-y, 0.0, 1.0), 0.45));

    // 太阳盘与大气米氏前向散射光晕
    vec3 sunD = normalize(ubo.sunDir.xyz);
    float sunDot = max(dot(dir, sunD), 0.0);
    float sunMask = smoothstep(-0.1, 0.25, sunD.y);
    float mieGlow = pow(sunDot, 12.0) * 0.42 + pow(sunDot, 256.0) * 4.5;
    skyCol += sunLin * mieGlow * sunMask;

    // 夜间繁星（当太阳落至地平线附近或以下时渐显）
    float nightFactor = clamp(1.0 - smoothstep(-0.18, 0.15, sunD.y), 0.0, 1.0);
    if (y > 0.04 && nightFactor > 0.01 && ubo.groundColor.w > 0.01) {
        vec2 starUv = (dir.xz / (dir.y + 0.35)) * 160.0;
        vec2 cell = floor(starUv);
        float rnd = Hash21(cell);
        if (rnd > 0.992) {
            float twinkle = 0.65 + 0.35 * sin(ubo.sunDir.w * 3.0 + rnd * 60.0);
            skyCol += vec3(0.88, 0.92, 1.0) * nightFactor * ubo.groundColor.w * twinkle * 1.4;
        }
    }

    // 平面投影流动分形云层
    if (y > 0.03 && ubo.zenithColor.w > 0.01) {
        vec2 cloudUv = (dir.xz / (dir.y + 0.18)) * 1.4 + vec2(ubo.sunDir.w * ubo.horizonColor.w, 0.0);
        float n = FbmClouds(cloudUv);
        float thresh = 1.0 - clamp(ubo.zenithColor.w, 0.0, 1.0) * 0.65;
        float cloud = smoothstep(thresh, thresh + 0.22, n) * smoothstep(0.03, 0.22, y);
        vec3 cloudCol = mix(horizonLin * 0.9 + vec3(0.15), sunLin * 1.15, clamp(0.3 + sunDot * 0.5, 0.0, 1.0));
        cloudCol = mix(cloudCol * 0.22, cloudCol, 1.0 - nightFactor * 0.75);
        skyCol = mix(skyCol, cloudCol, cloud * 0.75);
    }

    outColor = vec4(skyCol * ubo.params.x, 1.0);
}
