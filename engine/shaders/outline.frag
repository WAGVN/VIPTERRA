#version 450
// =============================================================================
// outline.frag
// 用途：二次元背面挤出描边片元着色器（从 ObjectSSBO 读取描边颜色）
// =============================================================================

layout(location = 0) out vec4 outColor;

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

layout(std430, set = 0, binding = 10) readonly buffer ObjectSSBO {
    ObjectGpu objects[];
};

layout(push_constant) uniform DrawPC {
    uvec4 pc;
};

void main() {
    ObjectGpu obj = objects[pc.x];
    vec3 linearCol = pow(max(obj.outlineColor.rgb, vec3(0.0)), vec3(2.2));
    outColor = vec4(linearCol, obj.outlineColor.a);
}
