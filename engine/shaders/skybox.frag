#version 450
// =============================================================================
// skybox.frag
// 用途：支持 Poly Haven HDRI 立方体贴图与程序化真实昼夜大气天空（旋转梯度分形云/太阳/月亮/圆形繁星）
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

vec2 Hash22(vec2 p) {
    p = vec2(dot(p, vec2(127.1, 311.7)), dot(p, vec2(269.5, 183.3)));
    return fract(sin(p) * 43758.5453123);
}

// 2D 平滑梯度噪声（五次 Hermite 插值 + 随机单位梯度，彻底消除方块晶格感）
float GradNoise2D(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);

    vec2 ga = normalize(Hash22(i + vec2(0.0, 0.0)) * 2.0 - 1.0 + vec2(1e-4));
    vec2 gb = normalize(Hash22(i + vec2(1.0, 0.0)) * 2.0 - 1.0 + vec2(1e-4));
    vec2 gc = normalize(Hash22(i + vec2(0.0, 1.0)) * 2.0 - 1.0 + vec2(1e-4));
    vec2 gd = normalize(Hash22(i + vec2(1.0, 1.0)) * 2.0 - 1.0 + vec2(1e-4));

    float va = dot(ga, f - vec2(0.0, 0.0));
    float vb = dot(gb, f - vec2(1.0, 0.0));
    float vc = dot(gc, f - vec2(0.0, 1.0));
    float vd = dot(gd, f - vec2(1.0, 1.0));

    return mix(mix(va, vb, u.x), mix(vc, vd, u.x), u.y) * 0.5 + 0.5;
}

// 5 层旋转倍频 FBM（域扭曲形成自然蓬松积云）
float FbmRotated(vec2 p) {
    const mat2 rot = mat2(0.80, 0.60, -0.60, 0.80);
    float v = 0.0;
    float a = 0.50;
    for (int i = 0; i < 5; ++i) {
        v += a * GradNoise2D(p);
        p = (rot * p) * 2.03 + vec2(13.7, 7.9);
        a *= 0.50;
    }
    return v;
}

float CloudDensity(vec2 uv, float coverage) {
    vec2 warp = vec2(GradNoise2D(uv * 0.65 + vec2(3.1, 7.4)),
                     GradNoise2D(uv * 0.65 + vec2(11.3, 2.8))) - 0.5;
    float base = FbmRotated(uv + warp * 0.55);
    float thresh = mix(0.68, 0.34, clamp(coverage, 0.0, 1.0));
    return smoothstep(thresh, thresh + 0.24, base);
}

// 圆形反走样繁星层（子单元随机偏移 + 径向平滑光晕，零方块像素）
vec3 StarLayer(vec2 uv, float scale, float densityThresh, float timeSec) {
    vec2 p = uv * scale;
    vec2 cell = floor(p);
    vec2 f = fract(p);
    vec2 rnd = Hash22(cell);
    if (rnd.x < densityThresh) return vec3(0.0);

    vec2 center = 0.22 + 0.56 * fract(rnd * 17.31);
    float d = length(f - center);
    float radius = mix(0.07, 0.16, rnd.y);
    float disc = smoothstep(radius, radius * 0.15, d);
    float twinkle = 0.72 + 0.28 * sin(timeSec * (1.8 + rnd.y * 2.4) + rnd.x * 62.8);
    vec3 starTint = mix(vec3(0.78, 0.88, 1.0), vec3(1.0, 0.92, 0.76), fract(rnd.y * 9.7));
    return starTint * disc * twinkle * (0.75 + 0.65 * rnd.y);
}

void main() {
    vec3 dir = RotateY(normalize(inDir), ubo.params.y);
    if (ubo.params.z < 0.5) {
        vec3 color = texture(samplerCube(uEnvCube, uLinearSampler), dir).rgb * ubo.params.x;
        outColor = vec4(color, 1.0);
        return;
    }

    // sRGB 天空色参数转线性 HDR 空间
    vec3 zenithLin = pow(max(ubo.zenithColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 horizonLin = pow(max(ubo.horizonColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 groundLin = pow(max(ubo.groundColor.rgb, vec3(0.0)), vec3(2.2));
    vec3 sunLin = pow(max(ubo.sunColor.rgb, vec3(0.0)), vec3(2.2));

    // 平滑瑞利大气天穹梯度 + 日出/日落地平线暖散射带
    float y = dir.y;
    vec3 skyCol = (y >= 0.0)
        ? mix(horizonLin, zenithLin, pow(clamp(y, 0.0, 1.0), 0.52))
        : mix(horizonLin, groundLin, pow(clamp(-y, 0.0, 1.0), 0.45));

    vec3 sunD = normalize(ubo.sunDir.xyz);
    float sunDot = max(dot(dir, sunD), 0.0);
    float sunMask = smoothstep(-0.12, 0.22, sunD.y);

    // 太阳方向地平线米氏暖辉光
    float sunsetBand = clamp(1.0 - abs(sunD.y) * 3.4, 0.0, 1.0);
    float horizonGlow = exp(-abs(y) * 7.5) * (0.20 + 0.55 * sunsetBand) * pow(sunDot * 0.5 + 0.5, 2.0);
    skyCol += sunLin * horizonGlow * sunMask * 0.45;

    // 柔和米氏光晕 + 抗锯齿太阳盘
    float mieHalo = pow(sunDot, 8.0) * 0.22 + pow(sunDot, 64.0) * 0.75;
    float sunDisk = smoothstep(0.9988, 0.9996, sunDot) * 5.2;
    skyCol += sunLin * (mieHalo + sunDisk) * sunMask;

    // 夜间明月与圆形繁星
    float nightFactor = clamp(1.0 - smoothstep(-0.18, 0.14, sunD.y), 0.0, 1.0);
    if (nightFactor > 0.01) {
        float moonDot = max(dot(dir, -sunD), 0.0);
        float moonDisk = smoothstep(0.9986, 0.9994, moonDot) * 1.45;
        float moonGlow = pow(moonDot, 48.0) * 0.14;
        skyCol += vec3(0.76, 0.84, 1.0) * (moonDisk + moonGlow) * nightFactor;

        if (y > 0.02 && ubo.groundColor.w > 0.01) {
            vec2 starUv = dir.xz / (dir.y + 0.45);
            vec3 stars = StarLayer(starUv, 75.0, 0.985, ubo.sunDir.w)
                       + StarLayer(starUv + vec2(4.2, 9.1), 135.0, 0.988, ubo.sunDir.w) * 0.65;
            float horizonFade = smoothstep(0.02, 0.20, y);
            skyCol += stars * nightFactor * ubo.groundColor.w * horizonFade * 1.25;
        }
    }

    // 弯曲穹顶双层体积感积云 + 高空卷云
    if (y > 0.015 && ubo.zenithColor.w > 0.01) {
        float cov = clamp(ubo.zenithColor.w, 0.0, 1.0);
        float wind = ubo.sunDir.w * ubo.horizonColor.w;
        vec2 domeUv = dir.xz / (dir.y + 0.16 + 0.10 * dir.y * dir.y);
        float horizonFade = smoothstep(0.015, 0.26, y);

        // 高空稀薄卷云
        vec2 cirrusUv = domeUv * 0.95 + vec2(wind * 0.45, wind * 0.12);
        float cirrusN = FbmRotated(cirrusUv * vec2(1.4, 0.7));
        float cirrus = smoothstep(0.58, 0.82, cirrusN) * 0.28 * horizonFade * cov;
        vec3 cirrusCol = mix(horizonLin * 0.85 + vec3(0.18), sunLin * 1.10, 0.45 + 0.40 * sunDot);
        cirrusCol = mix(cirrusCol, zenithLin * 0.65 + vec3(0.05), nightFactor * 0.80);
        skyCol = mix(skyCol, cirrusCol, cirrus);

        // 主层蓬松积云（单次太阳方向自阴影 + 银边前向散射）
        vec2 cloudUv = domeUv * 1.35 + vec2(wind, wind * 0.22);
        float density = CloudDensity(cloudUv, cov);
        if (density > 0.005) {
            vec2 sunStep = sunD.xz / (abs(sunD.y) + 0.45) * 0.14;
            float dSun = CloudDensity(cloudUv + sunStep, cov);
            float selfShadow = clamp(1.0 - max(0.0, dSun - density) * 2.4 - dSun * 0.35, 0.28, 1.0);
            float silverLining = pow(sunDot, 5.0) * (1.0 - density * 0.55) * sunMask;

            vec3 litTop = mix(vec3(0.96, 0.97, 1.0), sunLin * 1.18, 0.45 + 0.35 * sunsetBand);
            vec3 shadedBase = mix(horizonLin * 0.62 + vec3(0.10, 0.13, 0.18), zenithLin * 0.55 + vec3(0.16, 0.18, 0.24), 0.5);
            vec3 cloudCol = mix(shadedBase, litTop, selfShadow) + sunLin * silverLining * 0.48;
            cloudCol = mix(cloudCol, zenithLin * 0.45 + vec3(0.03, 0.04, 0.07), nightFactor * 0.82);

            float cloudAlpha = density * horizonFade * 0.88;
            skyCol = mix(skyCol, cloudCol, cloudAlpha);
        }
    }

    outColor = vec4(skyCol * ubo.params.x, 1.0);
}
