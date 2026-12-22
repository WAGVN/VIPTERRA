#version 450
// =============================================================================
// depth_normal.vert
// 用途：Depth-Normal Prepass，输出视图空间法线与深度（支持 4 骨骼 GPU 蒙皮）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

layout(set = 0, binding = 0) uniform DepthNormalUBO {
    mat4 model;
    mat4 view;
    mat4 proj;
    mat4 normalView; // inverse(transpose(view * model))
} ubo;

layout(set = 0, binding = 1) uniform BoneUBO {
    mat4 bones[128];
} boneUbo;

layout(location = 0) out vec3 outViewNormal;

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
    vec4 viewPos = ubo.view * ubo.model * localPos;
    outViewNormal = normalize(mat3(ubo.normalView) * localNrm);
    gl_Position = ubo.proj * viewPos;
}
