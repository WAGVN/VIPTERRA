#version 450
// =============================================================================
// imgui.vert
// 用途：自研 NVRHI Dear ImGui 渲染后端顶点着色器
// =============================================================================

layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(set = 0, binding = 0) uniform ImGuiUBO {
    vec2 scale;
    vec2 translate;
} ubo;

layout(location = 0) out vec2 outUV;
layout(location = 1) out vec4 outColor;

void main() {
    outUV = inUV;
    outColor = inColor;
    gl_Position = vec4(inPos * ubo.scale + ubo.translate, 0.0, 1.0);
}
