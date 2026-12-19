#version 450
// =============================================================================
// equirect_to_cube.frag
// 用途：采样 Poly Haven 等距柱状投影 .hdr 贴图，写入立方体贴图的单个面
// =============================================================================

layout(location = 0) in vec3 inLocalDir;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 1) uniform sampler uLinearSampler;
layout(set = 0, binding = 2) uniform texture2D uEquirectMap;

const vec2 kInvAtan = vec2(0.15915494, 0.31830988); // (1/(2*pi), 1/pi)

vec2 SampleSphericalMap(vec3 v) {
    vec2 uv = vec2(atan(v.z, v.x), asin(clamp(v.y, -1.0, 1.0)));
    uv *= kInvAtan;
    uv += 0.5;
    // Vulkan 纹理 V 轴向下，此处翻转 Y 保持天空朝上
    uv.y = 1.0 - uv.y;
    return uv;
}

void main() {
    vec2 uv = SampleSphericalMap(normalize(inLocalDir));
    vec3 color = texture(sampler2D(uEquirectMap, uLinearSampler), uv).rgb;
    // 钳制极端太阳高亮像素，防止后续 IBL 积分出现 NaN/火萤噪声
    color = clamp(color, vec3(0.0), vec3(100.0));
    outColor = vec4(color, 1.0);
}
