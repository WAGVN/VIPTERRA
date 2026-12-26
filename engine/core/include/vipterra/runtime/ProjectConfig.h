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
    int configVersion = 2;
    std::string name = "VIPTERRA Project";
    std::string version = "1.0.0";
    std::string entryScene = "scenes/main.vscene";
    std::string defaultHdri;
    int windowWidth = 1280;
    int windowHeight = 720;
    bool vsync = true;
    int maxFps = 0; // <=0 表示不限制帧率
    RenderSettings renderDefaults;

    static Result LoadFromFile(const std::string& path, ProjectConfig& outConfig);
    static Result SaveToFile(const std::string& path, const ProjectConfig& config);
};

} // namespace vipterra
