#version 450
// =============================================================================
// ssao.frag
// 用途：屏幕空间环境光遮蔽（32 样本半球核 + 4x4 随机旋转噪声 + Range Check 抗光晕）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out float outOcclusion;

layout(set = 0, binding = 0) uniform SsaoUBO {
    mat4 proj;
    mat4 invProj;
    vec4 samples[32];
    vec4 params;    // x = radius, y = bias, z = power, w = sampleCount
    vec4 noiseScale; // xy = screenSize / 4.0, zw = screenSize
} ubo;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform sampler uRepeatSampler;
layout(set = 0, binding = 3) uniform texture2D uNormalTex;
layout(set = 0, binding = 4) uniform texture2D uDepthTex;
layout(set = 0, binding = 5) uniform texture2D uNoiseTex;

// 由屏幕 UV 与硬件深度 [0,1] 反投影重建视图空间坐标
vec3 ReconstructViewPos(vec2 uv, float depth) {
    // Vulkan NDC 与纹理 UV 方向一致，无需翻转 Y
    vec2 ndcXY = uv * 2.0 - 1.0;
    vec4 clipPos = vec4(ndcXY, depth, 1.0);
    vec4 viewPos = ubo.invProj * clipPos;
    return viewPos.xyz / max(viewPos.w, 1e-5);
}

void main() {
    float depth = texture(sampler2D(uDepthTex, uClampSampler), inUV).r;
    if (depth >= 0.99999) {
        outOcclusion = 1.0;
        return;
    }

    vec3 fragPos = ReconstructViewPos(inUV, depth);
    vec3 normal = normalize(texture(sampler2D(uNormalTex, uClampSampler), inUV).xyz);
    vec3 randomVec = normalize(texture(sampler2D(uNoiseTex, uRepeatSampler), inUV * ubo.noiseScale.xy).xyz);

    // 使用 Gram-Schmidt 构建绕随机向量旋转的切线空间基矩阵 TBN
    vec3 tangent = normalize(randomVec - normal * dot(randomVec, normal));
    vec3 bitangent = cross(normal, tangent);
    mat3 TBN = mat3(tangent, bitangent, normal);

    float radius = ubo.params.x;
    float bias = ubo.params.y;
    float power = ubo.params.z;
    int sampleCount = int(ubo.params.w);

    float occlusion = 0.0;
    for (int i = 0; i < 32; ++i) {
        if (i >= sampleCount) break;
        vec3 sampleViewPos = fragPos + (TBN * ubo.samples[i].xyz) * radius;

        vec4 offset = ubo.proj * vec4(sampleViewPos, 1.0);
        offset.xyz /= max(offset.w, 1e-5);
        vec2 sampleUV = offset.xy * 0.5 + 0.5;

        if (sampleUV.x < 0.0 || sampleUV.x > 1.0 || sampleUV.y < 0.0 || sampleUV.y > 1.0) continue;

        float sampleDepth = texture(sampler2D(uDepthTex, uClampSampler), sampleUV).r;
        vec3 scenePos = ReconstructViewPos(sampleUV, sampleDepth);

        // Range Check 避免前景物体对远景背景产生错误黑边
        float rangeCheck = smoothstep(0.0, 1.0, radius / max(abs(fragPos.z - scenePos.z), 1e-4));
        if (scenePos.z >= sampleViewPos.z + bias) {
            occlusion += rangeCheck;
        }
    }

    occlusion = 1.0 - (occlusion / max(float(sampleCount), 1.0));
    outOcclusion = pow(clamp(occlusion, 0.0, 1.0), power);
}
