#version 450
// =============================================================================
// terrain_splat.frag
// 用途：4 层 RGBA 权重 Splatmap PBR 地形片元着色器（4 级 CSM + Split-Sum IBL + SSAO）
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
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowMapSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff, w = csmBiasScale
    vec4 timeParams;     // x = elapsedTime, y = skyLightMultiplier, z = windDirX, w = windDirZ
    LightGpu lights[16];
} scene;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform sampler uRepeatSampler;
layout(set = 0, binding = 3) uniform sampler uShadowSampler;
layout(set = 0, binding = 4) uniform textureCube uIrradianceMap;
layout(set = 0, binding = 5) uniform textureCube uPrefilterMap;
layout(set = 0, binding = 6) uniform texture2D uBrdfLut;
layout(set = 0, binding = 7) uniform texture2D uShadowMap;
layout(set = 0, binding = 8) uniform texture2D uSsaoMap;
layout(set = 0, binding = 9) uniform sampler uNearestSampler;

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
const vec2 kPoissonDisk[16] = vec2[](
    vec2(-0.94201624, -0.39906216), vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870), vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432), vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845), vec2( 0.97484398,  0.75648379),
    vec2( 0.44323325, -0.97511554), vec2( 0.53742981, -0.47373420),
    vec2(-0.26496911, -0.41893023), vec2( 0.79197514,  0.19090188),
    vec2(-0.24188840,  0.99706507), vec2(-0.81409955,  0.91437590),
    vec2( 0.19984126,  0.78641367), vec2( 0.14383161, -0.14100790)
);

vec3 SrgbToLinear(vec3 c) { return pow(max(c, vec3(0.0)), vec3(2.2)); }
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
    int cascadeIdx = 0;
    if (viewDepth > scene.cascadeSplits.x) cascadeIdx = 1;
    if (viewDepth > scene.cascadeSplits.y) cascadeIdx = 2;
    if (viewDepth > scene.cascadeSplits.z) cascadeIdx = 3;
    if (viewDepth > scene.cascadeSplits.w) return 1.0;

    vec4 lightSpacePos = scene.cascadeViewProj[cascadeIdx] * vec4(worldPos, 1.0);
    vec3 projCoords = lightSpacePos.xyz / max(lightSpacePos.w, 1e-5);
    vec2 localUV = projCoords.xy * 0.5 + 0.5;
    float currentDepth = projCoords.z;
    if (localUV.x < 0.0 || localUV.x > 1.0 || localUV.y < 0.0 || localUV.y > 1.0 || currentDepth > 1.0 || currentDepth < 0.0) {
        return 1.0;
    }

    vec2 qMin = vec2(float(cascadeIdx % 2) * 0.5, float(cascadeIdx / 2) * 0.5);
    vec2 qMax = qMin + vec2(0.5);
    vec2 shadowUV = qMin + localUV * 0.5;
    float margin = scene.shadowParams.z * 2.5;

    float csmBiasMul = (1.0 + float(cascadeIdx) * 0.45) * max(scene.fogParams2.w, 0.1);
    float bias = max(scene.shadowParams.x * (1.0 - max(dot(N, L), 0.0)), scene.shadowParams.x * 0.45) * csmBiasMul;
    float spread = scene.shadowParams.z * 2.0;

    float lit = 0.0;
    for (int i = 0; i < 16; ++i) {
        vec2 suv = clamp(shadowUV + kPoissonDisk[i] * spread, qMin + margin, qMax - margin);
        float closestDepth = texture(sampler2D(uShadowMap, uShadowSampler), suv).r;
        lit += (currentDepth - bias <= closestDepth) ? 1.0 : 0.0;
    }
    return lit / 16.0;
}

void main() {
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

    vec3 c0 = SrgbToLinear(texture(sampler2D(uLayer0Tex, uRepeatSampler), inUV * terrain.layerUvScales.x).rgb);
    vec3 c1 = SrgbToLinear(texture(sampler2D(uLayer1Tex, uRepeatSampler), inUV * terrain.layerUvScales.y).rgb);
    vec3 c2 = SrgbToLinear(texture(sampler2D(uLayer2Tex, uRepeatSampler), inUV * terrain.layerUvScales.z).rgb);
    vec3 c3 = SrgbToLinear(texture(sampler2D(uLayer3Tex, uRepeatSampler), inUV * terrain.layerUvScales.w).rgb);

    vec3 albedo = c0 * w.r + c1 * w.g + c2 * w.b + c3 * w.a;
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
            float dist = length(toLight);
            L = toLight / max(dist, 1e-4);
            float range = max(light.directionRange.w, 0.1);
            float falloff = clamp(1.0 - pow(dist / range, 4.0), 0.0, 1.0);
            attenuation = (falloff * falloff) / max(dist * dist, 1.0);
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
    vec3 ambient = ((vec3(1.0) - F_ibl) * diffuseIbl + specularIbl * mix(1.0, ssao, 0.35)) * iblIntensity * ssao;
    vec3 finalColor = ambient + Lo;
    if (scene.fogParams1.w > 0.5) {
        float viewDist = max(0.0, length(scene.cameraPos.xyz - inWorldPos) - scene.fogParams2.y);
        float heightAtten = exp(-max(0.0, inWorldPos.y) * max(0.0, scene.fogParams2.z));
        float fogFactor = clamp(1.0 - exp(-viewDist * scene.fogParams2.x * heightAtten), 0.0, 1.0);
        finalColor = mix(finalColor, scene.fogParams1.rgb, fogFactor);
    }
    outColor = vec4(finalColor, 1.0);
}
