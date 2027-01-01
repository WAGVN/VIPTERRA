/**
 * @file ProjectConfig.cpp
 * @brief 游戏项目清单（.vipproj）JSON 序列化实现（兼容 v1 与完整 v2 渲染参数）
 */

#include "vipterra/runtime/ProjectConfig.h"
#include "vipterra/core/FileSystem.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace vipterra {

using Json = nlohmann::json;

Result ProjectConfig::LoadFromFile(const std::string& path, ProjectConfig& outConfig) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) {
        return Result::Fail("无法读取项目配置文件: " + resolved);
    }
    try {
        const Json j = Json::parse(text);
        outConfig.configVersion = j.value("configVersion", 1);
        outConfig.name = j.value("name", outConfig.name);
        outConfig.version = j.value("version", outConfig.version);
        outConfig.entryScene = j.value("entryScene", outConfig.entryScene);
        outConfig.defaultHdri = j.value("defaultHdri", outConfig.defaultHdri);
        outConfig.windowWidth = std::clamp(j.value("windowWidth", outConfig.windowWidth), 1, 16384);
        outConfig.windowHeight = std::clamp(j.value("windowHeight", outConfig.windowHeight), 1, 16384);
        outConfig.vsync = j.value("vsync", outConfig.vsync);
        outConfig.maxFps = std::clamp(j.value("maxFps", outConfig.maxFps), 0, 1000);

        if (j.contains("render") && j["render"].is_object()) {
            const auto& r = j["render"];
            auto& d = outConfig.renderDefaults;
            if (r.contains("qualityPreset")) {
                const auto preset = static_cast<RenderQualityPreset>(
                    std::clamp(r["qualityPreset"].get<int>(), 0, static_cast<int>(RenderQualityPreset::Custom))
                );
                if (preset != RenderQualityPreset::Custom) {
                    ApplyQualityPreset(d, preset);
                } else {
                    d.qualityPreset = preset;
                }
            }
            d.renderScale = std::clamp(r.value("renderScale", d.renderScale), 0.5f, 1.0f);
            d.sharpenStrength = std::clamp(r.value("sharpenStrength", d.sharpenStrength), 0.0f, 1.0f);
            d.enableDynamicResolution = r.value("enableDynamicResolution", d.enableDynamicResolution);
            d.targetFrameMs = std::max(4.0f, r.value("targetFrameMs", d.targetFrameMs));

            d.enableShadows = r.value("enableShadows", d.enableShadows);
            d.shadowMapResolution = std::clamp(r.value("shadowMapResolution", d.shadowMapResolution), 256u, 8192u);
            d.csmCascadeCount = std::clamp(r.value("csmCascadeCount", d.csmCascadeCount), 1, 4);
            d.shadowOrthoSize = r.value("shadowOrthoSize", d.shadowOrthoSize);
            d.shadowBias = r.value("shadowBias", d.shadowBias);
            d.csmBiasScale = r.value("csmBiasScale", d.csmBiasScale);

            d.enableSSAO = r.value("enableSSAO", d.enableSSAO);
            d.ssaoHalfResolution = r.value("ssaoHalfResolution", d.ssaoHalfResolution);
            d.ssaoSampleCount = std::clamp(r.value("ssaoSampleCount", d.ssaoSampleCount), 4, 64);
            d.ssaoRadius = r.value("ssaoRadius", d.ssaoRadius);
            d.ssaoBias = r.value("ssaoBias", d.ssaoBias);
            d.ssaoPower = r.value("ssaoPower", d.ssaoPower);
            d.ssaoStrength = r.value("ssaoStrength", d.ssaoStrength);

            d.enableIBL = r.value("enableIBL", d.enableIBL);
            d.iblIntensity = r.value("iblIntensity", d.iblIntensity);
            d.drawSkybox = r.value("drawSkybox", d.drawSkybox);

            d.enableBloom = r.value("enableBloom", d.enableBloom);
            d.bloomThreshold = r.value("bloomThreshold", d.bloomThreshold);
            d.bloomIntensity = r.value("bloomIntensity", d.bloomIntensity);
            d.vignetteIntensity = r.value("vignetteIntensity", d.vignetteIntensity);

            d.enableFog = r.value("enableFog", d.enableFog);
            d.fogDensity = r.value("fogDensity", d.fogDensity);
            d.fogStart = r.value("fogStart", d.fogStart);
            d.fogHeightFalloff = r.value("fogHeightFalloff", d.fogHeightFalloff);

            const float rawExp = r.value("exposure", d.exposure);
            d.exposure = std::isfinite(rawExp) ? std::clamp(rawExp, 0.01f, 32.0f) : d.exposure;
            const float rawGamma = r.value("gamma", d.gamma);
            d.gamma = std::isfinite(rawGamma) ? std::clamp(rawGamma, 0.5f, 4.0f) : d.gamma;
            const float rawSat = r.value("saturation", d.saturation);
            d.saturation = std::isfinite(rawSat) ? std::clamp(rawSat, 0.0f, 3.0f) : d.saturation;
            const float rawCon = r.value("contrast", d.contrast);
            d.contrast = std::isfinite(rawCon) ? std::clamp(rawCon, 0.0f, 3.0f) : d.contrast;
            d.tonemapMode = static_cast<TonemapMode>(
                std::clamp(r.value("tonemapMode", static_cast<int>(d.tonemapMode)), 0, static_cast<int>(TonemapMode::Neutral))
            );
        }
        if (j.contains("streaming") && j["streaming"].is_object()) {
            const auto& st = j["streaming"];
            auto& s = outConfig.streaming;
            s.voxelEnabled = st.value("voxelEnabled", s.voxelEnabled);
            s.voxelLoadRadiusChunks = std::max(0, st.value("voxelLoadRadiusChunks", s.voxelLoadRadiusChunks));
            s.voxelUnloadRadiusChunks = std::max(s.voxelLoadRadiusChunks + 1, st.value("voxelUnloadRadiusChunks", s.voxelUnloadRadiusChunks));
            s.voxelSeed = st.value("voxelSeed", s.voxelSeed);
            s.voxelMaxNewChunksPerFrame = std::max(1, st.value("voxelMaxNewChunksPerFrame", s.voxelMaxNewChunksPerFrame));
            s.voxelMaxSyncChunksPerFrame = std::max(1, st.value("voxelMaxSyncChunksPerFrame", s.voxelMaxSyncChunksPerFrame));
            s.voxelStrictCircle = st.value("voxelStrictCircle", s.voxelStrictCircle);
            s.worldEnabled = st.value("worldEnabled", s.worldEnabled);
            s.cellSize = std::max(4.0f, st.value("cellSize", s.cellSize));
            s.worldLoadRadius = std::max(0, st.value("worldLoadRadius", s.worldLoadRadius));
            s.worldUnloadRadius = std::max(s.worldLoadRadius + 1, st.value("worldUnloadRadius", s.worldUnloadRadius));
            s.worldMaxLoadsPerFrame = std::max(1, st.value("worldMaxLoadsPerFrame", s.worldMaxLoadsPerFrame));
            s.worldCircleShape = st.value("worldCircleShape", s.worldCircleShape);
            s.persistenceDir = st.value("persistenceDir", s.persistenceDir);
            s.autoOriginShift = st.value("autoOriginShift", s.autoOriginShift);
            s.originShiftThreshold = std::max(64.0f, st.value("originShiftThreshold", s.originShiftThreshold));
        }
        return Result::Ok();
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("解析项目配置 JSON 异常: ") + ex.what());
    }
}

Result ProjectConfig::SaveToFile(const std::string& path, const ProjectConfig& cfg) {
    const auto& d = cfg.renderDefaults;
    Json j;
    j["format"] = "vipterra.project";
    j["configVersion"] = 2;
    j["name"] = cfg.name;
    j["version"] = cfg.version;
    j["entryScene"] = cfg.entryScene;
    j["defaultHdri"] = cfg.defaultHdri;
    j["windowWidth"] = cfg.windowWidth;
    j["windowHeight"] = cfg.windowHeight;
    j["vsync"] = cfg.vsync;
    j["maxFps"] = cfg.maxFps;
    j["render"] = {
        {"qualityPreset", static_cast<int>(d.qualityPreset)},
        {"renderScale", d.renderScale},
        {"sharpenStrength", d.sharpenStrength},
        {"enableDynamicResolution", d.enableDynamicResolution},
        {"targetFrameMs", d.targetFrameMs},
        {"enableShadows", d.enableShadows},
        {"shadowMapResolution", d.shadowMapResolution},
        {"csmCascadeCount", d.csmCascadeCount},
        {"shadowOrthoSize", d.shadowOrthoSize},
        {"shadowBias", d.shadowBias},
        {"csmBiasScale", d.csmBiasScale},
        {"enableSSAO", d.enableSSAO},
        {"ssaoHalfResolution", d.ssaoHalfResolution},
        {"ssaoSampleCount", d.ssaoSampleCount},
        {"ssaoRadius", d.ssaoRadius},
        {"ssaoBias", d.ssaoBias},
        {"ssaoPower", d.ssaoPower},
        {"ssaoStrength", d.ssaoStrength},
        {"enableIBL", d.enableIBL},
        {"iblIntensity", d.iblIntensity},
        {"drawSkybox", d.drawSkybox},
        {"enableBloom", d.enableBloom},
        {"bloomThreshold", d.bloomThreshold},
        {"bloomIntensity", d.bloomIntensity},
        {"vignetteIntensity", d.vignetteIntensity},
        {"enableFog", d.enableFog},
        {"fogDensity", d.fogDensity},
        {"fogStart", d.fogStart},
        {"fogHeightFalloff", d.fogHeightFalloff},
        {"exposure", d.exposure},
        {"gamma", d.gamma},
        {"saturation", d.saturation},
        {"contrast", d.contrast},
        {"tonemapMode", static_cast<int>(d.tonemapMode)}
    };
    const auto& s = cfg.streaming;
    j["streaming"] = {
        {"voxelEnabled", s.voxelEnabled},
        {"voxelLoadRadiusChunks", s.voxelLoadRadiusChunks},
        {"voxelUnloadRadiusChunks", s.voxelUnloadRadiusChunks},
        {"voxelSeed", s.voxelSeed},
        {"voxelMaxNewChunksPerFrame", s.voxelMaxNewChunksPerFrame},
        {"voxelMaxSyncChunksPerFrame", s.voxelMaxSyncChunksPerFrame},
        {"voxelStrictCircle", s.voxelStrictCircle},
        {"worldEnabled", s.worldEnabled},
        {"cellSize", s.cellSize},
        {"worldLoadRadius", s.worldLoadRadius},
        {"worldUnloadRadius", s.worldUnloadRadius},
        {"worldMaxLoadsPerFrame", s.worldMaxLoadsPerFrame},
        {"worldCircleShape", s.worldCircleShape},
        {"persistenceDir", s.persistenceDir},
        {"autoOriginShift", s.autoOriginShift},
        {"originShiftThreshold", s.originShiftThreshold}
    };
    const std::string resolved = FileSystem::ResolveWritePath(path);
    if (!FileSystem::WriteTextFile(resolved, j.dump(2))) {
        return Result::Fail("写入项目配置文件失败: " + resolved);
    }
    return Result::Ok();
}

} // namespace vipterra
