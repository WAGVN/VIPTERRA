#version 450
// =============================================================================
// pbr_forward.vert
// 用途：前向 PBR 渲染顶点着色器（支持 4 骨骼 GPU 蒙皮、UV 变换、TBN 与阴影空间坐标）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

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
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff
    LightGpu lights[16];
} scene;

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

layout(set = 1, binding = 6) uniform BoneUBO {
    mat4 bones[128];
} boneUbo;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUV;
layout(location = 3) out vec4 outWorldTangent;
layout(location = 4) out vec4 outLightSpacePos;
layout(location = 5) out vec4 outVertexColor;

void main() {
    vec4 localPos = vec4(inPos, 1.0);
    vec3 localNrm = inNormal;
    vec3 localTan = inTangent.xyz;

    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (wSum > 0.001) {
        mat4 skinMat = inWeights.x * boneUbo.bones[min(inJoints.x, 127u)]
                     + inWeights.y * boneUbo.bones[min(inJoints.y, 127u)]
                     + inWeights.z * boneUbo.bones[min(inJoints.z, 127u)]
                     + inWeights.w * boneUbo.bones[min(inJoints.w, 127u)];
        localPos = skinMat * localPos;
        mat3 skinRot = mat3(skinMat);
        localNrm = skinRot * localNrm;
        localTan = skinRot * localTan;
    }

    vec4 worldPos = obj.model * localPos;
    outWorldPos = worldPos.xyz;
    outWorldNormal = normalize(mat3(obj.normalMat) * localNrm);
    outWorldTangent = vec4(normalize(mat3(obj.model) * localTan), inTangent.w);
    outUV = inUV * obj.uvTransform.xy + obj.uvTransform.zw;
    outLightSpacePos = scene.lightViewProj * worldPos;
    outVertexColor = inColor;
    gl_Position = scene.viewProj * worldPos;
}
