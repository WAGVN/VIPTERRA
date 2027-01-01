#version 450
// =============================================================================
// pbr_forward.frag
// 用途：多着色模型片元着色器（VIPTERRA_SHADING_MODEL: 0=PBR, 1=Toon, 2=Unlit, 3=Water）
// 特性：
//   - ObjectSSBO + PushConstants 零大体积 UBO 绑定
//   - 4 层 Texture2DArray CSM + 硬件 Compare Sampler 双线性 PCF（8/4/2/2 采样）
//   - 硬件 SRGBA8_UNORM 解码（uBaseColorTex / uEmissiveTex 零手写 pow(2.2)）
//   - 材质专属 uMaterialSampler 与点光源 distSq >= range^2 早退剔除
// =============================================================================

#ifndef VIPTERRA_SHADING_MODEL
#define VIPTERRA_SHADING_MODEL 0
#endif

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inWorldTangent;
layout(location = 4) in vec4 inVertexColor;

layout(location = 0) out vec4 outColor;

struct LightGpu {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotParams;
};

struct ObjectGpu {
    mat4 model;
    vec4 baseColorFactor;
    vec4 materialParams;   // x = metallic, y = roughness, z = normalScale, w = occlusionStrength
    vec4 emissiveAlpha;    // rgb = emissiveFactor, w = alphaCutoff
    vec4 texFlags;         // x = hasBase, y = hasNormal, z = hasMR, w = hasAO
    vec4 extraFlags;       // x = hasEmissive, y = alphaMode, z = receiveShadows, w = nearestFilter
    vec4 uvTransform;      // xy = uvScale, zw = uvOffset
    vec4 styleParams;      // x = shadingModel, y = toonThreshold, z = toonSmoothness, w = windStrength
    vec4 toonShadowParams; // rgb = toonShadowColor, w = windFrequency
    vec4 rimParams;        // rgb = rimColor, w = rimPower
    vec4 waterRimExtra;    // x = rimIntensity, y = waterWaveScale, z = waterWaveSpeed, w = outlineWidth
    vec4 outlineColor;     // rgba = outlineColor
    vec4 voxelFlags;       // x = voxelDynamicLighting (0/1)
};

layout(set = 0, binding = 0) uniform SceneUBO {
    mat4 viewProj;
    mat4 view;
    mat4 proj;
    mat4 cascadeViewProj[4];
    vec4 cascadeSplits;
    vec4 cameraPos;      // w = iblIntensity
    vec4 renderFlags;    // x = enableShadows, y = enableSSAO, z = lightCount, w = ssaoStrength
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowLayerSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff, w = csmBiasScale
    vec4 timeParams;     // x = elapsedTime, y = skyLightMultiplier, z = windDirX, w = windDirZ
    vec4 voxelGrassTint; // w = csmCascadeCount
    vec4 voxelLeavesTint;
    LightGpu lights[16];
    vec4 clusterParams;  // x = enableClustered (>0.5), y = nearPlane, z = farPlane, w = clusterLightCount
} scene;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform sampler uRepeatSampler;
layout(set = 0, binding = 3) uniform samplerShadow uShadowSampler;
layout(set = 0, binding = 4) uniform textureCube uIrradianceMap;
layout(set = 0, binding = 5) uniform textureCube uPrefilterMap;
layout(set = 0, binding = 6) uniform texture2D uBrdfLut;
layout(set = 0, binding = 7) uniform texture2DArray uShadowMap;
layout(set = 0, binding = 8) uniform texture2D uSsaoMap;
layout(set = 0, binding = 9) uniform sampler uNearestSampler;

layout(std430, set = 0, binding = 10) readonly buffer ObjectSSBO {
    ObjectGpu objects[];
};

layout(std430, set = 0, binding = 12) readonly buffer ClusterLightGrid {
    uvec2 clusterGrid[];
};

layout(std430, set = 0, binding = 13) readonly buffer ClusterLightIndices {
    uint clusterIndices[];
};

layout(std430, set = 0, binding = 14) readonly buffer ClusterLightData {
    LightGpu clusterLights[];
};

layout(push_constant) uniform DrawPC {
    uvec4 pc;
};

layout(set = 1, binding = 0) uniform sampler uMaterialSampler;
layout(set = 1, binding = 1) uniform texture2D uBaseColorTex;
layout(set = 1, binding = 2) uniform texture2D uNormalTex;
layout(set = 1, binding = 3) uniform texture2D uMetallicRoughnessTex;
layout(set = 1, binding = 4) uniform texture2D uOcclusionTex;
layout(set = 1, binding = 5) uniform texture2D uEmissiveTex;

const float kPi = 3.14159265359;

const vec2 kPoissonDisk[8] = vec2[](
    vec2(-0.94201624, -0.39906216), vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870), vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432), vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845), vec2( 0.97484398,  0.75648379)
);

vec3 RotateY(vec3 v, float rad) {
    float c = cos(rad);
    float s = sin(rad);
    return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

vec2 LiquidHash2(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return -1.0 + 2.0 * fract((p3.xx + p3.yz) * p3.zy);
}

// 2D 平滑梯度噪声（带解析导数，供真实水波法线与熔岩流动共享）
vec3 LiquidNoiseGrad(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    vec2 du = 6.0 * f * (1.0 - f);

    vec2 ga = LiquidHash2(i + vec2(0.0, 0.0));
    vec2 gb = LiquidHash2(i + vec2(1.0, 0.0));
    vec2 gc = LiquidHash2(i + vec2(0.0, 1.0));
    vec2 gd = LiquidHash2(i + vec2(1.0, 1.0));

    float va = dot(ga, f - vec2(0.0, 0.0));
    float vb = dot(gb, f - vec2(1.0, 0.0));
    float vc = dot(gc, f - vec2(0.0, 1.0));
    float vd = dot(gd, f - vec2(1.0, 1.0));

    float k0 = va;
    float k1 = vb - va;
    float k2 = vc - va;
    float k3 = va - vb - vc + vd;
    float val = k0 + k1 * u.x + k2 * u.y + k3 * u.x * u.y;
    vec2 d = mix(ga, gb, u.x) + (mix(gc, gd, u.x) - mix(ga, gb, u.x)) * u.y
           + du * vec2(k1 + k3 * u.y, k2 + k3 * u.x);
    return vec3(val, d);
}

// 4 层旋转多尺度水波 FBM，返回 (高度, dH/dx, dH/dz)
vec3 WaterWaveFbm(vec2 xz, float t) {
    const mat2 rot = mat2(0.80, 0.60, -0.60, 0.80);
    const mat2 rotT = mat2(0.80, -0.60, 0.60, 0.80);
    vec2 p = xz * 0.65;
    float sumH = 0.0;
    vec2 sumD = vec2(0.0);
    float amp = 0.50;
    float ampD = 0.50;
    mat2 m = mat2(1.0, 0.0, 0.0, 1.0);

    for (int i = 0; i < 4; ++i) {
        float dirSign = (i % 2 == 0) ? 1.0 : -1.0;
        vec2 flow = vec2(0.45 * dirSign, 0.32) * t * (0.75 + 0.30 * float(i));
        vec3 ng = LiquidNoiseGrad(p + flow);
        sumH += amp * ng.x;
        sumD += ampD * (m * ng.yz);
        p = (rot * p) * 1.92;
        m = m * rotT;
        amp *= 0.52;
        ampD *= 0.62;
    }
    return vec3(sumH, sumD);
}

vec3 SrgbToLinear(vec3 c) {
    return pow(max(c, vec3(0.0)), vec3(2.2));
}

float DistributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float denom = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
    return a2 / max(kPi * denom * denom, 1e-6);
}

float GeometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / max(NdotV * (1.0 - k) + k, 1e-6);
}

float GeometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    return GeometrySchlickGGX(max(dot(N, V), 0.0), roughness)
         * GeometrySchlickGGX(max(dot(N, L), 0.0), roughness);
}

vec3 FresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 FresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness) {
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// 4 层 Texture2DArray 级联阴影 + 硬件 Compare Sampler 双线性 PCF
float ComputeShadowFactor(vec3 worldPos, vec3 N, vec3 L, float receiveShadows) {
    if (scene.renderFlags.x < 0.5 || receiveShadows < 0.5) return 1.0;

    float viewDepth = max(0.0, -(scene.view * vec4(worldPos, 1.0)).z);
    int maxCascade = clamp(int(scene.voxelGrassTint.w + 0.5), 1, 4);
    int cascadeIdx = 0;
    if (viewDepth > scene.cascadeSplits.x) cascadeIdx = 1;
    if (viewDepth > scene.cascadeSplits.y) cascadeIdx = 2;
    if (viewDepth > scene.cascadeSplits.z) cascadeIdx = 3;
    if (cascadeIdx >= maxCascade || viewDepth > scene.cascadeSplits.w) return 1.0;

    vec4 lightSpacePos = scene.cascadeViewProj[cascadeIdx] * vec4(worldPos, 1.0);
    vec3 projCoords = lightSpacePos.xyz / max(lightSpacePos.w, 1e-5);
    vec2 localUV = vec2(projCoords.x * 0.5 + 0.5, 0.5 - projCoords.y * 0.5);
    float currentDepth = projCoords.z;

    if (localUV.x < 0.0 || localUV.x > 1.0 || localUV.y < 0.0 || localUV.y > 1.0 || currentDepth > 1.0 || currentDepth < 0.0) {
        return 1.0;
    }

    float csmBiasMul = (1.0 + float(cascadeIdx) * 0.45) * max(scene.fogParams2.w, 0.1);
    float bias = max(scene.shadowParams.x * (1.0 - max(dot(N, L), 0.0)), scene.shadowParams.x * 0.45) * csmBiasMul;
    float cmpDepth = max(currentDepth - bias, 0.0);
    float spread = scene.shadowParams.z * 1.35;
    float margin = scene.shadowParams.z * 1.5;

    float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    float angle = ign * 6.2831853;
    float cs = cos(angle);
    float sn = sin(angle);
    mat2 rot = mat2(cs, -sn, sn, cs);

    int tapCount = (cascadeIdx == 0) ? 8 : ((cascadeIdx == 1) ? 4 : 2);
    float lit = 0.0;
    for (int i = 0; i < 8; ++i) {
        if (i >= tapCount) break;
        vec2 suv = clamp(localUV + (rot * kPoissonDisk[i]) * spread, vec2(margin), vec2(1.0 - margin));
        lit += texture(sampler2DArrayShadow(uShadowMap, uShadowSampler), vec4(suv, float(cascadeIdx), cmpDepth));
    }
    return lit / float(tapCount);
}

vec3 SafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : fallback;
}

vec3 ApplyDistanceFog(vec3 color) {
    if (scene.fogParams1.w > 0.5) {
        float viewDist = max(0.0, length(scene.cameraPos.xyz - inWorldPos) - scene.fogParams2.y);
        float heightAtten = exp(-max(0.0, inWorldPos.y) * max(0.0, scene.fogParams2.z));
        float fogFactor = clamp(1.0 - exp(-viewDist * scene.fogParams2.x * heightAtten), 0.0, 1.0);
        return mix(color, scene.fogParams1.rgb, fogFactor);
    }
    return color;
}

void main() {
    ObjectGpu obj = objects[pc.x];

    // 1. BaseColor（硬件 SRGBA8_UNORM 采样直接为线性空间）与 Alpha 裁切
    vec4 baseColor = obj.baseColorFactor * inVertexColor;
    if (obj.texFlags.x > 0.5) {
        vec4 texBase = texture(sampler2D(uBaseColorTex, uMaterialSampler), inUV);
        baseColor *= texBase;
    }
    if (obj.extraFlags.y > 0.5 && obj.extraFlags.y < 1.5 && baseColor.a < obj.emissiveAlpha.w) {
        discard;
    }

    vec3 albedo = baseColor.rgb;
    vec3 emissive = obj.emissiveAlpha.rgb;
    if (obj.extraFlags.x > 0.5) {
        emissive *= texture(sampler2D(uEmissiveTex, uMaterialSampler), inUV).rgb;
    }

#if VIPTERRA_SHADING_MODEL == 2
    // Unlit 无光照模型
    outColor = vec4(ApplyDistanceFog(albedo + emissive), baseColor.a);
    return;
#else
#if VIPTERRA_SHADING_MODEL == 0
    // 动态体素熔岩（当 voxelFlags=1、带自发光贴图且顶点 Alpha 哨兵为 0.75 时触发）
    if (obj.voxelFlags.x > 0.5 && obj.extraFlags.x > 0.5 && inVertexColor.a > 0.65 && inVertexColor.a < 0.85) {
        float lt = scene.timeParams.x * 0.28;
        float isLavaFall = 1.0 - smoothstep(0.35, 0.75, abs(inWorldNormal.y));
        vec2 lavaUv = mix(inWorldPos.xz, vec2(inWorldPos.x + inWorldPos.z, inWorldPos.y * 1.35 + lt * 2.4), isLavaFall) * 0.72;
        vec3 w0 = LiquidNoiseGrad(lavaUv * 0.85 + vec2(lt * 0.35, -lt * 0.25));
        vec3 w1 = LiquidNoiseGrad(lavaUv * 1.65 + w0.yz * 0.45 + vec2(-lt * 0.28, lt * 0.42));
        vec3 w2 = LiquidNoiseGrad(lavaUv * 3.40 + w1.yz * 0.30 - vec2(lt * 0.55, lt * 0.35));
        float magma = clamp(0.50 + 0.35 * w0.x + 0.28 * w1.x + 0.16 * w2.x, 0.0, 1.0);
        float pulse = 0.88 + 0.12 * sin(scene.timeParams.x * 2.2 + magma * 6.0);

        vec3 crustCol = vec3(0.08, 0.018, 0.008);
        vec3 redCol   = vec3(0.95, 0.14, 0.02);
        vec3 glowCol  = vec3(2.45, 0.88, 0.08);
        vec3 coreCol  = vec3(3.40, 2.15, 0.52);

        vec3 lavaCol = mix(crustCol, redCol, smoothstep(0.26, 0.48, magma));
        lavaCol = mix(lavaCol, glowCol, smoothstep(0.48, 0.70, magma));
        lavaCol = mix(lavaCol, coreCol, smoothstep(0.70, 0.90, magma));
        lavaCol *= pulse * (1.0 + 0.35 * isLavaFall);
        outColor = vec4(ApplyDistanceFog(lavaCol), 1.0);
        return;
    }
#endif
    // 2. 金属度与粗糙度
    float metallic = obj.materialParams.x;
    float roughness = obj.materialParams.y;
    if (obj.texFlags.z > 0.5) {
        vec3 mrSample = texture(sampler2D(uMetallicRoughnessTex, uMaterialSampler), inUV).rgb;
        roughness *= mrSample.g;
        metallic *= mrSample.b;
    }
    roughness = clamp(roughness, 0.04, 1.0);
    metallic = clamp(metallic, 0.0, 1.0);

    // 3. 法线计算
    vec3 N = SafeNormalize(inWorldNormal, vec3(0.0, 1.0, 0.0));
    if (!gl_FrontFacing) N = -N;
    if (obj.texFlags.y > 0.5) {
        vec3 rawT = inWorldTangent.xyz - N * dot(N, inWorldTangent.xyz);
        if (dot(rawT, rawT) <= 1e-12) {
            vec3 upRef = (abs(N.y) < 0.99) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
            rawT = cross(upRef, N);
        }
        vec3 T = SafeNormalize(rawT, vec3(1.0, 0.0, 0.0));
        float handedness = (inWorldTangent.w < 0.0) ? -1.0 : 1.0;
        vec3 B = SafeNormalize(cross(N, T), vec3(0.0, 0.0, 1.0)) * handedness;
        mat3 TBN = mat3(T, B, N);
        vec3 nMap = texture(sampler2D(uNormalTex, uMaterialSampler), inUV).xyz * 2.0 - 1.0;
        nMap.xy *= obj.materialParams.z;
        N = SafeNormalize(TBN * nMap, N);
    }

    vec3 V = SafeNormalize(scene.cameraPos.xyz - inWorldPos, vec3(0.0, 0.0, 1.0));
    float NdotV = max(dot(N, V), 1e-4);
    float iblIntensity = scene.cameraPos.w * max(scene.timeParams.y, 0.05);

#if VIPTERRA_SHADING_MODEL == 3
    // 4. 真实多尺度水体着色模型（4 层旋转波纹 + 瀑布侧面流沫 + 深浅视角吸收 + 天空反射）
    float t = scene.timeParams.x * max(obj.waterRimExtra.z, 0.1);
    float sc = max(obj.waterRimExtra.y, 0.1);
    float isSide = 1.0 - smoothstep(0.35, 0.75, abs(N.y));

    vec2 waveCoord = mix(inWorldPos.xz, vec2(inWorldPos.x + inWorldPos.z, inWorldPos.y + t * 3.4), isSide) * sc;
    vec3 wv = WaterWaveFbm(waveCoord, t);
    float distFade = clamp(1.0 - length(scene.cameraPos.xyz - inWorldPos) / 140.0, 0.18, 1.0);
    float rippleAmp = mix(0.16, 0.22, isSide) * distFade;
    vec3 ripplePerturb = mix(vec3(wv.y, 0.0, wv.z), vec3(wv.y * 0.5, wv.z * 0.65, wv.y * 0.5), isSide) * rippleAmp;
    N = normalize(N + ripplePerturb);
    NdotV = max(dot(N, V), 1e-4);

    vec3 R = RotateY(reflect(-V, N), scene.shadowParams.w);
    vec3 envRefl = textureLod(samplerCube(uPrefilterMap, uClampSampler), R, 0.25).rgb * iblIntensity;

    // 当使用程序化天空盒时，EnvCube 可能为默认弱值，补充解析天空梯度反射让水面清澈映天
    float reflUp = clamp(R.y, 0.0, 1.0);
    vec3 skyHorizon = max(scene.fogParams1.rgb, vec3(0.08, 0.16, 0.24));
    vec3 skyZenith = vec3(0.12, 0.36, 0.78) * iblIntensity;
    vec3 analyticSkyRefl = mix(skyHorizon, skyZenith, pow(reflUp, 0.55));
    vec3 waterRefl = max(envRefl, analyticSkyRefl * (0.45 + 0.55 * iblIntensity));

    float fresnel = 0.02 + 0.98 * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);

    vec3 sunSpec = vec3(0.0);
    int lightCount = int(scene.renderFlags.z);
    for (int i = 0; i < 16; ++i) {
        if (i >= lightCount) break;
        if (int(scene.lights[i].positionType.w) == 0) {
            vec3 L = normalize(-scene.lights[i].directionRange.xyz);
            vec3 H = normalize(V + L);
            float NdotH = max(dot(N, H), 0.0);
            float sharpGlint = pow(NdotH, 320.0) * 3.4;
            float broadSheen = pow(NdotH, 32.0) * 0.28;
            sunSpec += scene.lights[i].colorIntensity.rgb * scene.lights[i].colorIntensity.w * (sharpGlint + broadSheen);
        }
    }

    // 俯视呈现清澈浅水蓝绿与微弱焦散，掠射呈现深邃海蓝与天光镜面反射
    vec3 shallowCol = albedo * vec3(0.65, 1.25, 1.15);
    vec3 deepCol    = albedo * vec3(0.12, 0.36, 0.62);
    float caustic = smoothstep(0.15, 0.65, wv.x) * 0.14 * iblIntensity;
    vec3 bodyCol = mix(deepCol, shallowCol + vec3(caustic * 0.4, caustic * 0.85, caustic), pow(NdotV, 0.75))
                 * (0.38 + 0.62 * iblIntensity);

    // 瀑布侧壁与波峰白沫
    float crestFoam = smoothstep(0.36, 0.72, wv.x) * 0.16;
    float cascadeFoam = isSide * smoothstep(-0.05, 0.45, wv.x) * 0.55;
    float foam = clamp(crestFoam + cascadeFoam, 0.0, 0.72);
    vec3 foamCol = vec3(0.86, 0.94, 0.98) * (0.35 + 0.65 * iblIntensity);

    vec3 waterCol = mix(bodyCol, waterRefl, clamp(fresnel * 1.18, 0.06, 0.94)) + sunSpec + emissive;
    waterCol = mix(waterCol, foamCol, foam);
    float waterAlpha = clamp(0.56 + fresnel * 0.38 + foam * 0.28, 0.54, 0.96);
    outColor = vec4(ApplyDistanceFog(waterCol), waterAlpha);
    return;
#else
    // 环境光 AO 采样
    float matAo = 1.0;
    if (obj.texFlags.w > 0.5) {
        float aoSample = texture(sampler2D(uOcclusionTex, uMaterialSampler), inUV).r;
        matAo = mix(1.0, aoSample, obj.materialParams.w);
    }
    float ssao = 1.0;
    if (scene.renderFlags.y > 0.5) {
        vec2 screenUV = gl_FragCoord.xy * scene.screenParams.xy;
        float rawAo = texture(sampler2D(uSsaoMap, uClampSampler), screenUV).r;
        ssao = mix(1.0, rawAo, scene.renderFlags.w);
    }
    float totalAo = clamp(matAo * ssao, 0.0, 1.0);

#if VIPTERRA_SHADING_MODEL == 1
    // 5. 二次元卡通着色模型
    float thresh = obj.styleParams.y;
    float smoothW = max(obj.styleParams.z, 0.005);
    vec3 toonShadowTint = SrgbToLinear(obj.toonShadowParams.rgb);

    vec3 Lo = vec3(0.0);
    int lightCount = int(scene.renderFlags.z);
    for (int i = 0; i < 16; ++i) {
        if (i >= lightCount) break;
        LightGpu light = scene.lights[i];
        int type = int(light.positionType.w);
        vec3 L = vec3(0.0);
        float attenuation = 1.0;
        float shadow = 1.0;
        if (type == 0) {
            L = normalize(-light.directionRange.xyz);
            if (light.spotParams.z > 0.5) {
                shadow = ComputeShadowFactor(inWorldPos, N, L, obj.extraFlags.z);
            }
        } else {
            vec3 toLight = light.positionType.xyz - inWorldPos;
            float range = max(light.directionRange.w, 0.1);
            float distSq = dot(toLight, toLight);
            if (distSq >= range * range) continue;
            float dist = sqrt(distSq);
            L = toLight / max(dist, 1e-4);
            float ratio = dist / range;
            float falloff = clamp(1.0 - ratio * ratio * ratio * ratio, 0.0, 1.0);
            attenuation = (falloff * falloff) / max(distSq, 1.0);
            if (type == 2) {
                float theta = dot(-L, normalize(light.directionRange.xyz));
                float eps = max(light.spotParams.x - light.spotParams.y, 1e-4);
                attenuation *= clamp((theta - light.spotParams.y) / eps, 0.0, 1.0);
            }
        }

        float halfLambert = (dot(N, L) * 0.5 + 0.5) * shadow;
        float ramp = smoothstep(thresh - smoothW, thresh + smoothW, halfLambert);
        vec3 litTint = mix(toonShadowTint, vec3(1.0), ramp);
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;

        vec3 H = normalize(V + L);
        float specPow = mix(96.0, 16.0, roughness);
        float specTerm = pow(max(dot(N, H), 0.0), specPow) * shadow;
        float specStep = smoothstep(0.45, 0.55, specTerm) * (1.0 - roughness * 0.7);

        Lo += (albedo * litTint + vec3(specStep * 0.45)) * radiance * 0.28;
    }

    if (scene.clusterParams.x > 0.5 && scene.clusterParams.w > 0.5) {
        vec4 clipP = scene.viewProj * vec4(inWorldPos, 1.0);
        vec2 ndc = clipP.xy / max(abs(clipP.w), 1e-5);
        vec2 uvNdc = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        vec3 viewP = (scene.view * vec4(inWorldPos, 1.0)).xyz;
        float viewDepth = max(-viewP.z, scene.clusterParams.y);
        float nearP = max(scene.clusterParams.y, 0.01);
        float farP = max(scene.clusterParams.z, nearP + 1.0);
        uint cx = uint(clamp(floor(uvNdc.x * 16.0), 0.0, 15.0));
        uint cy = uint(clamp(floor(uvNdc.y * 9.0), 0.0, 8.0));
        float zNorm = log(viewDepth / nearP) / log(farP / nearP);
        uint cz = uint(clamp(floor(zNorm * 24.0), 0.0, 23.0));
        uint cIdx = cz * (16u * 9u) + cy * 16u + cx;
        uvec2 cInfo = clusterGrid[cIdx];
        uint cCount = min(cInfo.y, 64u);
        for (uint k = 0u; k < cCount; ++k) {
            LightGpu light = clusterLights[clusterIndices[cInfo.x + k]];
            int type = int(light.positionType.w);
            vec3 toLight = light.positionType.xyz - inWorldPos;
            float range = max(light.directionRange.w, 0.1);
            float distSq = dot(toLight, toLight);
            if (distSq >= range * range) continue;
            float dist = sqrt(distSq);
            vec3 L = toLight / max(dist, 1e-4);
            float ratio = dist / range;
            float falloff = clamp(1.0 - ratio * ratio * ratio * ratio, 0.0, 1.0);
            float attenuation = (falloff * falloff) / max(distSq, 1.0);
            if (type == 2) {
                float theta = dot(-L, SafeNormalize(light.directionRange.xyz, vec3(0.0, -1.0, 0.0)));
                float eps = max(light.spotParams.x - light.spotParams.y, 1e-4);
                attenuation *= clamp((theta - light.spotParams.y) / eps, 0.0, 1.0);
            }
            float halfLambert = dot(N, L) * 0.5 + 0.5;
            float ramp = smoothstep(thresh - smoothW, thresh + smoothW, halfLambert);
            vec3 litTint = mix(toonShadowTint, vec3(1.0), ramp);
            vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;
            vec3 H = SafeNormalize(V + L, N);
            float specPow = mix(96.0, 16.0, roughness);
            float specTerm = pow(max(dot(N, H), 0.0), specPow);
            float specStep = smoothstep(0.45, 0.55, specTerm) * (1.0 - roughness * 0.7);
            Lo += (albedo * litTint + vec3(specStep * 0.45)) * radiance * 0.28;
        }
    }

    vec3 rotN = RotateY(N, scene.shadowParams.w);
    vec3 irradiance = texture(samplerCube(uIrradianceMap, uClampSampler), rotN).rgb;
    vec3 ambient = irradiance * albedo * 0.22 * iblIntensity * totalAo;

    float rim = pow(clamp(1.0 - NdotV, 0.0, 1.0), max(obj.rimParams.w, 0.5)) * obj.waterRimExtra.x;
    vec3 rimLight = SrgbToLinear(obj.rimParams.rgb) * rim;

    vec3 finalColor = ApplyDistanceFog(ambient + Lo + rimLight + emissive);
    outColor = vec4(finalColor, baseColor.a);
#else
    // 6. 标准 Cook-Torrance GGX PBR 着色模型
    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    vec3 Lo = vec3(0.0);
    int lightCount = int(scene.renderFlags.z);
    for (int i = 0; i < 16; ++i) {
        if (i >= lightCount) break;
        LightGpu light = scene.lights[i];
        int type = int(light.positionType.w);

        vec3 L = vec3(0.0);
        float attenuation = 1.0;
        float shadow = 1.0;

        if (type == 0) {
            L = normalize(-light.directionRange.xyz);
            if (light.spotParams.z > 0.5) {
                shadow = ComputeShadowFactor(inWorldPos, N, L, obj.extraFlags.z);
            }
        } else {
            vec3 toLight = light.positionType.xyz - inWorldPos;
            float range = max(light.directionRange.w, 0.1);
            float distSq = dot(toLight, toLight);
            if (distSq >= range * range) continue;
            float dist = sqrt(distSq);
            L = toLight / max(dist, 1e-4);
            float ratio = dist / range;
            float falloff = clamp(1.0 - ratio * ratio * ratio * ratio, 0.0, 1.0);
            attenuation = (falloff * falloff) / max(distSq, 1.0);

            if (type == 2) {
                float theta = dot(-L, normalize(light.directionRange.xyz));
                float epsilon = max(light.spotParams.x - light.spotParams.y, 1e-4);
                attenuation *= clamp((theta - light.spotParams.y) / epsilon, 0.0, 1.0);
            }
        }

        vec3 H = normalize(V + L);
        float NdotL = max(dot(N, L), 0.0);
        if (NdotL <= 0.0) continue;

        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;
        float NDF = DistributionGGX(N, H, roughness);
        float G = GeometrySmith(N, V, L, roughness);
        vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);

        vec3 specular = (NDF * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
        vec3 kS = F;
        vec3 kD = (vec3(1.0) - kS) * (1.0 - metallic);

        Lo += (kD * albedo / kPi + specular) * radiance * NdotL * shadow;
    }

    if (scene.clusterParams.x > 0.5 && scene.clusterParams.w > 0.5) {
        vec4 clipP = scene.viewProj * vec4(inWorldPos, 1.0);
        vec2 ndc = clipP.xy / max(abs(clipP.w), 1e-5);
        vec2 uvNdc = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        vec3 viewP = (scene.view * vec4(inWorldPos, 1.0)).xyz;
        float viewDepth = max(-viewP.z, scene.clusterParams.y);
        float nearP = max(scene.clusterParams.y, 0.01);
        float farP = max(scene.clusterParams.z, nearP + 1.0);
        uint cx = uint(clamp(floor(uvNdc.x * 16.0), 0.0, 15.0));
        uint cy = uint(clamp(floor(uvNdc.y * 9.0), 0.0, 8.0));
        float zNorm = log(viewDepth / nearP) / log(farP / nearP);
        uint cz = uint(clamp(floor(zNorm * 24.0), 0.0, 23.0));
        uint cIdx = cz * (16u * 9u) + cy * 16u + cx;
        uvec2 cInfo = clusterGrid[cIdx];
        uint cCount = min(cInfo.y, 64u);
        for (uint k = 0u; k < cCount; ++k) {
            LightGpu light = clusterLights[clusterIndices[cInfo.x + k]];
            int type = int(light.positionType.w);
            vec3 toLight = light.positionType.xyz - inWorldPos;
            float range = max(light.directionRange.w, 0.1);
            float distSq = dot(toLight, toLight);
            if (distSq >= range * range) continue;
            float dist = sqrt(distSq);
            vec3 L = toLight / max(dist, 1e-4);
            float ratio = dist / range;
            float falloff = clamp(1.0 - ratio * ratio * ratio * ratio, 0.0, 1.0);
            float attenuation = (falloff * falloff) / max(distSq, 1.0);
            if (type == 2) {
                float theta = dot(-L, SafeNormalize(light.directionRange.xyz, vec3(0.0, -1.0, 0.0)));
                float epsilon = max(light.spotParams.x - light.spotParams.y, 1e-4);
                attenuation *= clamp((theta - light.spotParams.y) / epsilon, 0.0, 1.0);
            }
            vec3 H = SafeNormalize(V + L, N);
            float NdotL = max(dot(N, L), 0.0);
            if (NdotL <= 0.0) continue;
            vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;
            float NDF = DistributionGGX(N, H, roughness);
            float G = GeometrySmith(N, V, L, roughness);
            vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);
            vec3 specular = (NDF * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
            vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
            Lo += (kD * albedo / kPi + specular) * radiance * NdotL;
        }
    }

    vec3 rotN = RotateY(N, scene.shadowParams.w);
    vec3 R = reflect(-V, N);
    vec3 rotR = RotateY(R, scene.shadowParams.w);

    vec3 F_ibl = FresnelSchlickRoughness(NdotV, F0, roughness);
    vec3 kS_ibl = F_ibl;
    vec3 kD_ibl = (vec3(1.0) - kS_ibl) * (1.0 - metallic);

    vec3 irradiance = texture(samplerCube(uIrradianceMap, uClampSampler), rotN).rgb;
    vec3 diffuseIbl = irradiance * albedo;

    const float kMaxMip = 4.0;
    vec3 prefiltered = textureLod(samplerCube(uPrefilterMap, uClampSampler), rotR, roughness * kMaxMip).rgb;
    vec2 brdf = texture(sampler2D(uBrdfLut, uClampSampler), vec2(NdotV, roughness)).rg;
    vec3 specularIbl = prefiltered * (F_ibl * brdf.x + brdf.y);

    vec3 ambient = (kD_ibl * diffuseIbl * totalAo + specularIbl * mix(1.0, totalAo, 0.35)) * iblIntensity;
    vec3 finalColor = ApplyDistanceFog(ambient + Lo + emissive);
    outColor = vec4(finalColor, baseColor.a);
#endif
#endif
#endif
}
