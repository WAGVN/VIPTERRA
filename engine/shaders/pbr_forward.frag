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
    vec3 N = normalize(inWorldNormal);
    if (!gl_FrontFacing) N = -N;
    if (obj.texFlags.y > 0.5) {
        vec3 T = normalize(inWorldTangent.xyz - N * dot(N, inWorldTangent.xyz));
        vec3 B = normalize(cross(N, T)) * inWorldTangent.w;
        mat3 TBN = mat3(T, B, N);
        vec3 nMap = texture(sampler2D(uNormalTex, uMaterialSampler), inUV).xyz * 2.0 - 1.0;
        nMap.xy *= obj.materialParams.z;
        N = normalize(TBN * nMap);
    }

    vec3 V = normalize(scene.cameraPos.xyz - inWorldPos);
    float NdotV = max(dot(N, V), 1e-4);
    float iblIntensity = scene.cameraPos.w * max(scene.timeParams.y, 0.05);

#if VIPTERRA_SHADING_MODEL == 3
    // 4. 动态水体着色模型
    float t = scene.timeParams.x * obj.waterRimExtra.z;
    float sc = max(obj.waterRimExtra.y, 0.1);
    vec2 p = inWorldPos.xz * sc;
    float wx = sin(p.x * 2.1 + t * 1.7) * 0.08 + cos(p.y * 3.3 - t * 1.3) * 0.06;
    float wz = cos(p.y * 2.5 + t * 1.5) * 0.08 + sin(p.x * 2.9 + t * 1.9) * 0.06;
    N = normalize(N + vec3(wx, 0.0, wz));
    NdotV = max(dot(N, V), 1e-4);
    vec3 R = RotateY(reflect(-V, N), scene.shadowParams.w);
    vec3 envRefl = textureLod(samplerCube(uPrefilterMap, uClampSampler), R, 0.4).rgb * iblIntensity;
    float fresnel = 0.02 + 0.98 * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);

    vec3 sunSpec = vec3(0.0);
    int lightCount = int(scene.renderFlags.z);
    for (int i = 0; i < 16; ++i) {
        if (i >= lightCount) break;
        if (int(scene.lights[i].positionType.w) == 0) {
            vec3 L = normalize(-scene.lights[i].directionRange.xyz);
            vec3 H = normalize(V + L);
            float spec = pow(max(dot(N, H), 0.0), 160.0);
            sunSpec += scene.lights[i].colorIntensity.rgb * scene.lights[i].colorIntensity.w * spec * 2.2;
        }
    }
    vec3 waterCol = mix(albedo * (0.45 + 0.55 * iblIntensity), envRefl, clamp(fresnel * 1.15, 0.08, 0.92)) + sunSpec + emissive;
    float waterAlpha = clamp(baseColor.a * 0.72 + fresnel * 0.48, 0.38, 0.94);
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
        vec2 uvNdc = (clipP.xy / max(abs(clipP.w), 1e-5)) * 0.5 + 0.5;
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
                float theta = dot(-L, normalize(light.directionRange.xyz));
                float epsilon = max(light.spotParams.x - light.spotParams.y, 1e-4);
                attenuation *= clamp((theta - light.spotParams.y) / epsilon, 0.0, 1.0);
            }
            vec3 H = normalize(V + L);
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

    vec3 ambient = (kD_ibl * diffuseIbl + specularIbl * mix(1.0, totalAo, 0.35)) * iblIntensity * totalAo;
    vec3 finalColor = ApplyDistanceFog(ambient + Lo + emissive);
    outColor = vec4(finalColor, baseColor.a);
#endif
#endif
#endif
}
