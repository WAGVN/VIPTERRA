#pragma once
/**
 * @file RenderSettings.h
 * @brief 渲染管线全局参数与逐帧统计数据（含 4 级级联阴影、程序化大气天空、后处理调色与风场）
 */

#include "vipterra/core/Types.h"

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

struct RenderSettings {
    bool enableShadows = true;
    std::uint32_t shadowMapResolution = 2048;
    float shadowOrthoSize = 22.0f;
    float shadowBias = 0.002f;
    Vec4 csmSplitDistances{16.0f, 50.0f, 130.0f, 280.0f};
    float csmBiasScale = 1.0f;

    bool enableSSAO = true;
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

struct RenderStats {
    std::uint32_t drawCalls = 0;
    std::uint32_t triangleCount = 0;
    std::uint32_t visibleMeshCount = 0;
    std::uint32_t lightCount = 0;
    std::uint32_t viewportWidth = 0;
    std::uint32_t viewportHeight = 0;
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
