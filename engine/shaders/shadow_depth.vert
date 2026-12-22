#version 450
// =============================================================================
// shadow_depth.vert
// 用途：方向光阴影贴图深度渲染 Pass（支持静态网格与 4 骨骼 GPU 蒙皮）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

layout(set = 0, binding = 0) uniform ShadowUBO {
    mat4 lightViewProj;
    mat4 model;
} ubo;

layout(set = 0, binding = 1) uniform BoneUBO {
    mat4 bones[128];
} boneUbo;

void main() {
    vec4 localPos = vec4(inPos, 1.0);
    float wSum = inWeights.x + inWeights.y + inWeights.z + inWeights.w;
    if (wSum > 0.001) {
        mat4 skinMat = inWeights.x * boneUbo.bones[min(inJoints.x, 127u)]
                     + inWeights.y * boneUbo.bones[min(inJoints.y, 127u)]
                     + inWeights.z * boneUbo.bones[min(inJoints.z, 127u)]
                     + inWeights.w * boneUbo.bones[min(inJoints.w, 127u)];
        localPos = skinMat * localPos;
    }
    gl_Position = ubo.lightViewProj * ubo.model * localPos;
}
