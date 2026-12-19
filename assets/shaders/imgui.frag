#version 450
// =============================================================================
// imgui.frag
// 用途：自研 NVRHI Dear ImGui 渲染后端片元着色器
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 1) in vec4 inColor;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uTexture;

void main() {
    outColor = inColor * texture(sampler2D(uTexture, uLinearSampler), inUV);
}
