/**
 * @file ProjectConfig.cpp
 * @brief 游戏项目清单（.vipproj）JSON 序列化实现
 */

#include "vipterra/runtime/ProjectConfig.h"
#include "vipterra/core/FileSystem.h"

#include <nlohmann/json.hpp>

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
        outConfig.name = j.value("name", outConfig.name);
        outConfig.version = j.value("version", outConfig.version);
        outConfig.entryScene = j.value("entryScene", outConfig.entryScene);
        outConfig.defaultHdri = j.value("defaultHdri", outConfig.defaultHdri);
        outConfig.windowWidth = j.value("windowWidth", outConfig.windowWidth);
        outConfig.windowHeight = j.value("windowHeight", outConfig.windowHeight);
        outConfig.vsync = j.value("vsync", outConfig.vsync);
        if (j.contains("render") && j["render"].is_object()) {
            const auto& r = j["render"];
            outConfig.renderDefaults.enableShadows = r.value("enableShadows", outConfig.renderDefaults.enableShadows);
            outConfig.renderDefaults.enableSSAO = r.value("enableSSAO", outConfig.renderDefaults.enableSSAO);
            outConfig.renderDefaults.enableIBL = r.value("enableIBL", outConfig.renderDefaults.enableIBL);
            outConfig.renderDefaults.exposure = r.value("exposure", outConfig.renderDefaults.exposure);
            outConfig.renderDefaults.tonemapMode = static_cast<TonemapMode>(
                r.value("tonemapMode", static_cast<int>(outConfig.renderDefaults.tonemapMode))
            );
        }
        return Result::Ok();
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("解析项目配置 JSON 异常: ") + ex.what());
    }
}

Result ProjectConfig::SaveToFile(const std::string& path, const ProjectConfig& cfg) {
    Json j;
    j["format"] = "vipterra.project";
    j["name"] = cfg.name;
    j["version"] = cfg.version;
    j["entryScene"] = cfg.entryScene;
    j["defaultHdri"] = cfg.defaultHdri;
    j["windowWidth"] = cfg.windowWidth;
    j["windowHeight"] = cfg.windowHeight;
    j["vsync"] = cfg.vsync;
    j["render"] = {
        {"enableShadows", cfg.renderDefaults.enableShadows},
        {"enableSSAO", cfg.renderDefaults.enableSSAO},
        {"enableIBL", cfg.renderDefaults.enableIBL},
        {"exposure", cfg.renderDefaults.exposure},
        {"tonemapMode", static_cast<int>(cfg.renderDefaults.tonemapMode)}
    };
    if (!FileSystem::WriteTextFile(path, j.dump(2))) {
        return Result::Fail("写入项目配置文件失败: " + path);
    }
    return Result::Ok();
}

} // namespace vipterra
