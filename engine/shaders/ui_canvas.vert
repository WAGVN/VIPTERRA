#version 450
// =============================================================================
// ui_canvas.vert
// 用途：运行期 2D HUD / UI 画布顶点着色器（屏幕像素坐标直接投影至 Vulkan NDC）
// =============================================================================

layout(location = 0) in vec2 inPosPx;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;

layout(set = 0, binding = 0) uniform UiCanvasUBO {
    vec4 screenSize; // x = width, y = height, z = useTexture, w = nearestFilter
} ubo;

layout(location = 0) out vec2 outUV;
layout(location = 1) out vec4 outColor;

void main() {
    // NVRHI Vulkan 使用负视口高度对齐 D3D NDC：y=+1 为屏幕顶部，y=-1 为屏幕底部
    vec2 ndc = vec2(
        (inPosPx.x / max(ubo.screenSize.x, 1.0)) * 2.0 - 1.0,
        1.0 - (inPosPx.y / max(ubo.screenSize.y, 1.0)) * 2.0
    );
    outUV = inUV;
    outColor = inColor;
    gl_Position = vec4(ndc, 0.0, 1.0);
}
