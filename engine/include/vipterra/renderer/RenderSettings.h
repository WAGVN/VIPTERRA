#pragma once
/**
 * @file RenderSettings.h
 * @brief 渲染管线全局参数与逐帧统计数据
 */

#include "vipterra/core/Types.h"

#include <cstdint>

namespace vipterra {

enum class TonemapMode : std::uint8_t {
    ACES     = 0,
    Reinhard = 1,
    Neutral  = 2
};

struct RenderSettings {
    bool enableShadows = true;
    std::uint32_t shadowMapResolution = 2048;
    float shadowOrthoSize = 18.0f;
    float shadowBias = 0.002f;

    bool enableSSAO = true;
    float ssaoRadius = 0.65f;
    float ssaoBias = 0.025f;
    float ssaoPower = 1.6f;
    float ssaoStrength = 0.85f;

    bool enableIBL = true;
    float iblIntensity = 1.0f;
    bool drawSkybox = true;

    TonemapMode tonemapMode = TonemapMode::ACES;
    float exposure = 0.95f;
    float gamma = 2.2f;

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
