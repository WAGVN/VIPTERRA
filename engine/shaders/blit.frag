#version 450
// =============================================================================
// blit.frag
// 用途：将包含 Tonemap 与 2D UiCanvas 的最终 LDR 纹理直传至交换链后备缓冲（跨格式拷贝）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler uLinearSampler;
layout(set = 0, binding = 1) uniform texture2D uLdrTex;

layout(push_constant) uniform BlitPC {
    vec4 params; // x = targetIsHardwareSrgb (>0.5 需解码 sRGB -> 线性), y = gamma
} pc;

void main() {
    vec4 col = texture(sampler2D(uLdrTex, uLinearSampler), inUV);
    if (pc.params.x > 0.5) {
        col.rgb = pow(max(col.rgb, vec3(0.0)), vec3(max(pc.params.y, 0.1)));
    }
    outColor = col;
}
