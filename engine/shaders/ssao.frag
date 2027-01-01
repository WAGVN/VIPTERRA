#version 450
// =============================================================================
// ssao.frag
// 用途：屏幕空间环境光遮蔽（R10G10B10A2 法线解码 + 透视解析线性 Z 深度重建 + 正交安全回退）
// =============================================================================

layout(location = 0) in vec2 inUV;
layout(location = 0) out float outOcclusion;

layout(set = 0, binding = 0) uniform SsaoUBO {
    mat4 proj;
    mat4 invProj;
    vec4 samples[32];
    vec4 params;     // x = radius, y = bias, z = power, w = sampleCount
    vec4 noiseScale; // xy = screenSize / 4.0, zw = screenSize
    vec4 projParams; // x = 1 透视解析重建 (0 回退 invProj), y = -proj[3][2], z = proj[2][2], w = 0
} ubo;

layout(set = 0, binding = 1) uniform sampler uClampSampler;
layout(set = 0, binding = 2) uniform sampler uRepeatSampler;
layout(set = 0, binding = 3) uniform texture2D uNormalTex;
layout(set = 0, binding = 4) uniform texture2D uDepthTex;
layout(set = 0, binding = 5) uniform texture2D uNoiseTex;

// 由屏幕 UV 与硬件深度 [0,1] 重建视图空间坐标（透视走零矩阵乘法线性 Z 快速路径）
vec3 ReconstructViewPos(vec2 uv, float depth) {
    // NVRHI Vulkan 使用 VKViewportWithDXCoords：屏幕纹理 v=0 对应 ndc.y=+1，v=1 对应 ndc.y=-1
    vec2 ndcXY = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    if (ubo.projParams.x > 0.5) {
        float denom = min(depth + ubo.projParams.z, -1e-6);
        float viewZ = ubo.projParams.y / denom;
        float negZ = -viewZ;
        return vec3(ndcXY.x * negZ * ubo.invProj[0][0],
                    ndcXY.y * negZ * ubo.invProj[1][1],
                    viewZ);
    }
    vec4 clipPos = vec4(ndcXY, depth, 1.0);
    vec4 viewPos = ubo.invProj * clipPos;
    return viewPos.xyz / max(abs(viewPos.w), 1e-5);
}

vec3 SafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-20) ? (v * inversesqrt(len2)) : fallback;
}

void main() {
    float depth = texture(sampler2D(uDepthTex, uClampSampler), inUV).r;
    if (depth >= 0.99999) {
        outOcclusion = 1.0;
        return;
    }

    vec3 fragPos = ReconstructViewPos(inUV, depth);
    vec3 normal = SafeNormalize(texture(sampler2D(uNormalTex, uClampSampler), inUV).xyz * 2.0 - 1.0, vec3(0.0, 0.0, 1.0));
    vec2 noiseXY = texture(sampler2D(uNoiseTex, uRepeatSampler), inUV * ubo.noiseScale.xy).xy * 2.0 - 1.0;
    vec3 randomVec = SafeNormalize(vec3(noiseXY, 0.0), vec3(1.0, 0.0, 0.0));

    // 使用 Gram-Schmidt 构建绕随机向量旋转的切线空间基矩阵 TBN（共线时回退正交参考轴）
    vec3 rawTangent = randomVec - normal * dot(randomVec, normal);
    if (dot(rawTangent, rawTangent) <= 1e-8) {
        vec3 fallbackAxis = (abs(normal.z) < 0.95) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
        rawTangent = fallbackAxis - normal * dot(fallbackAxis, normal);
    }
    vec3 tangent = SafeNormalize(rawTangent, vec3(1.0, 0.0, 0.0));
    vec3 bitangent = SafeNormalize(cross(normal, tangent), vec3(0.0, 1.0, 0.0));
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
        vec2 sampleUV = vec2(offset.x * 0.5 + 0.5, 0.5 - offset.y * 0.5);

        if (sampleUV.x < 0.0 || sampleUV.x > 1.0 || sampleUV.y < 0.0 || sampleUV.y > 1.0) continue;

        float sampleDepth = texture(sampler2D(uDepthTex, uClampSampler), sampleUV).r;
        vec3 scenePos = ReconstructViewPos(sampleUV, sampleDepth);

        float rangeCheck = smoothstep(0.0, 1.0, radius / max(abs(fragPos.z - scenePos.z), 1e-4));
        if (scenePos.z >= sampleViewPos.z + bias) {
            occlusion += rangeCheck;
        }
    }

    occlusion = 1.0 - (occlusion / max(float(sampleCount), 1.0));
    outOcclusion = pow(clamp(occlusion, 0.0, 1.0), power);
}
