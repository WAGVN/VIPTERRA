#version 450
// =============================================================================
// pbr_forward.frag
// 用途：生产级 Cook-Torrance GGX PBR 片元着色器
// 特性：
//   - 完整 glTF 2.0 金属-粗糙度工作流（5 张 PBR 贴图 + 法线切线空间）
//   - Split-Sum IBL（Poly Haven HDRI 漫反射辐照度 + 镜面预滤波 + BRDF LUT）
//   - 多光源支持（方向光 / 点光源 / 聚光灯，最多 16 盏）
//   - 16-tap Poisson Disk PCF 软阴影贴图
//   - SSAO 环境光遮蔽融合
// =============================================================================

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inWorldTangent;
layout(location = 4) in vec4 inLightSpacePos;
layout(location = 5) in vec4 inVertexColor;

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
    mat4 lightViewProj;
    vec4 cameraPos;      // w = iblIntensity
    vec4 renderFlags;    // x = enableShadows, y = enableSSAO, z = lightCount, w = ssaoStrength
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowMapSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff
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

layout(set = 1, binding = 0) uniform ObjectUBO {
    mat4 model;
    mat4 normalMat;
    vec4 baseColorFactor;
    vec4 materialParams;  // x = metallic, y = roughness, z = normalScale, w = occlusionStrength
    vec4 emissiveAlpha;   // rgb = emissiveFactor, w = alphaCutoff
    vec4 texFlags;        // x = hasBase, y = hasNormal, z = hasMR, w = hasAO
    vec4 extraFlags;      // x = hasEmissive, y = alphaMode, z = receiveShadows, w = nearestFilter
    vec4 uvTransform;     // xy = uvScale, zw = uvOffset
} obj;

vec4 SampleTex(texture2D tex, vec2 uv) {
    if (obj.extraFlags.w > 0.5) {
        return texture(sampler2D(tex, uNearestSampler), uv);
    }
    return texture(sampler2D(tex, uRepeatSampler), uv);
}

layout(set = 1, binding = 1) uniform texture2D uBaseColorTex;
layout(set = 1, binding = 2) uniform texture2D uNormalTex;
layout(set = 1, binding = 3) uniform texture2D uMetallicRoughnessTex;
layout(set = 1, binding = 4) uniform texture2D uOcclusionTex;
layout(set = 1, binding = 5) uniform texture2D uEmissiveTex;

const float kPi = 3.14159265359;

// 16 点泊松圆盘偏移（用于柔和自然的 PCF 阴影边缘）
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

// 绕 Y 轴旋转环境采样方向
vec3 RotateY(vec3 v, float rad) {
    float c = cos(rad);
    float s = sin(rad);
    return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

// sRGB -> Linear 转换
vec3 SrgbToLinear(vec3 c) {
    return pow(max(c, vec3(0.0)), vec3(2.2));
}

// GGX 法线分布函数（NDF）
float DistributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float denom = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
    return a2 / max(kPi * denom * denom, 1e-6);
}

// Smith-Schlick GGX 几何遮蔽函数
float GeometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / max(NdotV * (1.0 - k) + k, 1e-6);
}

float GeometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    return GeometrySchlickGGX(max(dot(N, V), 0.0), roughness)
         * GeometrySchlickGGX(max(dot(N, L), 0.0), roughness);
}

// Schlick 菲涅耳近似
vec3 FresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 FresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness) {
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// 计算 16-tap Poisson PCF 软阴影因子（1 = 完全照亮，0 = 完全阴影）
float ComputeShadowFactor(vec4 lightSpacePos, vec3 N, vec3 L) {
    if (scene.renderFlags.x < 0.5 || obj.extraFlags.z < 0.5) return 1.0;

    vec3 projCoords = lightSpacePos.xyz / max(lightSpacePos.w, 1e-5);
    // lightProj 已通过 BuildVulkanOrtho 翻转 Y，projCoords.xy 已为 Vulkan NDC，直接映射至 [0,1]
    vec2 shadowUV = projCoords.xy * 0.5 + 0.5;
    float currentDepth = projCoords.z;

    if (shadowUV.x < 0.0 || shadowUV.x > 1.0 || shadowUV.y < 0.0 || shadowUV.y > 1.0 || currentDepth > 1.0 || currentDepth < 0.0) {
        return 1.0;
    }

    // 随入射角自适应增大偏移，抑制阴影痤疮（Shadow Acne）
    float bias = max(scene.shadowParams.x * (1.0 - max(dot(N, L), 0.0)), scene.shadowParams.x * 0.45);
    float spread = scene.shadowParams.z * 2.2;

    float lit = 0.0;
    for (int i = 0; i < 16; ++i) {
        float closestDepth = texture(sampler2D(uShadowMap, uShadowSampler), shadowUV + kPoissonDisk[i] * spread).r;
        lit += (currentDepth - bias <= closestDepth) ? 1.0 : 0.0;
    }
    return lit / 16.0;
}

void main() {
    // 1. 采样 BaseColor（乘以顶点色，用于体素平滑 AO/光照染色与模型顶点色）与 Alpha 裁切
    vec4 baseColor = obj.baseColorFactor * inVertexColor;
    if (obj.texFlags.x > 0.5) {
        vec4 texBase = SampleTex(uBaseColorTex, inUV);
        baseColor.rgb *= SrgbToLinear(texBase.rgb);
        baseColor.a *= texBase.a;
    }
    if (obj.extraFlags.y > 0.5 && obj.extraFlags.y < 1.5 && baseColor.a < obj.emissiveAlpha.w) {
        discard;
    }
    vec3 albedo = baseColor.rgb;

    // 2. 采样金属度与粗糙度（glTF 规范：G=Roughness, B=Metallic）
    float metallic = obj.materialParams.x;
    float roughness = obj.materialParams.y;
    if (obj.texFlags.z > 0.5) {
        vec3 mrSample = SampleTex(uMetallicRoughnessTex, inUV).rgb;
        roughness *= mrSample.g;
        metallic *= mrSample.b;
    }
    roughness = clamp(roughness, 0.04, 1.0);
    metallic = clamp(metallic, 0.0, 1.0);

    // 3. 法线计算（支持切线空间法线贴图与双面翻转）
    vec3 N = normalize(inWorldNormal);
    if (!gl_FrontFacing) N = -N;
    if (obj.texFlags.y > 0.5) {
        vec3 T = normalize(inWorldTangent.xyz - N * dot(N, inWorldTangent.xyz));
        vec3 B = normalize(cross(N, T)) * inWorldTangent.w;
        mat3 TBN = mat3(T, B, N);
        vec3 nMap = SampleTex(uNormalTex, inUV).xyz * 2.0 - 1.0;
        nMap.xy *= obj.materialParams.z;
        N = normalize(TBN * nMap);
    }

    vec3 V = normalize(scene.cameraPos.xyz - inWorldPos);
    float NdotV = max(dot(N, V), 1e-4);

    // 电介质基础反射率取 0.04，金属反射率等于 albedo
    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    // 4. 直接光照累计（Cook-Torrance BRDF）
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
            // 方向光
            L = normalize(-light.directionRange.xyz);
            if (light.spotParams.z > 0.5) {
                shadow = ComputeShadowFactor(inLightSpacePos, N, L);
            }
        } else {
            // 点光 / 聚光灯
            vec3 toLight = light.positionType.xyz - inWorldPos;
            float dist = length(toLight);
            L = toLight / max(dist, 1e-4);
            float range = max(light.directionRange.w, 0.1);
            float falloff = clamp(1.0 - pow(dist / range, 4.0), 0.0, 1.0);
            attenuation = (falloff * falloff) / max(dist * dist, 1.0);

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

    // 5. 环境光照明（Split-Sum IBL + 材质 AO + 屏幕空间 SSAO）
    float matAo = 1.0;
    if (obj.texFlags.w > 0.5) {
        float aoSample = SampleTex(uOcclusionTex, inUV).r;
        matAo = mix(1.0, aoSample, obj.materialParams.w);
    }

    float ssao = 1.0;
    if (scene.renderFlags.y > 0.5) {
        vec2 screenUV = gl_FragCoord.xy * scene.screenParams.xy;
        float rawAo = texture(sampler2D(uSsaoMap, uClampSampler), screenUV).r;
        ssao = mix(1.0, rawAo, scene.renderFlags.w);
    }
    float totalAo = clamp(matAo * ssao, 0.0, 1.0);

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

    float iblIntensity = scene.cameraPos.w;
    vec3 ambient = (kD_ibl * diffuseIbl + specularIbl * mix(1.0, totalAo, 0.35)) * iblIntensity * totalAo;

    // 6. 自发光
    vec3 emissive = obj.emissiveAlpha.rgb;
    if (obj.extraFlags.x > 0.5) {
        emissive *= SrgbToLinear(SampleTex(uEmissiveTex, inUV).rgb);
    }

    vec3 finalColor = ambient + Lo + emissive;
    if (scene.fogParams1.w > 0.5) {
        float viewDist = max(0.0, length(scene.cameraPos.xyz - inWorldPos) - scene.fogParams2.y);
        float heightAtten = exp(-max(0.0, inWorldPos.y) * max(0.0, scene.fogParams2.z));
        float fogFactor = clamp(1.0 - exp(-viewDist * scene.fogParams2.x * heightAtten), 0.0, 1.0);
        finalColor = mix(finalColor, scene.fogParams1.rgb, fogFactor);
    }
    outColor = vec4(finalColor, baseColor.a);
}
