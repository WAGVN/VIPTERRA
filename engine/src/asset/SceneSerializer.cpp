/**
 * @file SceneSerializer.cpp
 * @brief 场景（.vscene）与预制体（.vprefab）全量 JSON 序列化实现
 */

#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"

#include <unordered_map>

namespace vipterra {

namespace {

Json Vec3ToJson(const Vec3& v) { return Json::array({v.x, v.y, v.z}); }
Json Vec4ToJson(const Vec4& v) { return Json::array({v.x, v.y, v.z, v.w}); }
Json QuatToJson(const Quat& q) { return Json::array({q.w, q.x, q.y, q.z}); }

Vec3 JsonToVec3(const Json& j, const Vec3& def) {
    if (j.is_array() && j.size() >= 3) {
        return Vec3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>());
    }
    return def;
}

Vec4 JsonToVec4(const Json& j, const Vec4& def) {
    if (j.is_array() && j.size() >= 4) {
        return Vec4(j[0].get<float>(), j[1].get<float>(), j[2].get<float>(), j[3].get<float>());
    }
    return def;
}

Quat JsonToQuat(const Json& j, const Quat& def) {
    if (j.is_array() && j.size() >= 4) {
        return glm::normalize(Quat(j[0].get<float>(), j[1].get<float>(), j[2].get<float>(), j[3].get<float>()));
    }
    return def;
}

Json SerializeMaterial(const PbrMaterialData& m) {
    return {
        {"name", m.name},
        {"baseColorFactor", Vec4ToJson(m.baseColorFactor)},
        {"metallicFactor", m.metallicFactor},
        {"roughnessFactor", m.roughnessFactor},
        {"emissiveFactor", Vec3ToJson(m.emissiveFactor)},
        {"normalScale", m.normalScale},
        {"occlusionStrength", m.occlusionStrength},
        {"alphaCutoff", m.alphaCutoff},
        {"alphaMode", static_cast<int>(m.alphaMode)},
        {"doubleSided", m.doubleSided},
        {"baseColorTexture", m.baseColorTexture},
        {"normalTexture", m.normalTexture},
        {"metallicRoughnessTexture", m.metallicRoughnessTexture},
        {"occlusionTexture", m.occlusionTexture},
        {"emissiveTexture", m.emissiveTexture}
    };
}

void DeserializeMaterial(const Json& j, PbrMaterialData& m) {
    if (j.contains("name")) m.name = j["name"].get<std::string>();
    if (j.contains("baseColorFactor")) m.baseColorFactor = JsonToVec4(j["baseColorFactor"], m.baseColorFactor);
    if (j.contains("metallicFactor")) m.metallicFactor = j["metallicFactor"].get<float>();
    if (j.contains("roughnessFactor")) m.roughnessFactor = j["roughnessFactor"].get<float>();
    if (j.contains("emissiveFactor")) m.emissiveFactor = JsonToVec3(j["emissiveFactor"], m.emissiveFactor);
    if (j.contains("normalScale")) m.normalScale = j["normalScale"].get<float>();
    if (j.contains("occlusionStrength")) m.occlusionStrength = j["occlusionStrength"].get<float>();
    if (j.contains("alphaCutoff")) m.alphaCutoff = j["alphaCutoff"].get<float>();
    if (j.contains("alphaMode")) m.alphaMode = static_cast<AlphaMode>(j["alphaMode"].get<int>());
    if (j.contains("doubleSided")) m.doubleSided = j["doubleSided"].get<bool>();
    if (j.contains("baseColorTexture")) m.baseColorTexture = j["baseColorTexture"].get<std::string>();
    if (j.contains("normalTexture")) m.normalTexture = j["normalTexture"].get<std::string>();
    if (j.contains("metallicRoughnessTexture")) m.metallicRoughnessTexture = j["metallicRoughnessTexture"].get<std::string>();
    if (j.contains("occlusionTexture")) m.occlusionTexture = j["occlusionTexture"].get<std::string>();
    if (j.contains("emissiveTexture")) m.emissiveTexture = j["emissiveTexture"].get<std::string>();
}

void CollectSubtree(const World& world, Entity e, std::vector<Entity>& out) {
    if (!world.IsAlive(e)) return;
    out.push_back(e);
    for (Entity c : world.GetChildren(e)) {
        CollectSubtree(world, c, out);
    }
}

} // namespace

Json SceneSerializer::SerializeComponentJson(const World& world, Entity entity, const std::string& componentName) {
    if (!world.IsAlive(entity)) return nullptr;

    if (componentName == "Tag") {
        if (const auto* c = world.GetComponent<TagComponent>(entity)) {
            return { {"name", c->name}, {"tag", c->tag}, {"uuid", c->uuid.ToHexString()}, {"active", c->active} };
        }
    } else if (componentName == "Transform") {
        if (const auto* c = world.GetComponent<TransformComponent>(entity)) {
            return {
                {"position", Vec3ToJson(c->position)},
                {"rotation", QuatToJson(c->rotation)},
                {"eulerDegrees", Vec3ToJson(c->GetEulerDegrees())},
                {"scale", Vec3ToJson(c->scale)}
            };
        }
    } else if (componentName == "Camera") {
        if (const auto* c = world.GetComponent<CameraComponent>(entity)) {
            return {
                {"projectionType", static_cast<int>(c->projectionType)},
                {"fovDegrees", c->fovDegrees},
                {"orthoSize", c->orthoSize},
                {"nearPlane", c->nearPlane},
                {"farPlane", c->farPlane},
                {"isPrimary", c->isPrimary},
                {"clearColor", Vec4ToJson(c->clearColor)}
            };
        }
    } else if (componentName == "MeshRenderer") {
        if (const auto* c = world.GetComponent<MeshRendererComponent>(entity)) {
            return {
                {"meshPath", c->meshPath},
                {"primitive", static_cast<int>(c->primitive)},
                {"submeshIndex", c->submeshIndex},
                {"castShadows", c->castShadows},
                {"receiveShadows", c->receiveShadows},
                {"visible", c->visible},
                {"material", SerializeMaterial(c->material)}
            };
        }
    } else if (componentName == "Light") {
        if (const auto* c = world.GetComponent<LightComponent>(entity)) {
            return {
                {"type", static_cast<int>(c->type)},
                {"color", Vec3ToJson(c->color)},
                {"intensity", c->intensity},
                {"range", c->range},
                {"spotInnerAngleDeg", c->spotInnerAngleDeg},
                {"spotOuterAngleDeg", c->spotOuterAngleDeg},
                {"castShadows", c->castShadows},
                {"shadowBias", c->shadowBias},
                {"shadowNormalBias", c->shadowNormalBias}
            };
        }
    } else if (componentName == "Environment") {
        if (const auto* c = world.GetComponent<EnvironmentComponent>(entity)) {
            return {
                {"hdriPath", c->hdriPath},
                {"intensity", c->intensity},
                {"skyboxExposure", c->skyboxExposure},
                {"rotationYawDeg", c->rotationYawDeg},
                {"drawSkybox", c->drawSkybox}
            };
        }
    } else if (componentName == "RigidBody") {
        if (const auto* c = world.GetComponent<RigidBodyComponent>(entity)) {
            return {
                {"motionType", static_cast<int>(c->motionType)},
                {"mass", c->mass},
                {"linearDamping", c->linearDamping},
                {"angularDamping", c->angularDamping},
                {"friction", c->friction},
                {"restitution", c->restitution},
                {"gravityFactor", c->gravityFactor},
                {"useGravity", c->useGravity},
                {"allowSleep", c->allowSleep},
                {"initialLinearVelocity", Vec3ToJson(c->initialLinearVelocity)},
                {"initialAngularVelocity", Vec3ToJson(c->initialAngularVelocity)}
            };
        }
    } else if (componentName == "Collider") {
        if (const auto* c = world.GetComponent<ColliderComponent>(entity)) {
            return {
                {"shapeType", static_cast<int>(c->shapeType)},
                {"boxHalfExtents", Vec3ToJson(c->boxHalfExtents)},
                {"sphereRadius", c->sphereRadius},
                {"capsuleHalfHeight", c->capsuleHalfHeight},
                {"capsuleRadius", c->capsuleRadius},
                {"centerOffset", Vec3ToJson(c->centerOffset)},
                {"isTrigger", c->isTrigger}
            };
        }
    } else if (componentName == "AudioSource") {
        if (const auto* c = world.GetComponent<AudioSourceComponent>(entity)) {
            return {
                {"clipPath", c->clipPath},
                {"volume", c->volume},
                {"pitch", c->pitch},
                {"minDistance", c->minDistance},
                {"maxDistance", c->maxDistance},
                {"loop", c->loop},
                {"spatial3D", c->spatial3D},
                {"playOnStart", c->playOnStart}
            };
        }
    } else if (componentName == "AudioListener") {
        if (const auto* c = world.GetComponent<AudioListenerComponent>(entity)) {
            return { {"isPrimary", c->isPrimary}, {"masterGain", c->masterGain} };
        }
    } else if (componentName == "Script") {
        if (const auto* c = world.GetComponent<ScriptComponent>(entity)) {
            return {
                {"scriptPath", c->scriptPath},
                {"inlineSource", c->inlineSource},
                {"enabled", c->enabled}
            };
        }
    }
    return nullptr;
}

Result SceneSerializer::ApplyComponentJson(World& world, Entity entity, const std::string& componentName, const Json& j) {
    if (!world.IsAlive(entity)) return Result::Fail("实体不存在");
    if (!j.is_object()) return Result::Fail("组件 JSON 数据必须是对象");

    if (componentName == "Tag") {
        auto& c = world.GetOrAddComponent<TagComponent>(entity);
        if (j.contains("name")) c.name = j["name"].get<std::string>();
        if (j.contains("tag")) c.tag = j["tag"].get<std::string>();
        if (j.contains("active")) c.active = j["active"].get<bool>();
        if (j.contains("uuid")) {
            const Uuid u = Uuid::FromHexString(j["uuid"].get<std::string>());
            if (u.IsValid()) c.uuid = u;
        }
    } else if (componentName == "Transform") {
        auto& c = world.GetOrAddComponent<TransformComponent>(entity);
        if (j.contains("position")) c.position = JsonToVec3(j["position"], c.position);
        if (j.contains("rotation")) c.rotation = JsonToQuat(j["rotation"], c.rotation);
        else if (j.contains("eulerDegrees")) c.SetEulerDegrees(JsonToVec3(j["eulerDegrees"], c.GetEulerDegrees()));
        if (j.contains("scale")) c.scale = JsonToVec3(j["scale"], c.scale);
        c.dirty = true;
    } else if (componentName == "Camera") {
        auto& c = world.GetOrAddComponent<CameraComponent>(entity);
        if (j.contains("projectionType")) c.projectionType = static_cast<ProjectionType>(j["projectionType"].get<int>());
        if (j.contains("fovDegrees")) c.fovDegrees = j["fovDegrees"].get<float>();
        if (j.contains("orthoSize")) c.orthoSize = j["orthoSize"].get<float>();
        if (j.contains("nearPlane")) c.nearPlane = j["nearPlane"].get<float>();
        if (j.contains("farPlane")) c.farPlane = j["farPlane"].get<float>();
        if (j.contains("isPrimary")) c.isPrimary = j["isPrimary"].get<bool>();
        if (j.contains("clearColor")) c.clearColor = JsonToVec4(j["clearColor"], c.clearColor);
    } else if (componentName == "MeshRenderer") {
        auto& c = world.GetOrAddComponent<MeshRendererComponent>(entity);
        if (j.contains("meshPath")) c.meshPath = j["meshPath"].get<std::string>();
        if (j.contains("primitive")) c.primitive = static_cast<PrimitiveMeshType>(j["primitive"].get<int>());
        if (j.contains("submeshIndex")) c.submeshIndex = j["submeshIndex"].get<std::uint32_t>();
        if (j.contains("castShadows")) c.castShadows = j["castShadows"].get<bool>();
        if (j.contains("receiveShadows")) c.receiveShadows = j["receiveShadows"].get<bool>();
        if (j.contains("visible")) c.visible = j["visible"].get<bool>();
        if (j.contains("material")) DeserializeMaterial(j["material"], c.material);
    } else if (componentName == "Light") {
        auto& c = world.GetOrAddComponent<LightComponent>(entity);
        if (j.contains("type")) c.type = static_cast<LightType>(j["type"].get<int>());
        if (j.contains("color")) c.color = JsonToVec3(j["color"], c.color);
        if (j.contains("intensity")) c.intensity = j["intensity"].get<float>();
        if (j.contains("range")) c.range = j["range"].get<float>();
        if (j.contains("spotInnerAngleDeg")) c.spotInnerAngleDeg = j["spotInnerAngleDeg"].get<float>();
        if (j.contains("spotOuterAngleDeg")) c.spotOuterAngleDeg = j["spotOuterAngleDeg"].get<float>();
        if (j.contains("castShadows")) c.castShadows = j["castShadows"].get<bool>();
        if (j.contains("shadowBias")) c.shadowBias = j["shadowBias"].get<float>();
        if (j.contains("shadowNormalBias")) c.shadowNormalBias = j["shadowNormalBias"].get<float>();
    } else if (componentName == "Environment") {
        auto& c = world.GetOrAddComponent<EnvironmentComponent>(entity);
        if (j.contains("hdriPath")) c.hdriPath = j["hdriPath"].get<std::string>();
        if (j.contains("intensity")) c.intensity = j["intensity"].get<float>();
        if (j.contains("skyboxExposure")) c.skyboxExposure = j["skyboxExposure"].get<float>();
        if (j.contains("rotationYawDeg")) c.rotationYawDeg = j["rotationYawDeg"].get<float>();
        if (j.contains("drawSkybox")) c.drawSkybox = j["drawSkybox"].get<bool>();
    } else if (componentName == "RigidBody") {
        auto& c = world.GetOrAddComponent<RigidBodyComponent>(entity);
        if (j.contains("motionType")) c.motionType = static_cast<BodyMotionType>(j["motionType"].get<int>());
        if (j.contains("mass")) c.mass = j["mass"].get<float>();
        if (j.contains("linearDamping")) c.linearDamping = j["linearDamping"].get<float>();
        if (j.contains("angularDamping")) c.angularDamping = j["angularDamping"].get<float>();
        if (j.contains("friction")) c.friction = j["friction"].get<float>();
        if (j.contains("restitution")) c.restitution = j["restitution"].get<float>();
        if (j.contains("gravityFactor")) c.gravityFactor = j["gravityFactor"].get<float>();
        if (j.contains("useGravity")) c.useGravity = j["useGravity"].get<bool>();
        if (j.contains("allowSleep")) c.allowSleep = j["allowSleep"].get<bool>();
        if (j.contains("initialLinearVelocity")) c.initialLinearVelocity = JsonToVec3(j["initialLinearVelocity"], c.initialLinearVelocity);
        if (j.contains("initialAngularVelocity")) c.initialAngularVelocity = JsonToVec3(j["initialAngularVelocity"], c.initialAngularVelocity);
    } else if (componentName == "Collider") {
        auto& c = world.GetOrAddComponent<ColliderComponent>(entity);
        if (j.contains("shapeType")) c.shapeType = static_cast<ColliderShapeType>(j["shapeType"].get<int>());
        if (j.contains("boxHalfExtents")) c.boxHalfExtents = JsonToVec3(j["boxHalfExtents"], c.boxHalfExtents);
        if (j.contains("sphereRadius")) c.sphereRadius = j["sphereRadius"].get<float>();
        if (j.contains("capsuleHalfHeight")) c.capsuleHalfHeight = j["capsuleHalfHeight"].get<float>();
        if (j.contains("capsuleRadius")) c.capsuleRadius = j["capsuleRadius"].get<float>();
        if (j.contains("centerOffset")) c.centerOffset = JsonToVec3(j["centerOffset"], c.centerOffset);
        if (j.contains("isTrigger")) c.isTrigger = j["isTrigger"].get<bool>();
    } else if (componentName == "AudioSource") {
        auto& c = world.GetOrAddComponent<AudioSourceComponent>(entity);
        if (j.contains("clipPath")) c.clipPath = j["clipPath"].get<std::string>();
        if (j.contains("volume")) c.volume = j["volume"].get<float>();
        if (j.contains("pitch")) c.pitch = j["pitch"].get<float>();
        if (j.contains("minDistance")) c.minDistance = j["minDistance"].get<float>();
        if (j.contains("maxDistance")) c.maxDistance = j["maxDistance"].get<float>();
        if (j.contains("loop")) c.loop = j["loop"].get<bool>();
        if (j.contains("spatial3D")) c.spatial3D = j["spatial3D"].get<bool>();
        if (j.contains("playOnStart")) c.playOnStart = j["playOnStart"].get<bool>();
    } else if (componentName == "AudioListener") {
        auto& c = world.GetOrAddComponent<AudioListenerComponent>(entity);
        if (j.contains("isPrimary")) c.isPrimary = j["isPrimary"].get<bool>();
        if (j.contains("masterGain")) c.masterGain = j["masterGain"].get<float>();
    } else if (componentName == "Script") {
        auto& c = world.GetOrAddComponent<ScriptComponent>(entity);
        if (j.contains("scriptPath")) c.scriptPath = j["scriptPath"].get<std::string>();
        if (j.contains("inlineSource")) c.inlineSource = j["inlineSource"].get<std::string>();
        if (j.contains("enabled")) c.enabled = j["enabled"].get<bool>();
    } else {
        return Result::Fail("未知组件名称: " + componentName);
    }

    world.BumpVersion();
    return Result::Ok();
}

Json SceneSerializer::SerializeEntity(const World& world, Entity entity) {
    Json out = Json::object();
    const auto* tag = world.GetComponent<TagComponent>(entity);
    if (!tag) return out;

    out["uuid"] = tag->uuid.ToHexString();
    out["name"] = tag->name;

    const Entity parent = world.GetParent(entity);
    if (world.IsAlive(parent)) {
        if (const auto* pTag = world.GetComponent<TagComponent>(parent)) {
            out["parentUuid"] = pTag->uuid.ToHexString();
        }
    } else {
        out["parentUuid"] = "";
    }

    static const char* kAllComponents[] = {
        "Tag", "Transform", "Camera", "MeshRenderer", "Light", "Environment",
        "RigidBody", "Collider", "AudioSource", "AudioListener", "Script"
    };
    Json comps = Json::object();
    for (const char* name : kAllComponents) {
        Json val = SerializeComponentJson(world, entity, name);
        if (!val.is_null()) {
            comps[name] = std::move(val);
        }
    }
    out["components"] = std::move(comps);
    return out;
}

Json SceneSerializer::SerializeWorld(const World& world) {
    Json root;
    root["format"] = "vipterra.scene";
    root["version"] = 1;
    Json entities = Json::array();
    for (Entity e : world.GetAliveEntities()) {
        entities.push_back(SerializeEntity(world, e));
    }
    root["entities"] = std::move(entities);
    return root;
}

Result SceneSerializer::DeserializeWorld(World& world, const Json& json) {
    if (!json.is_object() || !json.contains("entities") || !json["entities"].is_array()) {
        return Result::Fail("无效的场景 JSON 结构");
    }

    world.Clear();
    std::unordered_map<std::string, Entity> uuidToEntity;
    std::vector<std::pair<Entity, std::string>> pendingParents;

    // 第一遍：创建实体与全部组件
    for (const auto& ej : json["entities"]) {
        const std::string name = ej.value("name", "Entity");
        const std::string uuidStr = ej.value("uuid", "");
        const Uuid forcedUuid = uuidStr.empty() ? Uuid::Generate() : Uuid::FromHexString(uuidStr);

        Entity e = world.CreateEntity(name, forcedUuid);
        uuidToEntity[forcedUuid.ToHexString()] = e;

        if (ej.contains("components") && ej["components"].is_object()) {
            for (const auto& [compName, compVal] : ej["components"].items()) {
                ApplyComponentJson(world, e, compName, compVal);
            }
        }

        const std::string parentUuid = ej.value("parentUuid", "");
        if (!parentUuid.empty()) {
            pendingParents.emplace_back(e, parentUuid);
        }
    }

    // 第二遍：根据 UUID 恢复父子层级关系
    for (const auto& [child, parentUuid] : pendingParents) {
        auto it = uuidToEntity.find(parentUuid);
        if (it != uuidToEntity.end()) {
            world.SetParent(child, it->second);
        }
    }

    TransformSystem::UpdateAll(world);
    return Result::Ok();
}

Result SceneSerializer::SaveScene(const World& world, const std::string& path) {
    const std::string text = SerializeWorld(world).dump(2);
    if (!FileSystem::WriteTextFile(path, text)) {
        return Result::Fail("写入场景文件失败: " + path);
    }
    return Result::Ok();
}

Result SceneSerializer::LoadScene(World& world, const std::string& path) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) {
        return Result::Fail("读取场景文件失败: " + resolved);
    }
    try {
        const Json doc = Json::parse(text);
        return DeserializeWorld(world, doc);
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("解析场景 JSON 异常: ") + ex.what());
    }
}

Result SceneSerializer::SavePrefab(const World& world, Entity rootEntity, const std::string& path) {
    if (!world.IsAlive(rootEntity)) {
        return Result::Fail("无法保存预制体：根实体无效");
    }

    std::vector<Entity> subtree;
    CollectSubtree(world, rootEntity, subtree);

    const std::string rootUuid = world.GetComponent<TagComponent>(rootEntity)->uuid.ToHexString();
    Json doc;
    doc["format"] = "vipterra.prefab";
    doc["version"] = 1;
    doc["rootUuid"] = rootUuid;
    Json entities = Json::array();
    for (Entity e : subtree) {
        Json ej = SerializeEntity(world, e);
        // 根节点置空 parentUuid，保证实例化时独立挂载
        if (e == rootEntity) {
            ej["parentUuid"] = "";
        }
        entities.push_back(std::move(ej));
    }
    doc["entities"] = std::move(entities);

    if (!FileSystem::WriteTextFile(path, doc.dump(2))) {
        return Result::Fail("写入预制体文件失败: " + path);
    }
    return Result::Ok();
}

Entity SceneSerializer::InstantiatePrefab(
    World& world,
    const std::string& path,
    std::optional<Vec3> positionOverride,
    std::optional<Quat> rotationOverride,
    const std::string& nameOverride
) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) {
        VIPTERRA_LOG_ERROR("Prefab", "读取预制体失败: ", resolved);
        return Entity::Null();
    }

    Json doc;
    try {
        doc = Json::parse(text);
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("Prefab", "解析预制体 JSON 失败: ", ex.what());
        return Entity::Null();
    }

    if (!doc.contains("entities") || !doc["entities"].is_array()) {
        return Entity::Null();
    }

    const std::string origRootUuid = doc.value("rootUuid", "");
    std::unordered_map<std::string, Entity> oldUuidToNewEntity;
    std::vector<std::pair<Entity, std::string>> pendingParents;
    Entity newRoot = Entity::Null();

    for (const auto& ej : doc["entities"]) {
        const std::string oldUuid = ej.value("uuid", "");
        const bool isRoot = (!origRootUuid.empty() && oldUuid == origRootUuid) || newRoot.IsNull();
        const std::string name = (isRoot && !nameOverride.empty()) ? nameOverride : ej.value("name", "PrefabEntity");

        // 实例化时始终生成全新的 UUID，允许同场景多次实例化不冲突
        Entity e = world.CreateEntity(name);
        oldUuidToNewEntity[oldUuid] = e;
        if (isRoot) newRoot = e;

        if (ej.contains("components") && ej["components"].is_object()) {
            for (const auto& [compName, compVal] : ej["components"].items()) {
                Json copy = compVal;
                if (compName == "Tag") {
                    copy.erase("uuid"); // 保持新生成的 UUID
                    if (isRoot && !nameOverride.empty()) copy["name"] = nameOverride;
                }
                ApplyComponentJson(world, e, compName, copy);
            }
        }

        const std::string parentOldUuid = ej.value("parentUuid", "");
        if (!parentOldUuid.empty()) {
            pendingParents.emplace_back(e, parentOldUuid);
        }
    }

    for (const auto& [child, oldParentUuid] : pendingParents) {
        auto it = oldUuidToNewEntity.find(oldParentUuid);
        if (it != oldUuidToNewEntity.end()) {
            world.SetParent(child, it->second);
        }
    }

    if (world.IsAlive(newRoot)) {
        auto* tf = world.GetComponent<TransformComponent>(newRoot);
        if (positionOverride.has_value()) tf->position = *positionOverride;
        if (rotationOverride.has_value()) tf->rotation = *rotationOverride;
        tf->dirty = true;
    }

    TransformSystem::UpdateAll(world);
    return newRoot;
}

} // namespace vipterra
