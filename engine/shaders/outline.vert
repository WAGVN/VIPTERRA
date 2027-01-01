#version 450
// =============================================================================
// outline.vert
// 用途：二次元背面法线挤出描边顶点着色器（SSBO + 伴随矩阵 + 4 骨骼蒙皮）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

struct LightGpu {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotParams;
};

struct ObjectGpu {
    mat4 model;
    vec4 baseColorFactor;
    vec4 materialParams;
    vec4 emissiveAlpha;
    vec4 texFlags;
    vec4 extraFlags;
    vec4 uvTransform;
    vec4 styleParams;
    vec4 toonShadowParams;
    vec4 rimParams;
    vec4 waterRimExtra; // w = outlineWidth
    vec4 outlineColor;
    vec4 voxelFlags;
};

layout(set = 0, binding = 0) uniform SceneUBO {
    mat4 viewProj;
    mat4 view;
    mat4 proj;
    mat4 cascadeViewProj[4];
    vec4 cascadeSplits;
    vec4 cameraPos;
    vec4 renderFlags;
    vec4 shadowParams;
    vec4 screenParams;
    vec4 fogParams1;
    vec4 fogParams2;
    vec4 timeParams;
    vec4 voxelGrassTint;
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
    vec3 worldNormal = SafeNormalize(Adjugate3(mat3(worldMat)) * inNormal);
    float dist = length(scene.cameraPos.xyz - worldPos.xyz);
    float extrude = obj.waterRimExtra.w * clamp(dist * 0.14, 0.4, 2.5);
    worldPos.xyz += worldNormal * extrude;
    gl_Position = scene.viewProj * worldPos;
}
