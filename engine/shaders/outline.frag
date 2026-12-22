#version 450
// =============================================================================
// outline.frag
// 用途：二次元背面挤出描边片元着色器
// =============================================================================

layout(location = 0) out vec4 outColor;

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
    vec4 waterRimExtra;
    vec4 outlineColor;
} obj;

void main() {
    vec3 linearCol = pow(max(obj.outlineColor.rgb, vec3(0.0)), vec3(2.2));
    outColor = vec4(linearCol, obj.outlineColor.a);
}
