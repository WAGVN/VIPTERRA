#version 450
// =============================================================================
// depth_normal.vert
// 用途：Depth-Normal Prepass，输出视图空间法线与深度（SSBO + 伴随矩阵法线计算）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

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

layout(set = 0, binding = 0) uniform DepthNormalSceneUBO {
    mat4 view;
    mat4 proj;
    mat4 viewProj;
} scene;

layout(std430, set = 0, binding = 1) readonly buffer ObjectSSBO {
    ObjectGpu objects[];
};

layout(std430, set = 0, binding = 2) readonly buffer BoneSSBO {
    mat4 bones[];
};

layout(push_constant) uniform DrawPC {
    uvec4 pc;
};

layout(location = 0) out vec3 outViewNormal;

// 利用伴随矩阵计算法线变换（与 inverse(transpose(m)) 方向完全一致，含负缩放修正）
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
    mat4 worldMat = obj.model;
    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (pc.y != 0xFFFFFFFFu && wSum > 0.001) {
        uint base = pc.y;
        mat4 skinMat = inWeights.x * bones[base + min(inJoints.x, 127u)]
                     + inWeights.y * bones[base + min(inJoints.y, 127u)]
                     + inWeights.z * bones[base + min(inJoints.z, 127u)]
                     + inWeights.w * bones[base + min(inJoints.w, 127u)];
        worldMat = obj.model * skinMat;
    }
    vec4 worldPos = worldMat * vec4(inPos, 1.0);
    outViewNormal = SafeNormalize(Adjugate3(mat3(scene.view * worldMat)) * inNormal);
    gl_Position = scene.viewProj * worldPos;
}
