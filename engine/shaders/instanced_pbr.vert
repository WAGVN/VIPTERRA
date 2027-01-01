#version 450
// =============================================================================
// instanced_pbr.vert
// 用途：GPU 硬件实例化网格前向渲染顶点着色器（SSBO + 伴随矩阵）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

layout(location = 7)  in vec4 inInstCol0;
layout(location = 8)  in vec4 inInstCol1;
layout(location = 9)  in vec4 inInstCol2;
layout(location = 10) in vec4 inInstCol3;
layout(location = 11) in vec4 inInstColor;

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
    vec4 waterRimExtra;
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
    mat4 instMat = mat4(inInstCol0, inInstCol1, inInstCol2, inInstCol3);
    mat4 fullModel = obj.model * instMat;

    vec4 worldPos = fullModel * vec4(inPos, 1.0);
    if (obj.styleParams.w > 0.001) {
        float hFactor = clamp(inPos.y, 0.0, 4.0);
        float phase = scene.timeParams.x * obj.toonShadowParams.w + worldPos.x * 0.73 + worldPos.z * 0.51;
        float sway = sin(phase) * obj.styleParams.w * hFactor;
        worldPos.xz += scene.timeParams.zw * sway;
    }

    outWorldPos = worldPos.xyz;
    outWorldNormal = SafeNormalize(Adjugate3(mat3(fullModel)) * inNormal);
    outWorldTangent = vec4(SafeNormalize(mat3(fullModel) * inTangent.xyz), inTangent.w);
    outUV = inUV * obj.uvTransform.xy + obj.uvTransform.zw;
    outVertexColor = inColor * inInstColor;
    gl_Position = scene.viewProj * worldPos;
}
