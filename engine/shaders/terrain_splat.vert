#version 450
// =============================================================================
// terrain_splat.vert
// 用途：4 层 Splatmap 地形渲染顶点着色器（输出世界空间位姿、阴影坐标与平铺 UV）
// =============================================================================

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in uvec4 inJoints;
layout(location = 5) in vec4 inWeights;
layout(location = 6) in vec4 inColor;

struct LightGpu {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotParams;
};

layout(set = 0, binding = 0) uniform SceneUBO {
    mat4 viewProj;
    mat4 view;
    mat4 proj;
    mat4 lightViewProj;
    vec4 cameraPos;      // xyz = 世界相机位置，w = iblIntensity
    vec4 renderFlags;    // x = enableShadows, y = enableSSAO, z = lightCount, w = ssaoStrength
    vec4 shadowParams;   // x = shadowBias, y = normalBias, z = invShadowMapSize, w = envRotationRad
    vec4 screenParams;   // xy = invScreenSize, zw = screenSize
    vec4 fogParams1;     // rgb = fogColor, w = enableFog
    vec4 fogParams2;     // x = fogDensity, y = fogStart, z = fogHeightFalloff
    LightGpu lights[16];
} scene;

layout(set = 1, binding = 0) uniform TerrainObjUBO {
    mat4 model;
    mat4 normalMat;
    vec4 layerUvScales;  // xyzw = 第 0..3 层细节纹理平铺倍数
    vec4 layerRoughness; // xyzw = 第 0..3 层粗糙度
    vec4 flags;          // x = hasSplat, y = receiveShadows
} terrain;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUV;
layout(location = 3) out vec4 outLightSpacePos;

void main() {
    vec4 worldPos = terrain.model * vec4(inPos, 1.0);
    outWorldPos = worldPos.xyz;
    outWorldNormal = normalize(mat3(terrain.normalMat) * inNormal);
    outUV = inUV;
    outLightSpacePos = scene.lightViewProj * worldPos;
    gl_Position = scene.viewProj * worldPos;
}
