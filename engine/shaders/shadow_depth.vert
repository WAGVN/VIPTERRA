#version 450
// =============================================================================
// shadow_depth.vert
// 用途：方向光阴影贴图深度渲染 Pass（ObjectSSBO + BoneSSBO + PushConstant）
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

layout(set = 0, binding = 0) uniform ShadowSceneUBO {
    mat4 cascadeViewProj[4];
} scene;

layout(std430, set = 0, binding = 1) readonly buffer ObjectSSBO {
    ObjectGpu objects[];
};

layout(std430, set = 0, binding = 2) readonly buffer BoneSSBO {
    mat4 bones[];
};

// pc.x = objectIdx, pc.y = boneBase (0xFFFFFFFF 表示无蒙皮), pc.z = cascadeIdx
layout(push_constant) uniform DrawPC {
    uvec4 pc;
};

void main() {
    ObjectGpu obj = objects[pc.x];
    vec4 localPos = vec4(inPos, 1.0);
    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (pc.y != 0xFFFFFFFFu && wSum > 0.001) {
        uint base = pc.y;
        mat4 skinMat = inWeights.x * bones[base + min(inJoints.x, 127u)]
                     + inWeights.y * bones[base + min(inJoints.y, 127u)]
                     + inWeights.z * bones[base + min(inJoints.z, 127u)]
                     + inWeights.w * bones[base + min(inJoints.w, 127u)];
        localPos = skinMat * localPos;
    }
    uint cascadeIdx = min(pc.z, 3u);
    gl_Position = scene.cascadeViewProj[cascadeIdx] * (obj.model * localPos);
}
