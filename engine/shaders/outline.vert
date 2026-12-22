#version 450
// =============================================================================
// outline.vert
// 用途：二次元背面法线挤出描边顶点着色器（支持 4 骨骼蒙皮与距离自适应厚度）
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
    LightGpu lights[16];
} scene;

layout(set = 1, binding = 0) uniform ObjectUBO {
    mat4 model;
    mat4 normalMat;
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
} obj;

layout(set = 1, binding = 6) uniform BoneUBO {
    mat4 bones[128];
} boneUbo;

void main() {
    vec4 localPos = vec4(inPos, 1.0);
    vec3 localNrm = inNormal;
    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (wSum > 0.001) {
        mat4 skinMat = inWeights.x * boneUbo.bones[min(inJoints.x, 127u)]
                     + inWeights.y * boneUbo.bones[min(inJoints.y, 127u)]
                     + inWeights.z * boneUbo.bones[min(inJoints.z, 127u)]
                     + inWeights.w * boneUbo.bones[min(inJoints.w, 127u)];
        localPos = skinMat * localPos;
        localNrm = mat3(skinMat) * localNrm;
    }

    vec4 worldPos = obj.model * localPos;
    if (obj.styleParams.w > 0.001) {
        float hFactor = clamp(localPos.y, 0.0, 4.0);
        float phase = scene.timeParams.x * obj.toonShadowParams.w + worldPos.x * 0.73 + worldPos.z * 0.51;
        float sway = sin(phase) * obj.styleParams.w * hFactor;
        worldPos.xz += scene.timeParams.zw * sway;
    }
    vec3 worldNormal = normalize(mat3(obj.normalMat) * localNrm);
    float dist = length(scene.cameraPos.xyz - worldPos.xyz);
    float extrude = obj.waterRimExtra.w * clamp(dist * 0.14, 0.4, 2.5);
    worldPos.xyz += worldNormal * extrude;
    gl_Position = scene.viewProj * worldPos;
}
