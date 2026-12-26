#pragma once
/**
 * @file RenderSettings.h
 * @brief 渲染管线全局参数、画质预设与逐帧统计数据（含 4 级级联阴影、SSAO、IBL、渲染缩放与后处理）
 */

#include "vipterra/core/Types.h"

#include <algorithm>
#include <cstdint>

namespace vipterra {

enum class TonemapMode : std::uint8_t {
    ACES     = 0,
    Reinhard = 1,
    Neutral  = 2
};

/// 天空盒渲染模式（HDRI 立方体贴图 / 程序化昼夜大气天空）
enum class SkyMode : std::uint8_t {
    HdriCubemap          = 0,
    ProceduralAtmosphere = 1
};

/// 内置渲染画质预设（一键缩放阴影分辨率、级联数、SSAO 与内部分辨率缩放）
enum class RenderQualityPreset : std::uint8_t {
    Low    = 0,
    Medium = 1,
    High   = 2,
    Ultra  = 3,
    Custom = 4
};

struct RenderSettings {
    RenderQualityPreset qualityPreset = RenderQualityPreset::High;
    float renderScale = 1.0f;            // [0.5..1.0] 3D 场景内部渲染缩放（UI 与交换链维持原生分辨率）
    float sharpenStrength = 0.0f;        // [0.0..1.0] 轻量对比自适应锐化强度（CAS）
    bool enableDynamicResolution = false;
    float targetFrameMs = 16.67f;
    bool enableClusteredLighting = false; // Clustered Forward+ 16x9x24 分簇光照（支持 256 动态点/聚光）
    bool enableIndirectDraw = false;      // 静态/实例化批次 DrawIndexedIndirect 垂直切片
    bool enableOcclusionCulling = false;  // 256x144 CPU Hi-Z 保守遮挡剔除
    bool enableTAA = false;               // 时域抗锯齿（Halton 抖动 + YCoCg 方差裁剪重投影）
    float taaBlendFactor = 0.12f;

    bool enableShadows = true;
    std::uint32_t shadowMapResolution = 2048;
    int csmCascadeCount = 4;             // [1..4] 阴影级联数量
    float shadowOrthoSize = 22.0f;
    float shadowBias = 0.002f;
    Vec4 csmSplitDistances{16.0f, 50.0f, 130.0f, 280.0f};
    float csmBiasScale = 1.0f;
    std::uint32_t csmFarCascade2Cadence = 2; // 级联 2 跳帧更新周期（1=每帧更新）
    std::uint32_t csmFarCascade3Cadence = 4; // 级联 3 跳帧更新周期（1=每帧更新）
    bool csmInvalidateOnDynamicCasters = true; // 远级联内投射体移动/变形/增删时同帧立即失效重绘

    bool enableSSAO = true;
    bool ssaoHalfResolution = true;
    int ssaoSampleCount = 16;
    float ssaoRadius = 0.65f;
    float ssaoBias = 0.025f;
    float ssaoPower = 1.6f;
    float ssaoStrength = 0.85f;

    bool enableIBL = true;
    float iblIntensity = 1.0f;
    bool drawSkybox = true;

    // 程序化大气昼夜天空与动态风场
    SkyMode skyMode = SkyMode::HdriCubemap;
    float skyTimeOfDay = 0.25f; // [0..1] 0=黎明, 0.25=正午, 0.5=黄昏, 0.75=午夜
    Vec3 sunDirection{0.45f, 0.82f, 0.35f}; // 指向太阳的单位方向
    Vec3 skyZenithColor{0.18f, 0.44f, 0.88f};
    Vec3 skyHorizonColor{0.68f, 0.82f, 0.96f};
    Vec3 skyGroundColor{0.22f, 0.25f, 0.28f};
    Vec3 sunColor{1.0f, 0.95f, 0.84f};
    float cloudCoverage = 0.45f;
    float cloudSpeed = 0.02f;
    float starIntensity = 0.8f;
    float skyLightMultiplier = 1.0f; // 全局动态天光倍率（供昼夜循环与体素世界联动）
    Vec3 voxelGrassTint{1.0f, 1.0f, 1.0f};
    Vec3 voxelLeavesTint{1.0f, 1.0f, 1.0f};
    Vec2 windDirection{1.0f, 0.3f};

    TonemapMode tonemapMode = TonemapMode::ACES;
    float exposure = 0.95f;
    float gamma = 2.2f;
    float saturation = 1.0f;
    float contrast = 1.0f;

    // 大气距离/高度雾效
    bool enableFog = false;
    Vec3 fogColor{0.62f, 0.73f, 0.86f};
    float fogDensity = 0.008f;
    float fogStart = 15.0f;
    float fogHeightFalloff = 0.02f;

    // HDR 辉光与镜头后处理（渐晕、受伤红闪/毒圈蓝幕色调）
    bool enableBloom = true;
    float bloomThreshold = 1.05f;
    float bloomIntensity = 0.25f;
    float vignetteIntensity = 0.12f;
    Vec3 screenTint{1.0f, 1.0f, 1.0f};

    bool drawGrid = false;
    bool drawColliders = false;
};

/// 根据画质预设同步各子通道开关与缩放系数
inline void ApplyQualityPreset(RenderSettings& s, RenderQualityPreset preset) {
    s.qualityPreset = preset;
    switch (preset) {
        case RenderQualityPreset::Low:
            s.shadowMapResolution = 1024;
            s.csmCascadeCount = 2;
            s.enableSSAO = false;
            s.ssaoHalfResolution = true;
            s.ssaoSampleCount = 8;
            s.enableBloom = false;
            s.renderScale = 0.75f;
            break;
        case RenderQualityPreset::Medium:
            s.shadowMapResolution = 1024;
            s.csmCascadeCount = 3;
            s.enableSSAO = true;
            s.ssaoHalfResolution = true;
            s.ssaoSampleCount = 8;
            s.enableBloom = true;
            s.renderScale = 0.85f;
            break;
        case RenderQualityPreset::High:
            s.shadowMapResolution = 2048;
            s.csmCascadeCount = 4;
            s.enableSSAO = true;
            s.ssaoHalfResolution = true;
            s.ssaoSampleCount = 16;
            s.enableBloom = true;
            s.renderScale = 1.0f;
            break;
        case RenderQualityPreset::Ultra:
            s.shadowMapResolution = 2048;
            s.csmCascadeCount = 4;
            s.enableSSAO = true;
            s.ssaoHalfResolution = false;
            s.ssaoSampleCount = 24;
            s.enableBloom = true;
            s.renderScale = 1.0f;
            break;
        case RenderQualityPreset::Custom:
        default:
            s.renderScale = std::clamp(s.renderScale, 0.5f, 1.0f);
            s.csmCascadeCount = std::clamp(s.csmCascadeCount, 1, 4);
            break;
    }
}

struct RenderStats {
    std::uint32_t drawCalls = 0;       // 全管线总绘制调用（含阴影/深度/SSAO/主通道/后处理/UI）
    std::uint32_t shadowDrawCalls = 0;
    std::uint32_t depthDrawCalls = 0;
    std::uint32_t ssaoDrawCalls = 0;
    std::uint32_t mainDrawCalls = 0;
    std::uint32_t postUiDrawCalls = 0;
    std::uint32_t skinnedDrawCalls = 0;
    std::uint32_t skinnedMainDrawCalls = 0;
    std::uint32_t skinnedShadowDrawCalls = 0;
    std::uint32_t skinnedMeshCount = 0;
    std::uint32_t skinnedVisibleCount = 0;
    std::uint32_t autoInstancedDrawCalls = 0;
    std::uint32_t autoInstancedInstances = 0;
    std::uint32_t occludedMeshCount = 0;
    std::uint32_t dynamicResRebuildCount = 0;
    std::uint32_t triangleCount = 0;
    std::uint32_t visibleMeshCount = 0;
    std::uint32_t lightCount = 0;
    std::uint32_t viewportWidth = 0;
    std::uint32_t viewportHeight = 0;
    std::uint32_t gpuUploadsThisFrame = 0;
    std::uint64_t ssboUploadBytesThisFrame = 0;
    std::uint32_t pendingRetiredResources = 0;
    float effectiveRenderScale = 1.0f;
    float cpuRenderMs = 0.0f;
    float gpuTotalMs = 0.0f;
    float gpuShadowMs = 0.0f;
    float gpuDepthNormalMs = 0.0f;
    float gpuSsaoMs = 0.0f;
    float gpuMainPbrMs = 0.0f;
    float gpuPostMs = 0.0f;
    float gpuUiMs = 0.0f;
};

/// 外部覆盖视图（例如编辑器自由漫游相机）
struct CameraViewOverride {
    bool enabled = false;
    Vec3 position{0.0f, 3.0f, 8.0f};
    Mat4 view{1.0f};
    Mat4 proj{1.0f};
    Vec4 clearColor{0.08f, 0.09f, 0.12f, 1.0f};
};

} // namespace vipterra
