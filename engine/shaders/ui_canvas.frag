#version 450
// =============================================================================
// ui_canvas.frag
// 用途：运行期 2D HUD / UI 画布片元着色器（支持 RGBA8 图集与 R8_UNORM 字体透明图集）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 1) in vec4 inColor;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform UiCanvasUBO {
    vec4 screenSize; // x = width, y = height, z = 0 纯色 / 1 RGBA 图集 / 2 R8_UNORM 字体图集, w = nearestFilter
} ubo;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform sampler uNearestSampler;
layout(set = 0, binding = 3) uniform texture2D uTexture;

void main() {
    vec4 col = inColor;
    if (ubo.screenSize.z > 0.5) {
        vec4 texSample = (ubo.screenSize.w > 0.5)
            ? texture(sampler2D(uTexture, uNearestSampler), inUV)
            : texture(sampler2D(uTexture, uLinearSampler), inUV);
        if (ubo.screenSize.z > 1.5) {
            // R8_UNORM 字体图集仅存字形 alpha（R 通道），显存相比 RGBA8 降低 75%
            col.a *= texSample.r;
        } else {
            col *= texSample;
        }
    }
    if (col.a < 0.002) discard;
    outColor = col;
}
