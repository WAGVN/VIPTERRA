#pragma once
/**
 * @file SceneSerializer.h
 * @brief 场景（.vscene）与预制体（.vprefab）全量 JSON 序列化系统
 * @details 完整保存 12 类核心组件及 UUID 父子层级关系；预制体实例化时自动重映射全部新 ID
 */

#include "vipterra/ecs/World.h"

#include <nlohmann/json.hpp>
#include <string>

namespace vipterra {

using Json = nlohmann::json;

class SceneSerializer {
public:
    /// 将单个实体（不含父子关系）序列化为 JSON（同时供编辑器 Inspector 与 AI JSON-RPC 使用）
    static Json SerializeEntity(const World& world, Entity entity);

    /// 将指定组件的字段反序列化写入实体（componentName 支持如 "Transform"、"MeshRenderer" 等）
    static Result ApplyComponentJson(World& world, Entity entity, const std::string& componentName, const Json& data);

    /// 将指定组件序列化为 JSON
    static Json SerializeComponentJson(const World& world, Entity entity, const std::string& componentName);

    /// 序列化整个场景为 JSON
    static Json SerializeWorld(const World& world);

    /// 从 JSON 还原整个场景（会先清空当前世界）
    static Result DeserializeWorld(World& world, const Json& json);

    /// 保存/加载 .vscene 文件
    static Result SaveScene(const World& world, const std::string& path);
    static Result LoadScene(World& world, const std::string& path);

    /// 保存/实例化 .vprefab 预制体（支持可选世界位置覆盖）
    static Result SavePrefab(const World& world, Entity rootEntity, const std::string& path);
    static Entity InstantiatePrefab(World& world, const std::string& path,
                                    std::optional<Vec3> positionOverride = std::nullopt,
                                    std::optional<Quat> rotationOverride = std::nullopt,
                                    const std::string& nameOverride = {});
};

} // namespace vipterra
