#version 450
// =============================================================================
// irradiance_conv.frag
// 用途：IBL 漫反射辐照度卷积（在法线半球上按余弦加权 Riemann 积分）
// =============================================================================

layout(location = 0) in vec3 inLocalDir;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 1) uniform sampler uEnvSampler;
layout(set = 0, binding = 2) uniform textureCube uEnvCube;

const float kPi = 3.14159265359;

void main() {
    vec3 N = normalize(inLocalDir);
    vec3 up = abs(N.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 right = normalize(cross(up, N));
    up = normalize(cross(N, right));

    vec3 irradiance = vec3(0.0);
    float sampleDelta = 0.05;
    float nrSamples = 0.0;

    for (float phi = 0.0; phi < 2.0 * kPi; phi += sampleDelta) {
        for (float theta = 0.0; theta < 0.5 * kPi; theta += sampleDelta) {
            // 球坐标转切线空间再转世界方向
            vec3 tangentSample = vec3(sin(theta) * cos(phi), sin(theta) * sin(phi), cos(theta));
            vec3 sampleVec = tangentSample.x * right + tangentSample.y * up + tangentSample.z * N;
            vec3 radiance = texture(samplerCube(uEnvCube, uEnvSampler), sampleVec).rgb;
            irradiance += radiance * cos(theta) * sin(theta);
            nrSamples += 1.0;
        }
    }

    irradiance = kPi * irradiance * (1.0 / max(nrSamples, 1.0));
    outColor = vec4(irradiance, 1.0);
}
