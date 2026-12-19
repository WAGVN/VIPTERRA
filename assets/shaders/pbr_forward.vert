#version 450
// =============================================================================
// pbr_forward.vert
// 用途：前向 PBR 渲染顶点着色器（输出世界空间坐标、TBN 基矩阵、UV 与阴影空间坐标）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;

struct LightGpu {
    vec4 positionType;   // xyz = 位置（方向光为方向），w = 类型(0=Dir,1=Point,2=Spot)
    vec4 directionRange; // xyz = 朝向，w = 范围
    vec4 colorIntensity; // rgb = 颜色，w = 强度
    vec4 spotParams;     // x = cosInner, y = cosOuter, z = castShadows
};

layout(set = 0, binding = 0) uniform SceneUBO {
    mat4 viewProj;
    mat4 view;
    mat4 proj;
    mat4 lightViewProj;
    vec4 cameraPos;      // xyz = 世界相机位置，w = iblIntensity
    vec4 renderFlags;    // x = enableShadows, y = enableSSAO, z = lightCount, w = ssaoStrength
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowMapSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    LightGpu lights[16];
} scene;

layout(set = 1, binding = 0) uniform ObjectUBO {
    mat4 model;
    mat4 normalMat;
    vec4 baseColorFactor;
    vec4 materialParams;  // x = metallic, y = roughness, z = normalScale, w = occlusionStrength
    vec4 emissiveAlpha;   // rgb = emissiveFactor, w = alphaCutoff
    vec4 texFlags;        // x = hasBase, y = hasNormal, z = hasMR, w = hasAO
    vec4 extraFlags;      // x = hasEmissive, y = alphaMode, z = receiveShadows
} obj;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUV;
layout(location = 3) out vec4 outWorldTangent;
layout(location = 4) out vec4 outLightSpacePos;

void main() {
    vec4 worldPos = obj.model * vec4(inPos, 1.0);
    outWorldPos = worldPos.xyz;
    outWorldNormal = normalize(mat3(obj.normalMat) * inNormal);
    outWorldTangent = vec4(normalize(mat3(obj.model) * inTangent.xyz), inTangent.w);
    outUV = inUV;
    outLightSpacePos = scene.lightViewProj * worldPos;
    gl_Position = scene.viewProj * worldPos;
}
