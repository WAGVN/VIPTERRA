#version 450
// =============================================================================
// pbr_forward.vert
// 用途：前向 PBR / Toon / Water / Unlit 渲染顶点着色器（SSBO + 伴随矩阵 + 蒙皮）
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
    vec4 outlineColor;     // rgba = 描边颜色
    vec4 voxelFlags;       // x = voxelDynamicLighting (0/1)
};

layout(set = 0, binding = 0) uniform SceneUBO {
    mat4 viewProj;
    mat4 view;
    mat4 proj;
    mat4 cascadeViewProj[4];
    vec4 cascadeSplits;  // 4 级级联阴影划分距离
    vec4 cameraPos;      // xyz = 世界相机位置，w = iblIntensity
    vec4 renderFlags;    // x = enableShadows, y = enableSSAO, z = lightCount, w = ssaoStrength
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowLayerSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff, w = csmBiasScale
    vec4 timeParams;     // x = elapsedTime, y = skyLightMultiplier, z = windDirX, w = windDirZ
    vec4 voxelGrassTint; // w = csmCascadeCount
    vec4 voxelLeavesTint;
    LightGpu lights[16];
    vec4 clusterParams;
} scene;

layout(std430, set = 0, binding = 10) readonly buffer ObjectSSBO {
    ObjectGpu objects[];
};

layout(std430, set = 0, binding = 11) readonly buffer BoneSSBO {
    mat4 bones[];
};

layout(push_constant) uniform DrawPC {
    uvec4 pc;
};

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUV;
layout(location = 3) out vec4 outWorldTangent;
layout(location = 4) out vec4 outVertexColor;

mat3 Adjugate3(mat3 m) {
    float detSign = (dot(m[0], cross(m[1], m[2])) < 0.0) ? -1.0 : 1.0;
    return mat3(cross(m[1], m[2]), cross(m[2], m[0]), cross(m[0], m[1])) * detSign;
}

vec3 SafeNormalize(vec3 v) {
    float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : vec3(0.0, 1.0, 0.0);
}

void main() {
    ObjectGpu obj = objects[pc.x];
    vec4 localPos = vec4(inPos, 1.0);
    mat4 worldMat = obj.model;

    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (pc.y != 0xFFFFFFFFu && wSum > 0.001) {
        uint base = pc.y;
        uint maxBone = (pc.w > 0u) ? (pc.w - 1u) : 127u;
        mat4 skinMat = mat4(0.0);
        if (inWeights.x > 0.0) skinMat += inWeights.x * bones[base + min(inJoints.x, maxBone)];
        if (inWeights.y > 0.0) skinMat += inWeights.y * bones[base + min(inJoints.y, maxBone)];
        if (inWeights.z > 0.0) skinMat += inWeights.z * bones[base + min(inJoints.z, maxBone)];
        if (inWeights.w > 0.0) skinMat += inWeights.w * bones[base + min(inJoints.w, maxBone)];
        localPos = skinMat * localPos;
        worldMat = obj.model * skinMat;
    }

    vec4 worldPos = obj.model * localPos;
    if (obj.styleParams.w > 0.001) {
        float hFactor = clamp(localPos.y, 0.0, 4.0);
        float phase = scene.timeParams.x * obj.toonShadowParams.w + worldPos.x * 0.73 + worldPos.z * 0.51;
        float sway = sin(phase) * obj.styleParams.w * hFactor;
        worldPos.xz += scene.timeParams.zw * sway;
    }

    outWorldPos = worldPos.xyz;
    outWorldNormal = SafeNormalize(Adjugate3(mat3(worldMat)) * inNormal);
    outWorldTangent = vec4(SafeNormalize(mat3(worldMat) * inTangent.xyz), inTangent.w);
    outUV = inUV * obj.uvTransform.xy + obj.uvTransform.zw;
    if (obj.voxelFlags.x > 0.5) {
        vec3 baseTint = inColor.rgb;
        uint tintType = inJoints.z;
        if (tintType == 4u) {
            outVertexColor = vec4(baseTint * vec3(1.0, 0.94, 0.78), inColor.a);
        } else if (tintType == 5u) {
            outVertexColor = vec4(baseTint, 0.75);
        } else {
            float sun = (float(inJoints.x) / 15.0) * scene.timeParams.y;
            float blk = float(inJoints.y) / 15.0;
            float sunTerm = 0.16 + 0.84 * sun;
            vec3 sunRgb = vec3(sunTerm, sunTerm, min(1.0, sunTerm * 1.03));
            vec3 torchRgb = vec3(1.0, 0.78, 0.45) * (blk * 1.15);
            vec3 lightRgb = clamp(max(sunRgb, torchRgb), vec3(0.05), vec3(1.15));
            vec3 seasonTint = vec3(1.0);
            if (tintType == 1u) seasonTint = scene.voxelGrassTint.rgb;
            else if (tintType == 2u) seasonTint = mix(vec3(1.0), scene.voxelGrassTint.rgb, 0.30);
            else if (tintType == 3u) seasonTint = scene.voxelLeavesTint.rgb;
            outVertexColor = vec4(baseTint * seasonTint * lightRgb, inColor.a);
        }
    } else {
        outVertexColor = inColor;
    }
    gl_Position = scene.viewProj * worldPos;
}
