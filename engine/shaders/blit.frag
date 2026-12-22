#version 450
// =============================================================================
// blit.frag
// 用途：将包含 Tonemap 与 2D UiCanvas 的最终 LDR 纹理直传至交换链后备缓冲（跨格式拷贝）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler uLinearSampler;
layout(set = 0, binding = 1) uniform texture2D uLdrTex;

void main() {
    outColor = texture(sampler2D(uLdrTex, uLinearSampler), inUV);
}
