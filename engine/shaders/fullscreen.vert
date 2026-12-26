#version 450
// =============================================================================
// brdf_lut.vert / 全屏后处理通用顶点着色器（免顶点缓冲三角形技巧）
// =============================================================================

layout(location = 0) out vec2 outUV;

void main() {
    vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
    // NVRHI Vulkan 使用 VKViewportWithDXCoords（负视口高度：ndc.y=+1 对应帧缓冲顶部 v=0，ndc.y=-1 对应底部 v=1）
    outUV = vec2(pos.x * 0.5 + 0.5, 0.5 - pos.y * 0.5);
    gl_Position = vec4(pos, 0.0, 1.0);
}
