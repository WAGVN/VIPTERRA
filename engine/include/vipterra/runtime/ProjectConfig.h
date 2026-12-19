#pragma once
/**
 * @file ProjectConfig.h
 * @brief VIPTERRA 游戏项目清单（.vipproj）配置定义
 */

#include "vipterra/core/Types.h"
#include "vipterra/renderer/RenderSettings.h"

#include <string>

namespace vipterra {

struct ProjectConfig {
    std::string name = "VIPTERRA Game";
    std::string version = "1.0.0";
    std::string entryScene = "assets/scenes/integration_showcase.vscene";
    std::string defaultHdri = "assets/hdri/studio_small_08_1k.hdr";
    int windowWidth = 1280;
    int windowHeight = 720;
    bool vsync = true;
    RenderSettings renderDefaults;

    static Result LoadFromFile(const std::string& path, ProjectConfig& outConfig);
    static Result SaveToFile(const std::string& path, const ProjectConfig& config);
};

} // namespace vipterra
