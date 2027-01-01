#version 450
// =============================================================================
// instanced_depth_normal.vert
// 用途：GPU 硬件实例化网格 Depth-Normal Prepass 顶点着色器（SSBO + 伴随矩阵）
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
    vec4 timeParams;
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
    outViewNormal = SafeNormalize(Adjugate3(mat3(scene.view * fullModel)) * inNormal);
    gl_Position = scene.viewProj * worldPos;
}
