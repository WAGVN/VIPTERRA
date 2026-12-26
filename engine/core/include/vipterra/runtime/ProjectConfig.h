#pragma once
/**
 * @file ProjectConfig.h
 * @brief VIPTERRA 游戏项目清单（.vipproj）配置定义
 */

#include "vipterra/core/Types.h"
#include "vipterra/renderer/RenderSettings.h"

#include <string>

namespace vipterra {

struct StreamingProjectSettings {
    bool voxelEnabled = false;
    int voxelLoadRadiusChunks = 4;
    int voxelUnloadRadiusChunks = 6;
    std::uint32_t voxelSeed = 1337u;
    int voxelMaxNewChunksPerFrame = 2;
    int voxelMaxSyncChunksPerFrame = 2;
    bool voxelStrictCircle = false;

    bool worldEnabled = false;
    float cellSize = 64.0f;
    int worldLoadRadius = 2;
    int worldUnloadRadius = 3;
    int worldMaxLoadsPerFrame = 2;
    bool worldCircleShape = false;

    std::string persistenceDir; // 留空表示不启用磁盘流式持久化
    bool autoOriginShift = false;
    float originShiftThreshold = 1024.0f;
};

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
    StreamingProjectSettings streaming;

    static Result LoadFromFile(const std::string& path, ProjectConfig& outConfig);
    static Result SaveToFile(const std::string& path, const ProjectConfig& config);
};

} // namespace vipterra
