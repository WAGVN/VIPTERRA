#pragma once
/**
 * @file SceneSerializer.h
 * @brief 场景（.vscene）与预制体（.vprefab）全量 JSON 序列化与内存级预制体原型缓存系统
 * @details
 *  - 使用静态哈希分派 ApplyComponentJson，O(1) 定位组件反序列化函数；
 *  - InstantiatePrefab 基于文件 mtime 维护内存原型 World（PrefabTemplate），批量实例化通过 World::CopyEntityFrom 零 JSON 克隆；
 *  - SavePrefab 自动失效对应路径的预制体原型缓存；DeserializeWorld 使用 Uuid 整型键索引父子关联。
 */

#include "vipterra/ecs/World.h"

#include <nlohmann/json.hpp>
#include <optional>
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

    /// 保存/加载 .vscene 文件（prettyPrint = false 可输出紧凑单行 JSON 以加速导出与存档）
    static Result SaveScene(const World& world, const std::string& path, bool prettyPrint = true);
    static Result LoadScene(World& world, const std::string& path);

    /// 保存/实例化 .vprefab 预制体（命中 mtime 原型缓存时零 JSON 复制；updateTransforms=false 可由调用方合批刷新）
    static Result SavePrefab(const World& world, Entity rootEntity, const std::string& path);
    static Entity InstantiatePrefab(World& world, const std::string& path,
                                    std::optional<Vec3> positionOverride = std::nullopt,
                                    std::optional<Quat> rotationOverride = std::nullopt,
                                    const std::string& nameOverride = {},
                                    bool updateTransforms = true);

    /// 线程安全预热预制体原型缓存（供后台流式线程预先解析 JSON 与构建原型实体）
    static bool PrewarmPrefabCache(
        const std::string& prefabPath,
        std::size_t* outEstimatedBytes = nullptr,
        std::uint32_t* outEntityCount = nullptr
    );

    /// 清空全部内存预制体原型缓存
    static void ClearPrefabCache();
};

} // namespace vipterra
