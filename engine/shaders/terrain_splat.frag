#version 450
// =============================================================================
// terrain_splat.frag
// 用途：4 层 RGBA 权重 Splatmap PBR 地形片元着色器（textureGrad 稀疏层跳过 + ArrayShadow CSM）
// =============================================================================

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUV;

layout(location = 0) out vec4 outColor;

struct LightGpu {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotParams;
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

layout(std430, set = 0, binding = 12) readonly buffer ClusterLightGrid {
    uvec2 clusterGrid[];
};

layout(std430, set = 0, binding = 13) readonly buffer ClusterLightIndices {
    uint clusterIndices[];
};

layout(std430, set = 0, binding = 14) readonly buffer ClusterLightData {
    LightGpu clusterLights[];
};

layout(set = 1, binding = 0) uniform TerrainObjUBO {
    mat4 model;
    mat4 normalMat;
    vec4 layerUvScales;
    vec4 layerRoughness;
    vec4 flags; // x = hasSplat, y = receiveShadows
} terrain;

layout(set = 1, binding = 1) uniform texture2D uSplatMap;
layout(set = 1, binding = 2) uniform texture2D uLayer0Tex;
layout(set = 1, binding = 3) uniform texture2D uLayer1Tex;
layout(set = 1, binding = 4) uniform texture2D uLayer2Tex;
layout(set = 1, binding = 5) uniform texture2D uLayer3Tex;

const float kPi = 3.14159265359;
const vec2 kPoissonDisk[8] = vec2[](
    vec2(-0.94201624, -0.39906216), vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870), vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432), vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845), vec2( 0.97484398,  0.75648379)
);

vec3 SafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : fallback;
}

vec3 RotateY(vec3 v, float rad) {
    float c = cos(rad); float s = sin(rad);
    return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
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

float ComputeShadowFactor(vec3 worldPos, vec3 N, vec3 L) {
    if (scene.renderFlags.x < 0.5 || terrain.flags.y < 0.5) return 1.0;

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

void main() {
    // 计算一次屏幕空间导数供各层 textureGrad 复用，确保非均匀控制流下 mip 梯度安全
    vec2 duvdx = dFdx(inUV);
    vec2 duvdy = dFdy(inUV);

    vec4 w = vec4(1.0, 0.0, 0.0, 0.0);
    if (terrain.flags.x > 0.5) {
        w = texture(sampler2D(uSplatMap, uClampSampler), inUV);
    } else {
        float slope = 1.0 - clamp(inWorldNormal.y, 0.0, 1.0);
        float rockW = smoothstep(0.15, 0.45, slope);
        w = vec4(1.0 - rockW, rockW, 0.0, 0.0);
    }
    float wSum = max(w.r + w.g + w.b + w.a, 1e-4);
    w /= wSum;

    // 稀疏 Splat 权重采样：权重 <= 0.004 时跳过对应纹理读取（硬件 SRGBA8_UNORM 已自动解码至线性空间）
    vec3 albedo = vec3(0.0);
    if (w.r > 0.004) albedo += textureGrad(sampler2D(uLayer0Tex, uRepeatSampler), inUV * terrain.layerUvScales.x, duvdx * terrain.layerUvScales.x, duvdy * terrain.layerUvScales.x).rgb * w.r;
    if (w.g > 0.004) albedo += textureGrad(sampler2D(uLayer1Tex, uRepeatSampler), inUV * terrain.layerUvScales.y, duvdx * terrain.layerUvScales.y, duvdy * terrain.layerUvScales.y).rgb * w.g;
    if (w.b > 0.004) albedo += textureGrad(sampler2D(uLayer2Tex, uRepeatSampler), inUV * terrain.layerUvScales.z, duvdx * terrain.layerUvScales.z, duvdy * terrain.layerUvScales.z).rgb * w.b;
    if (w.a > 0.004) albedo += textureGrad(sampler2D(uLayer3Tex, uRepeatSampler), inUV * terrain.layerUvScales.w, duvdx * terrain.layerUvScales.w, duvdy * terrain.layerUvScales.w).rgb * w.a;

    float roughness = clamp(dot(terrain.layerRoughness, w), 0.08, 1.0);

    vec3 N = normalize(inWorldNormal);
    vec3 V = normalize(scene.cameraPos.xyz - inWorldPos);
    float NdotV = max(dot(N, V), 1e-4);
    vec3 F0 = vec3(0.04);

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
            if (light.spotParams.z > 0.5) shadow = ComputeShadowFactor(inWorldPos, N, L);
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
        vec3 H = normalize(V + L);
        float NdotL = max(dot(N, L), 0.0);
        if (NdotL <= 0.0) continue;
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;
        float NDF = DistributionGGX(N, H, roughness);
        float G = GeometrySmith(N, V, L, roughness);
        vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);
        vec3 specular = (NDF * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
        Lo += ((vec3(1.0) - F) * albedo / kPi + specular) * radiance * NdotL * shadow;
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
            vec3 H = SafeNormalize(V + L, N);
            float NdotL = max(dot(N, L), 0.0);
            if (NdotL <= 0.0) continue;
            vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.w * attenuation;
            float NDF = DistributionGGX(N, H, roughness);
            float G = GeometrySmith(N, V, L, roughness);
            vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);
            vec3 specular = (NDF * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
            Lo += ((vec3(1.0) - F) * albedo / kPi + specular) * radiance * NdotL;
        }
    }

    float ssao = 1.0;
    if (scene.renderFlags.y > 0.5) {
        vec2 screenUV = gl_FragCoord.xy * scene.screenParams.xy;
        ssao = mix(1.0, texture(sampler2D(uSsaoMap, uClampSampler), screenUV).r, scene.renderFlags.w);
    }

    vec3 rotN = RotateY(N, scene.shadowParams.w);
    vec3 rotR = RotateY(reflect(-V, N), scene.shadowParams.w);
    vec3 F_ibl = FresnelSchlickRoughness(NdotV, F0, roughness);
    vec3 diffuseIbl = texture(samplerCube(uIrradianceMap, uClampSampler), rotN).rgb * albedo;
    vec3 prefiltered = textureLod(samplerCube(uPrefilterMap, uClampSampler), rotR, roughness * 4.0).rgb;
    vec2 brdf = texture(sampler2D(uBrdfLut, uClampSampler), vec2(NdotV, roughness)).rg;
    vec3 specularIbl = prefiltered * (F_ibl * brdf.x + brdf.y);

    float iblIntensity = scene.cameraPos.w * max(scene.timeParams.y, 0.05);
    vec3 ambient = ((vec3(1.0) - F_ibl) * diffuseIbl * ssao + specularIbl * mix(1.0, ssao, 0.35)) * iblIntensity;
    vec3 finalColor = ambient + Lo;
    if (scene.fogParams1.w > 0.5) {
        float viewDist = max(0.0, length(scene.cameraPos.xyz - inWorldPos) - scene.fogParams2.y);
        float heightAtten = exp(-max(0.0, inWorldPos.y) * max(0.0, scene.fogParams2.z));
        float fogFactor = clamp(1.0 - exp(-viewDist * scene.fogParams2.x * heightAtten), 0.0, 1.0);
        finalColor = mix(finalColor, scene.fogParams1.rgb, fogFactor);
    }
    outColor = vec4(finalColor, 1.0);
}
