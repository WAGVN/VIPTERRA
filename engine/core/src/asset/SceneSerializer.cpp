/**
 * @file SceneSerializer.cpp
 * @brief 场景（.vscene）与预制体（.vprefab）全量 JSON 序列化实现
 */

#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/gameplay/CombatSystem.h"
#include "vipterra/gameplay/InventorySystem.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;

namespace vipterra {

static Result ApplyComponentJsonNoBump(World& world, Entity entity, const std::string& componentName, const Json& j);

namespace {

float SafeFloat(float v, float def = 0.0f) noexcept {
    return std::isfinite(v) ? v : def;
}

Json Vec2ToJson(const Vec2& v) { return Json::array({SafeFloat(v.x), SafeFloat(v.y)}); }
Json Vec3ToJson(const Vec3& v) { return Json::array({SafeFloat(v.x), SafeFloat(v.y), SafeFloat(v.z)}); }
Json Vec4ToJson(const Vec4& v) { return Json::array({SafeFloat(v.x), SafeFloat(v.y), SafeFloat(v.z), SafeFloat(v.w)}); }
Json QuatToJson(const Quat& q) { return Json::array({SafeFloat(q.w, 1.0f), SafeFloat(q.x), SafeFloat(q.y), SafeFloat(q.z)}); }

Vec2 JsonToVec2(const Json& j, const Vec2& def) {
    if (j.is_array() && j.size() >= 2 && j[0].is_number() && j[1].is_number()) {
        return Vec2(SafeFloat(j[0].get<float>(), def.x), SafeFloat(j[1].get<float>(), def.y));
    }
    return def;
}

Vec3 JsonToVec3(const Json& j, const Vec3& def) {
    if (j.is_array() && j.size() >= 3 && j[0].is_number() && j[1].is_number() && j[2].is_number()) {
        return Vec3(SafeFloat(j[0].get<float>(), def.x),
                    SafeFloat(j[1].get<float>(), def.y),
                    SafeFloat(j[2].get<float>(), def.z));
    }
    return def;
}

Vec4 JsonToVec4(const Json& j, const Vec4& def) {
    if (j.is_array() && j.size() >= 4 && j[0].is_number() && j[1].is_number() && j[2].is_number() && j[3].is_number()) {
        return Vec4(SafeFloat(j[0].get<float>(), def.x),
                    SafeFloat(j[1].get<float>(), def.y),
                    SafeFloat(j[2].get<float>(), def.z),
                    SafeFloat(j[3].get<float>(), def.w));
    }
    return def;
}

Quat JsonToQuat(const Json& j, const Quat& def) {
    if (j.is_array() && j.size() >= 4 && j[0].is_number() && j[1].is_number() && j[2].is_number() && j[3].is_number()) {
        Quat q(SafeFloat(j[0].get<float>(), def.w),
               SafeFloat(j[1].get<float>(), def.x),
               SafeFloat(j[2].get<float>(), def.y),
               SafeFloat(j[3].get<float>(), def.z));
        const float l2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        return (l2 > 1e-12f) ? (q * (1.0f / std::sqrt(l2))) : def;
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
        {"nearestFilter", m.nearestFilter},
        {"uvScale", Vec2ToJson(m.uvScale)},
        {"uvOffset", Vec2ToJson(m.uvOffset)},
        {"baseColorTexture", m.baseColorTexture},
        {"normalTexture", m.normalTexture},
        {"metallicRoughnessTexture", m.metallicRoughnessTexture},
        {"occlusionTexture", m.occlusionTexture},
        {"emissiveTexture", m.emissiveTexture},
        {"shadingModel", static_cast<int>(m.shadingModel)},
        {"toonShadowColor", Vec3ToJson(m.toonShadowColor)},
        {"toonShadowThreshold", m.toonShadowThreshold},
        {"toonShadowSmoothness", m.toonShadowSmoothness},
        {"rimColor", Vec3ToJson(m.rimColor)},
        {"rimPower", m.rimPower},
        {"rimIntensity", m.rimIntensity},
        {"outlineWidth", m.outlineWidth},
        {"outlineColor", Vec4ToJson(m.outlineColor)},
        {"windStrength", m.windStrength},
        {"windFrequency", m.windFrequency},
        {"waterWaveScale", m.waterWaveScale},
        {"waterWaveSpeed", m.waterWaveSpeed},
        {"voxelDynamicLighting", m.voxelDynamicLighting}
    };
}

void DeserializeMaterial(const Json& j, PbrMaterialData& m) {
    if (!j.is_object()) return;
    if (j.contains("name") && j["name"].is_string()) m.name = j["name"].get<std::string>();
    if (j.contains("baseColorFactor")) m.baseColorFactor = JsonToVec4(j["baseColorFactor"], m.baseColorFactor);
    if (j.contains("metallicFactor") && j["metallicFactor"].is_number()) m.metallicFactor = SafeFloat(j["metallicFactor"].get<float>(), m.metallicFactor);
    if (j.contains("roughnessFactor") && j["roughnessFactor"].is_number()) m.roughnessFactor = SafeFloat(j["roughnessFactor"].get<float>(), m.roughnessFactor);
    if (j.contains("emissiveFactor")) m.emissiveFactor = JsonToVec3(j["emissiveFactor"], m.emissiveFactor);
    if (j.contains("normalScale") && j["normalScale"].is_number()) m.normalScale = SafeFloat(j["normalScale"].get<float>(), m.normalScale);
    if (j.contains("occlusionStrength") && j["occlusionStrength"].is_number()) m.occlusionStrength = SafeFloat(j["occlusionStrength"].get<float>(), m.occlusionStrength);
    if (j.contains("alphaCutoff") && j["alphaCutoff"].is_number()) m.alphaCutoff = SafeFloat(j["alphaCutoff"].get<float>(), m.alphaCutoff);
    if (j.contains("alphaMode") && j["alphaMode"].is_number_integer()) m.alphaMode = static_cast<AlphaMode>(j["alphaMode"].get<int>());
    if (j.contains("doubleSided") && j["doubleSided"].is_boolean()) m.doubleSided = j["doubleSided"].get<bool>();
    if (j.contains("nearestFilter") && j["nearestFilter"].is_boolean()) m.nearestFilter = j["nearestFilter"].get<bool>();
    if (j.contains("uvScale")) m.uvScale = JsonToVec2(j["uvScale"], m.uvScale);
    if (j.contains("uvOffset")) m.uvOffset = JsonToVec2(j["uvOffset"], m.uvOffset);
    if (j.contains("baseColorTexture") && j["baseColorTexture"].is_string()) m.baseColorTexture = j["baseColorTexture"].get<std::string>();
    if (j.contains("normalTexture") && j["normalTexture"].is_string()) m.normalTexture = j["normalTexture"].get<std::string>();
    if (j.contains("metallicRoughnessTexture") && j["metallicRoughnessTexture"].is_string()) m.metallicRoughnessTexture = j["metallicRoughnessTexture"].get<std::string>();
    if (j.contains("occlusionTexture") && j["occlusionTexture"].is_string()) m.occlusionTexture = j["occlusionTexture"].get<std::string>();
    if (j.contains("emissiveTexture") && j["emissiveTexture"].is_string()) m.emissiveTexture = j["emissiveTexture"].get<std::string>();
    if (j.contains("shadingModel") && j["shadingModel"].is_number_integer()) m.shadingModel = static_cast<ShadingModel>(j["shadingModel"].get<int>());
    if (j.contains("toonShadowColor")) m.toonShadowColor = JsonToVec3(j["toonShadowColor"], m.toonShadowColor);
    if (j.contains("toonShadowThreshold") && j["toonShadowThreshold"].is_number()) m.toonShadowThreshold = SafeFloat(j["toonShadowThreshold"].get<float>(), m.toonShadowThreshold);
    if (j.contains("toonShadowSmoothness") && j["toonShadowSmoothness"].is_number()) m.toonShadowSmoothness = SafeFloat(j["toonShadowSmoothness"].get<float>(), m.toonShadowSmoothness);
    if (j.contains("rimColor")) m.rimColor = JsonToVec3(j["rimColor"], m.rimColor);
    if (j.contains("rimPower") && j["rimPower"].is_number()) m.rimPower = SafeFloat(j["rimPower"].get<float>(), m.rimPower);
    if (j.contains("rimIntensity") && j["rimIntensity"].is_number()) m.rimIntensity = SafeFloat(j["rimIntensity"].get<float>(), m.rimIntensity);
    if (j.contains("outlineWidth") && j["outlineWidth"].is_number()) m.outlineWidth = SafeFloat(j["outlineWidth"].get<float>(), m.outlineWidth);
    if (j.contains("outlineColor")) m.outlineColor = JsonToVec4(j["outlineColor"], m.outlineColor);
    if (j.contains("windStrength") && j["windStrength"].is_number()) m.windStrength = SafeFloat(j["windStrength"].get<float>(), m.windStrength);
    if (j.contains("windFrequency") && j["windFrequency"].is_number()) m.windFrequency = SafeFloat(j["windFrequency"].get<float>(), m.windFrequency);
    if (j.contains("waterWaveScale") && j["waterWaveScale"].is_number()) m.waterWaveScale = SafeFloat(j["waterWaveScale"].get<float>(), m.waterWaveScale);
    if (j.contains("waterWaveSpeed") && j["waterWaveSpeed"].is_number()) m.waterWaveSpeed = SafeFloat(j["waterWaveSpeed"].get<float>(), m.waterWaveSpeed);
    if (j.contains("voxelDynamicLighting") && j["voxelDynamicLighting"].is_boolean()) m.voxelDynamicLighting = j["voxelDynamicLighting"].get<bool>();
}

void CollectSubtree(const World& world, Entity e, std::vector<Entity>& out) {
    if (!world.IsAlive(e)) return;
    out.push_back(e);
    for (Entity c : world.GetChildrenRaw(e)) {
        CollectSubtree(world, c, out);
    }
}

/// 内存预制体原型缓存：同一 .vprefab 文件仅初次或 mtime 变化时解析 JSON，后续通过 CopyEntityFrom 零 JSON 克隆
struct PrefabTemplate {
    World protoWorld;
    std::vector<Entity> entities;
    std::vector<int> parentIndices;
    std::vector<int> boneAttachTargetIndices;
    std::vector<int> camRigTargetIndices;
    std::vector<int> skeletonLinkTargetIndices;
    int rootIndex = 0;
    std::size_t sourceBytes = 0;
    bool hasMtime = false;
    fs::file_time_type mtime{};
};

std::mutex& PrefabCacheMutex() {
    static std::mutex s_mtx;
    return s_mtx;
}

std::unordered_map<std::string, std::shared_ptr<const PrefabTemplate>>& PrefabCacheMap() {
    static std::unordered_map<std::string, std::shared_ptr<const PrefabTemplate>> s_cache;
    return s_cache;
}

std::shared_ptr<const PrefabTemplate> GetOrBuildPrefabTemplate(
    const std::string& path,
    std::size_t* outEstimatedBytes = nullptr
) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::error_code ec;
    const auto diskMtime = fs::last_write_time(fs::u8path(resolved), ec);
    const bool hasDiskMtime = !ec;

    {
        std::lock_guard<std::mutex> lock(PrefabCacheMutex());
        auto& cache = PrefabCacheMap();
        if (auto it = cache.find(resolved); it != cache.end() && it->second) {
            if (!hasDiskMtime || (it->second->hasMtime && it->second->mtime == diskMtime)) {
                if (outEstimatedBytes) *outEstimatedBytes = it->second->sourceBytes;
                return it->second;
            }
        }
    }

    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) {
        VIPTERRA_LOG_ERROR("Prefab", "Failed to read prefab: ", resolved);
        return nullptr;
    }

    Json doc;
    try {
        doc = Json::parse(text);
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("Prefab", "Failed to parse prefab JSON: ", ex.what());
        return nullptr;
    }

    if (!doc.contains("entities") || !doc["entities"].is_array() || doc["entities"].empty()) {
        return nullptr;
    }

    auto built = std::make_shared<PrefabTemplate>();
    built->hasMtime = hasDiskMtime;
    built->mtime = diskMtime;
    built->sourceBytes = text.size();

    const std::string origRootUuid = doc.value("rootUuid", "");
    std::unordered_map<std::string, int> oldUuidToIdx;
    std::vector<std::string> parentUuids;
    oldUuidToIdx.reserve(doc["entities"].size());
    built->entities.reserve(doc["entities"].size());
    parentUuids.reserve(doc["entities"].size());

    bool foundRoot = false;
    for (const auto& ej : doc["entities"]) {
        const std::string oldUuid = ej.value("uuid", "");
        const std::string name = ej.value("name", "PrefabEntity");
        const int curIdx = static_cast<int>(built->entities.size());
        if (!foundRoot && ((!origRootUuid.empty() && oldUuid == origRootUuid) || origRootUuid.empty())) {
            built->rootIndex = curIdx;
            foundRoot = true;
        }

        Entity e = built->protoWorld.CreateEntity(name);
        built->entities.push_back(e);
        if (!oldUuid.empty()) {
            oldUuidToIdx[oldUuid] = curIdx;
        }

        if (ej.contains("components") && ej["components"].is_object()) {
            for (const auto& [compName, compVal] : ej["components"].items()) {
                Json copy = compVal;
                if (compName == "Tag") {
                    copy.erase("uuid");
                }
                ApplyComponentJsonNoBump(built->protoWorld, e, compName, copy);
            }
        }
        parentUuids.push_back(ej.value("parentUuid", ""));
    }

    built->parentIndices.assign(built->entities.size(), -1);
    built->boneAttachTargetIndices.assign(built->entities.size(), -1);
    built->camRigTargetIndices.assign(built->entities.size(), -1);
    built->skeletonLinkTargetIndices.assign(built->entities.size(), -1);
    for (std::size_t i = 0; i < built->entities.size(); ++i) {
        if (!parentUuids[i].empty()) {
            if (auto it = oldUuidToIdx.find(parentUuids[i]); it != oldUuidToIdx.end()) {
                built->parentIndices[i] = it->second;
            }
        }
        if (const auto* ba = built->protoWorld.GetComponent<BoneAttachmentComponent>(built->entities[i])) {
            if (ba->targetUuid.IsValid()) {
                if (auto it = oldUuidToIdx.find(ba->targetUuid.ToHexString()); it != oldUuidToIdx.end()) {
                    built->boneAttachTargetIndices[i] = it->second;
                }
            }
        }
        if (const auto* rig = built->protoWorld.GetComponent<CameraRigComponent>(built->entities[i])) {
            if (rig->targetUuid.IsValid()) {
                if (auto it = oldUuidToIdx.find(rig->targetUuid.ToHexString()); it != oldUuidToIdx.end()) {
                    built->camRigTargetIndices[i] = it->second;
                }
            }
        }
        if (const auto* sl = built->protoWorld.GetComponent<SkeletonLinkComponent>(built->entities[i])) {
            if (sl->animatorUuid.IsValid()) {
                if (auto it = oldUuidToIdx.find(sl->animatorUuid.ToHexString()); it != oldUuidToIdx.end()) {
                    built->skeletonLinkTargetIndices[i] = it->second;
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(PrefabCacheMutex());
        PrefabCacheMap()[resolved] = built;
    }
    if (outEstimatedBytes) *outEstimatedBytes = built->sourceBytes;
    return built;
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
                {"enableCCD", c->enableCCD},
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
                {"cylinderHalfHeight", c->cylinderHalfHeight},
                {"cylinderRadius", c->cylinderRadius},
                {"meshAssetKey", c->meshAssetKey},
                {"centerOffset", Vec3ToJson(c->centerOffset)},
                {"isTrigger", c->isTrigger},
                {"collisionLayer", c->collisionLayer},
                {"collisionMask", c->collisionMask},
                {"hitboxTag", c->hitboxTag}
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
                {"playOnStart", c->playOnStart},
                {"bus", static_cast<int>(c->bus)},
                {"rolloff", static_cast<int>(c->rolloff)},
                {"rolloffFactor", c->rolloffFactor}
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
    } else if (componentName == "Animator") {
        if (const auto* c = world.GetComponent<AnimatorComponent>(entity)) {
            return {
                {"assetPath", c->assetPath},
                {"skeletonIndex", c->skeletonIndex},
                {"currentClip", c->currentClip},
                {"playbackSpeed", c->playbackSpeed},
                {"playing", c->playing},
                {"loop", c->loop},
                {"upperBodyClip", c->upperBodyClip},
                {"upperBodyWeight", c->upperBodyWeight},
                {"upperBodyRootBone", c->upperBodyRootBone},
                {"upperBodyLoop", c->upperBodyLoop},
                {"morphWeights", c->morphWeights},
                {"lookAtEnabled", c->lookAtEnabled},
                {"lookAtWorldTarget", Vec3ToJson(c->lookAtWorldTarget)},
                {"lookAtBoneName", c->lookAtBoneName},
                {"lookAtWeight", c->lookAtWeight},
                {"lookAtMaxAngleDeg", c->lookAtMaxAngleDeg},
                {"extractRootMotion", c->extractRootMotion},
                {"rootMotionBoneName", c->rootMotionBoneName},
                {"enableFootIk", c->enableFootIk},
                {"leftFootBone", c->leftFootBone},
                {"rightFootBone", c->rightFootBone}
            };
        }
    } else if (componentName == "BoneAttachment") {
        if (const auto* c = world.GetComponent<BoneAttachmentComponent>(entity)) {
            Uuid tUuid = c->targetUuid;
            if (!c->targetEntity.IsNull() && world.IsAlive(c->targetEntity)) {
                if (const auto* tt = world.GetComponent<TagComponent>(c->targetEntity)) tUuid = tt->uuid;
            }
            return {
                {"targetUuid", tUuid.IsValid() ? tUuid.ToHexString() : std::string{}},
                {"boneName", c->boneName},
                {"localPosition", Vec3ToJson(c->localPosition)},
                {"localEulerDeg", Vec3ToJson(c->localEulerDeg)},
                {"localScale", Vec3ToJson(c->localScale)}
            };
        }
    } else if (componentName == "SkeletonLink") {
        if (const auto* c = world.GetComponent<SkeletonLinkComponent>(entity)) {
            Uuid aUuid = c->animatorUuid;
            if (!c->animatorEntity.IsNull() && world.IsAlive(c->animatorEntity)) {
                if (const auto* tt = world.GetComponent<TagComponent>(c->animatorEntity)) aUuid = tt->uuid;
            }
            return { {"animatorUuid", aUuid.IsValid() ? aUuid.ToHexString() : std::string{}} };
        }
    } else if (componentName == "LodGroup") {
        if (const auto* c = world.GetComponent<LodGroupComponent>(entity)) {
            Json arr = Json::array();
            for (const auto& lv : c->levels) {
                arr.push_back({ {"meshPath", lv.meshPath}, {"maxDistance", lv.maxDistance} });
            }
            return { {"cullDistance", c->cullDistance}, {"levels", std::move(arr)} };
        }
    } else if (componentName == "CharacterController") {
        if (const auto* c = world.GetComponent<CharacterControllerComponent>(entity)) {
            return {
                {"radius", c->radius},
                {"standingHeight", c->standingHeight},
                {"crouchHeight", c->crouchHeight},
                {"proneHeight", c->proneHeight},
                {"maxSlopeAngleDeg", c->maxSlopeAngleDeg},
                {"maxStepHeight", c->maxStepHeight},
                {"mass", c->mass},
                {"gravityScale", c->gravityScale},
                {"jumpSpeed", c->jumpSpeed},
                {"collisionLayer", c->collisionLayer},
                {"collisionMask", c->collisionMask},
                {"stance", static_cast<int>(c->stance)},
                {"swimHeight", c->swimHeight},
                {"movementMode", static_cast<int>(c->movementMode)},
                {"climbSpeed", c->climbSpeed},
                {"glideGravityScale", c->glideGravityScale},
                {"glideMaxFallSpeed", c->glideMaxFallSpeed},
                {"swimSpeed", c->swimSpeed},
                {"flySpeed", c->flySpeed},
                {"sneakEdgeClamp", c->sneakEdgeClamp}
            };
        }
    } else if (componentName == "Vehicle") {
        if (const auto* c = world.GetComponent<VehicleComponent>(entity)) {
            Json wArr = Json::array();
            for (const auto& w : c->wheels) {
                wArr.push_back({
                    {"position", Vec3ToJson(w.position)},
                    {"radius", w.radius},
                    {"width", w.width},
                    {"suspensionMinLength", w.suspensionMinLength},
                    {"suspensionMaxLength", w.suspensionMaxLength},
                    {"suspensionFrequency", w.suspensionFrequency},
                    {"suspensionDamping", w.suspensionDamping},
                    {"steerable", w.steerable},
                    {"driven", w.driven},
                    {"hasHandbrake", w.hasHandbrake}
                });
            }
            return {
                {"chassisHalfExtents", Vec3ToJson(c->chassisHalfExtents)},
                {"chassisMass", c->chassisMass},
                {"centerOfMassDrop", c->centerOfMassDrop},
                {"maxEngineTorque", c->maxEngineTorque},
                {"maxRpm", c->maxRpm},
                {"maxSteerAngleDeg", c->maxSteerAngleDeg},
                {"collisionLayer", c->collisionLayer},
                {"collisionMask", c->collisionMask},
                {"wheels", std::move(wArr)}
            };
        }
    } else if (componentName == "Terrain") {
        if (const auto* c = world.GetComponent<TerrainComponent>(entity)) {
            Json lPaths = Json::array();
            for (const auto& p : c->layerAlbedoPaths) lPaths.push_back(p);
            Json nPaths = Json::array();
            for (const auto& p : c->layerNormalPaths) nPaths.push_back(p);
            Json lodDists = Json::array();
            for (float d : c->lodDistances) lodDists.push_back(d);
            Json out = {
                {"heightmapPath", c->heightmapPath},
                {"splatmapPath", c->splatmapPath},
                {"layerAlbedoPaths", std::move(lPaths)},
                {"layerNormalPaths", std::move(nPaths)},
                {"layerUvScales", Vec4ToJson(c->layerUvScales)},
                {"layerRoughness", Vec4ToJson(c->layerRoughness)},
                {"sizeX", c->sizeX},
                {"sizeZ", c->sizeZ},
                {"maxHeight", c->maxHeight},
                {"sampleCount", c->sampleCount},
                {"castShadows", c->castShadows},
                {"receiveShadows", c->receiveShadows},
                {"isTiled", c->isTiled},
                {"tileX", c->tileX},
                {"tileZ", c->tileZ},
                {"maxLodLevels", c->maxLodLevels},
                {"skirtDepth", c->skirtDepth},
                {"lodDistances", std::move(lodDists)}
            };
            if (c->heightmapPath.empty() && !c->heights.empty()) {
                out["heights"] = c->heights;
            }
            return out;
        }
    } else if (componentName == "ParticleEmitter") {
        if (const auto* c = world.GetComponent<ParticleEmitterComponent>(entity)) {
            return {
                {"texturePath", c->texturePath},
                {"atlasCols", c->atlasCols},
                {"atlasRows", c->atlasRows},
                {"playing", c->playing},
                {"loop", c->loop},
                {"additive", c->additive},
                {"spawnRate", c->spawnRate},
                {"maxParticles", c->maxParticles},
                {"minLifetime", c->minLifetime},
                {"maxLifetime", c->maxLifetime},
                {"spawnBoxExtents", Vec3ToJson(c->spawnBoxExtents)},
                {"initialVelocity", Vec3ToJson(c->initialVelocity)},
                {"velocitySpread", Vec3ToJson(c->velocitySpread)},
                {"acceleration", Vec3ToJson(c->acceleration)},
                {"drag", c->drag},
                {"startSize", c->startSize},
                {"endSize", c->endSize},
                {"startColor", Vec4ToJson(c->startColor)},
                {"endColor", Vec4ToJson(c->endColor)}
            };
        }
    } else if (componentName == "InstancedMesh") {
        if (const auto* c = world.GetComponent<InstancedMeshComponent>(entity)) {
            Json tArr = Json::array();
            for (const auto& m : c->transforms) {
                Json row = Json::array();
                for (int col = 0; col < 4; ++col) {
                    for (int r = 0; r < 4; ++r) row.push_back(m[col][r]);
                }
                tArr.push_back(std::move(row));
            }
            Json cArr = Json::array();
            for (const auto& col : c->colors) cArr.push_back(Vec4ToJson(col));
            return {
                {"meshPath", c->meshPath},
                {"primitive", static_cast<int>(c->primitive)},
                {"material", SerializeMaterial(c->material)},
                {"castShadows", c->castShadows},
                {"receiveShadows", c->receiveShadows},
                {"visible", c->visible},
                {"transforms", std::move(tArr)},
                {"colors", std::move(cArr)}
            };
        }
    } else if (componentName == "TrailRenderer") {
        if (const auto* c = world.GetComponent<TrailRendererComponent>(entity)) {
            return {
                {"width", c->width},
                {"lifetime", c->lifetime},
                {"minVertexDistance", c->minVertexDistance},
                {"texturePath", c->texturePath},
                {"additive", c->additive},
                {"emitting", c->emitting},
                {"startColor", Vec4ToJson(c->startColor)},
                {"endColor", Vec4ToJson(c->endColor)}
            };
        }
    } else if (componentName == "CameraRig") {
        if (const auto* c = world.GetComponent<CameraRigComponent>(entity)) {
            Uuid tUuid = c->targetUuid;
            if (!c->targetEntity.IsNull() && world.IsAlive(c->targetEntity)) {
                if (const auto* tt = world.GetComponent<TagComponent>(c->targetEntity)) tUuid = tt->uuid;
            }
            return {
                {"mode", static_cast<int>(c->mode)},
                {"targetUuid", tUuid.IsValid() ? tUuid.ToHexString() : std::string{}},
                {"pivotOffset", Vec3ToJson(c->pivotOffset)},
                {"armLength", c->armLength},
                {"minArmLength", c->minArmLength},
                {"maxArmLength", c->maxArmLength},
                {"yawDeg", c->yawDeg},
                {"pitchDeg", c->pitchDeg},
                {"followSmoothness", c->followSmoothness},
                {"collisionProbeRadius", c->collisionProbeRadius},
                {"baseFov", c->baseFov},
                {"targetFov", c->targetFov}
            };
        }
    } else if (componentName == "NavAgent") {
        if (const auto* c = world.GetComponent<NavAgentComponent>(entity)) {
            return {
                {"moveSpeed", c->moveSpeed},
                {"stoppingDistance", c->stoppingDistance},
                {"autoMove", c->autoMove}
            };
        }
    } else if (componentName == "AiPerception") {
        if (const auto* c = world.GetComponent<AiPerceptionComponent>(entity)) {
            return {
                {"sightRange", c->sightRange},
                {"sightFovDeg", c->sightFovDeg},
                {"hearingRange", c->hearingRange},
                {"leashDistance", c->leashDistance},
                {"homePosition", Vec3ToJson(c->homePosition)},
                {"hasHome", c->hasHome},
                {"targetTag", c->targetTag},
                {"activeScheduleRole", c->activeScheduleRole}
            };
        }
    } else if (componentName == "AttributeSet") {
        if (const auto* c = world.GetComponent<AttributeSetComponent>(entity)) {
            return {
                {"baseValues", c->baseValues},
                {"shieldAmount", c->shieldAmount},
                {"invulnerableTimer", c->invulnerableTimer}
            };
        }
    } else if (componentName == "StatusEffect") {
        if (const auto* c = world.GetComponent<StatusEffectComponent>(entity)) {
            Json arr = Json::array();
            for (const auto& ef : c->effects) {
                arr.push_back({
                    {"id", ef.id}, {"tag", ef.tag}, {"duration", ef.duration},
                    {"remaining", ef.remaining}, {"stacks", ef.stacks}, {"gaugeUnits", ef.gaugeUnits}
                });
            }
            return { {"effects", std::move(arr)} };
        }
    } else if (componentName == "Inventory") {
        if (const auto* c = world.GetComponent<InventoryComponent>(entity)) {
            Json arr = Json::array();
            for (const auto& s : c->slots) {
                arr.push_back({
                    {"itemId", s.itemId}, {"count", s.count},
                    {"durability", s.durability}, {"metadataJson", s.metadataJson}
                });
            }
            return { {"selectedSlot", c->selectedSlot}, {"slots", std::move(arr)} };
        }
    }
    return nullptr;
}

static Result ApplyComponentJsonNoBump(World& world, Entity entity, const std::string& componentName, const Json& j) {
    if (!world.IsAlive(entity)) return Result::Fail("实体不存在");
    if (!j.is_object()) return Result::Fail("组件 JSON 数据必须是对象");
    try {

    if (componentName == "Tag") {
        auto& c = world.GetOrAddComponent<TagComponent>(entity);
        if (j.contains("name")) c.name = j["name"].get<std::string>();
        if (j.contains("tag")) c.tag = j["tag"].get<std::string>();
        if (j.contains("active")) c.active = j["active"].get<bool>();
        if (j.contains("uuid")) {
            const Uuid u = Uuid::FromHexString(j["uuid"].get<std::string>());
            if (u.IsValid()) world.SetEntityUuid(entity, u);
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
        if (j.contains("enableCCD")) c.enableCCD = j["enableCCD"].get<bool>();
        if (j.contains("initialLinearVelocity")) c.initialLinearVelocity = JsonToVec3(j["initialLinearVelocity"], c.initialLinearVelocity);
        if (j.contains("initialAngularVelocity")) c.initialAngularVelocity = JsonToVec3(j["initialAngularVelocity"], c.initialAngularVelocity);
    } else if (componentName == "Collider") {
        auto& c = world.GetOrAddComponent<ColliderComponent>(entity);
        if (j.contains("shapeType")) c.shapeType = static_cast<ColliderShapeType>(j["shapeType"].get<int>());
        if (j.contains("boxHalfExtents")) c.boxHalfExtents = JsonToVec3(j["boxHalfExtents"], c.boxHalfExtents);
        if (j.contains("sphereRadius")) c.sphereRadius = j["sphereRadius"].get<float>();
        if (j.contains("capsuleHalfHeight")) c.capsuleHalfHeight = j["capsuleHalfHeight"].get<float>();
        if (j.contains("capsuleRadius")) c.capsuleRadius = j["capsuleRadius"].get<float>();
        if (j.contains("cylinderHalfHeight")) c.cylinderHalfHeight = j["cylinderHalfHeight"].get<float>();
        if (j.contains("cylinderRadius")) c.cylinderRadius = j["cylinderRadius"].get<float>();
        if (j.contains("meshAssetKey")) c.meshAssetKey = j["meshAssetKey"].get<std::string>();
        if (j.contains("centerOffset")) c.centerOffset = JsonToVec3(j["centerOffset"], c.centerOffset);
        if (j.contains("isTrigger")) c.isTrigger = j["isTrigger"].get<bool>();
        if (j.contains("collisionLayer")) c.collisionLayer = j["collisionLayer"].get<std::uint16_t>();
        if (j.contains("collisionMask")) c.collisionMask = j["collisionMask"].get<std::uint16_t>();
        if (j.contains("hitboxTag")) c.hitboxTag = j["hitboxTag"].get<std::string>();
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
        if (j.contains("bus")) c.bus = static_cast<AudioBus>(j["bus"].get<int>());
        if (j.contains("rolloff")) c.rolloff = static_cast<AudioRolloff>(j["rolloff"].get<int>());
        if (j.contains("rolloffFactor")) c.rolloffFactor = j["rolloffFactor"].get<float>();
    } else if (componentName == "AudioListener") {
        auto& c = world.GetOrAddComponent<AudioListenerComponent>(entity);
        if (j.contains("isPrimary")) c.isPrimary = j["isPrimary"].get<bool>();
        if (j.contains("masterGain")) c.masterGain = j["masterGain"].get<float>();
    } else if (componentName == "Script") {
        auto& c = world.GetOrAddComponent<ScriptComponent>(entity);
        if (j.contains("scriptPath")) c.scriptPath = j["scriptPath"].get<std::string>();
        if (j.contains("inlineSource")) c.inlineSource = j["inlineSource"].get<std::string>();
        if (j.contains("enabled")) c.enabled = j["enabled"].get<bool>();
    } else if (componentName == "Animator") {
        auto& c = world.GetOrAddComponent<AnimatorComponent>(entity);
        if (j.contains("assetPath")) c.assetPath = j["assetPath"].get<std::string>();
        if (j.contains("skeletonIndex")) c.skeletonIndex = j["skeletonIndex"].get<int>();
        if (j.contains("currentClip")) c.currentClip = j["currentClip"].get<std::string>();
        if (j.contains("playbackSpeed")) c.playbackSpeed = j["playbackSpeed"].get<float>();
        if (j.contains("playing")) c.playing = j["playing"].get<bool>();
        if (j.contains("loop")) c.loop = j["loop"].get<bool>();
        if (j.contains("upperBodyClip")) c.upperBodyClip = j["upperBodyClip"].get<std::string>();
        if (j.contains("upperBodyWeight")) c.upperBodyWeight = j["upperBodyWeight"].get<float>();
        if (j.contains("upperBodyRootBone")) c.upperBodyRootBone = j["upperBodyRootBone"].get<std::string>();
        if (j.contains("upperBodyLoop")) c.upperBodyLoop = j["upperBodyLoop"].get<bool>();
        if (j.contains("morphWeights") && j["morphWeights"].is_array()) {
            c.morphWeights = j["morphWeights"].get<std::vector<float>>();
        }
        if (j.contains("lookAtEnabled")) c.lookAtEnabled = j["lookAtEnabled"].get<bool>();
        if (j.contains("lookAtWorldTarget")) c.lookAtWorldTarget = JsonToVec3(j["lookAtWorldTarget"], c.lookAtWorldTarget);
        if (j.contains("lookAtBoneName")) c.lookAtBoneName = j["lookAtBoneName"].get<std::string>();
        if (j.contains("lookAtWeight")) c.lookAtWeight = SafeFloat(j["lookAtWeight"].get<float>(), c.lookAtWeight);
        if (j.contains("lookAtMaxAngleDeg")) c.lookAtMaxAngleDeg = SafeFloat(j["lookAtMaxAngleDeg"].get<float>(), c.lookAtMaxAngleDeg);
        if (j.contains("extractRootMotion") && j["extractRootMotion"].is_boolean()) c.extractRootMotion = j["extractRootMotion"].get<bool>();
        if (j.contains("rootMotionBoneName") && j["rootMotionBoneName"].is_string()) c.rootMotionBoneName = j["rootMotionBoneName"].get<std::string>();
        if (j.contains("enableFootIk") && j["enableFootIk"].is_boolean()) c.enableFootIk = j["enableFootIk"].get<bool>();
        if (j.contains("leftFootBone") && j["leftFootBone"].is_string()) c.leftFootBone = j["leftFootBone"].get<std::string>();
        if (j.contains("rightFootBone") && j["rightFootBone"].is_string()) c.rightFootBone = j["rightFootBone"].get<std::string>();
    } else if (componentName == "BoneAttachment") {
        auto& c = world.GetOrAddComponent<BoneAttachmentComponent>(entity);
        if (j.contains("targetUuid") && j["targetUuid"].is_string()) {
            const std::string us = j["targetUuid"].get<std::string>();
            if (us.empty()) {
                c.targetUuid = Uuid{};
                c.targetEntity = Entity::Null();
            } else {
                c.targetUuid = Uuid::FromHexString(us);
                c.targetEntity = c.targetUuid.IsValid() ? world.FindEntityByUuid(c.targetUuid) : Entity::Null();
            }
        }
        if (j.contains("boneName")) c.boneName = j["boneName"].get<std::string>();
        if (j.contains("localPosition")) c.localPosition = JsonToVec3(j["localPosition"], c.localPosition);
        if (j.contains("localEulerDeg")) c.localEulerDeg = JsonToVec3(j["localEulerDeg"], c.localEulerDeg);
        if (j.contains("localScale")) c.localScale = JsonToVec3(j["localScale"], c.localScale);
    } else if (componentName == "SkeletonLink") {
        auto& c = world.GetOrAddComponent<SkeletonLinkComponent>(entity);
        if (j.contains("animatorUuid") && j["animatorUuid"].is_string()) {
            const std::string us = j["animatorUuid"].get<std::string>();
            if (us.empty()) {
                c.animatorUuid = Uuid{};
                c.animatorEntity = Entity::Null();
            } else {
                c.animatorUuid = Uuid::FromHexString(us);
                c.animatorEntity = c.animatorUuid.IsValid() ? world.FindEntityByUuid(c.animatorUuid) : Entity::Null();
            }
        }
    } else if (componentName == "LodGroup") {
        auto& c = world.GetOrAddComponent<LodGroupComponent>(entity);
        if (j.contains("cullDistance")) c.cullDistance = j["cullDistance"].get<float>();
        if (j.contains("levels") && j["levels"].is_array()) {
            c.levels.clear();
            for (const auto& lv : j["levels"]) {
                LodGroupComponent::LodLevel item;
                item.meshPath = lv.value("meshPath", "");
                item.maxDistance = lv.value("maxDistance", 50.0f);
                c.levels.push_back(std::move(item));
            }
        }
    } else if (componentName == "CharacterController") {
        auto& c = world.GetOrAddComponent<CharacterControllerComponent>(entity);
        if (j.contains("radius")) c.radius = j["radius"].get<float>();
        if (j.contains("standingHeight")) c.standingHeight = j["standingHeight"].get<float>();
        if (j.contains("crouchHeight")) c.crouchHeight = j["crouchHeight"].get<float>();
        if (j.contains("proneHeight")) c.proneHeight = j["proneHeight"].get<float>();
        if (j.contains("maxSlopeAngleDeg")) c.maxSlopeAngleDeg = j["maxSlopeAngleDeg"].get<float>();
        if (j.contains("maxStepHeight")) c.maxStepHeight = j["maxStepHeight"].get<float>();
        if (j.contains("mass")) c.mass = j["mass"].get<float>();
        if (j.contains("gravityScale")) c.gravityScale = j["gravityScale"].get<float>();
        if (j.contains("jumpSpeed")) c.jumpSpeed = j["jumpSpeed"].get<float>();
        if (j.contains("collisionLayer")) c.collisionLayer = j["collisionLayer"].get<std::uint16_t>();
        if (j.contains("collisionMask")) c.collisionMask = j["collisionMask"].get<std::uint16_t>();
        if (j.contains("stance")) c.stance = static_cast<CharacterStance>(j["stance"].get<int>());
        if (j.contains("swimHeight")) c.swimHeight = j["swimHeight"].get<float>();
        if (j.contains("movementMode")) c.movementMode = static_cast<CharacterMovementMode>(j["movementMode"].get<int>());
        if (j.contains("climbSpeed")) c.climbSpeed = j["climbSpeed"].get<float>();
        if (j.contains("glideGravityScale")) c.glideGravityScale = j["glideGravityScale"].get<float>();
        if (j.contains("glideMaxFallSpeed")) c.glideMaxFallSpeed = j["glideMaxFallSpeed"].get<float>();
        if (j.contains("swimSpeed")) c.swimSpeed = j["swimSpeed"].get<float>();
        if (j.contains("flySpeed")) c.flySpeed = j["flySpeed"].get<float>();
        if (j.contains("sneakEdgeClamp")) c.sneakEdgeClamp = j["sneakEdgeClamp"].get<bool>();
    } else if (componentName == "Vehicle") {
        auto& c = world.GetOrAddComponent<VehicleComponent>(entity);
        if (j.contains("chassisHalfExtents")) c.chassisHalfExtents = JsonToVec3(j["chassisHalfExtents"], c.chassisHalfExtents);
        if (j.contains("chassisMass")) c.chassisMass = j["chassisMass"].get<float>();
        if (j.contains("centerOfMassDrop")) c.centerOfMassDrop = j["centerOfMassDrop"].get<float>();
        if (j.contains("maxEngineTorque")) c.maxEngineTorque = j["maxEngineTorque"].get<float>();
        if (j.contains("maxRpm")) c.maxRpm = j["maxRpm"].get<float>();
        if (j.contains("maxSteerAngleDeg")) c.maxSteerAngleDeg = j["maxSteerAngleDeg"].get<float>();
        if (j.contains("collisionLayer")) c.collisionLayer = j["collisionLayer"].get<std::uint16_t>();
        if (j.contains("collisionMask")) c.collisionMask = j["collisionMask"].get<std::uint16_t>();
        if (j.contains("wheels") && j["wheels"].is_array()) {
            const std::size_t n = std::min<std::size_t>(4u, j["wheels"].size());
            for (std::size_t i = 0; i < n; ++i) {
                const auto& wj = j["wheels"][i];
                auto& dst = c.wheels[i];
                if (wj.contains("position")) dst.position = JsonToVec3(wj["position"], dst.position);
                if (wj.contains("radius")) dst.radius = wj["radius"].get<float>();
                if (wj.contains("width")) dst.width = wj["width"].get<float>();
                if (wj.contains("suspensionMinLength")) dst.suspensionMinLength = wj["suspensionMinLength"].get<float>();
                if (wj.contains("suspensionMaxLength")) dst.suspensionMaxLength = wj["suspensionMaxLength"].get<float>();
                if (wj.contains("suspensionFrequency")) dst.suspensionFrequency = wj["suspensionFrequency"].get<float>();
                if (wj.contains("suspensionDamping")) dst.suspensionDamping = wj["suspensionDamping"].get<float>();
                if (wj.contains("steerable")) dst.steerable = wj["steerable"].get<bool>();
                if (wj.contains("driven")) dst.driven = wj["driven"].get<bool>();
                if (wj.contains("hasHandbrake")) dst.hasHandbrake = wj["hasHandbrake"].get<bool>();
            }
        }
    } else if (componentName == "Terrain") {
        auto& c = world.GetOrAddComponent<TerrainComponent>(entity);
        if (j.contains("heightmapPath")) c.heightmapPath = j["heightmapPath"].get<std::string>();
        if (j.contains("splatmapPath")) c.splatmapPath = j["splatmapPath"].get<std::string>();
        if (j.contains("layerAlbedoPaths") && j["layerAlbedoPaths"].is_array()) {
            const std::size_t n = std::min<std::size_t>(4u, j["layerAlbedoPaths"].size());
            for (std::size_t i = 0; i < n; ++i) c.layerAlbedoPaths[i] = j["layerAlbedoPaths"][i].get<std::string>();
        }
        if (j.contains("layerNormalPaths") && j["layerNormalPaths"].is_array()) {
            const std::size_t n = std::min<std::size_t>(4u, j["layerNormalPaths"].size());
            for (std::size_t i = 0; i < n; ++i) c.layerNormalPaths[i] = j["layerNormalPaths"][i].get<std::string>();
        }
        if (j.contains("layerUvScales")) c.layerUvScales = JsonToVec4(j["layerUvScales"], c.layerUvScales);
        if (j.contains("layerRoughness")) c.layerRoughness = JsonToVec4(j["layerRoughness"], c.layerRoughness);
        if (j.contains("sizeX")) c.sizeX = j["sizeX"].get<float>();
        if (j.contains("sizeZ")) c.sizeZ = j["sizeZ"].get<float>();
        if (j.contains("maxHeight")) c.maxHeight = j["maxHeight"].get<float>();
        if (j.contains("sampleCount")) c.sampleCount = j["sampleCount"].get<std::uint32_t>();
        if (j.contains("castShadows")) c.castShadows = j["castShadows"].get<bool>();
        if (j.contains("receiveShadows")) c.receiveShadows = j["receiveShadows"].get<bool>();
        if (j.contains("isTiled")) c.isTiled = j["isTiled"].get<bool>();
        if (j.contains("tileX")) c.tileX = j["tileX"].get<int>();
        if (j.contains("tileZ")) c.tileZ = j["tileZ"].get<int>();
        if (j.contains("maxLodLevels")) c.maxLodLevels = std::clamp(j["maxLodLevels"].get<int>(), 1, 4);
        if (j.contains("skirtDepth")) c.skirtDepth = j["skirtDepth"].get<float>();
        if (j.contains("lodDistances") && j["lodDistances"].is_array()) {
            const std::size_t n = std::min<std::size_t>(4u, j["lodDistances"].size());
            for (std::size_t i = 0; i < n; ++i) c.lodDistances[i] = j["lodDistances"][i].get<float>();
        }
        if (j.contains("heights") && j["heights"].is_array()) c.heights = j["heights"].get<std::vector<float>>();
        c.dirty = true;
    } else if (componentName == "ParticleEmitter") {
        auto& c = world.GetOrAddComponent<ParticleEmitterComponent>(entity);
        if (j.contains("texturePath")) c.texturePath = j["texturePath"].get<std::string>();
        if (j.contains("atlasCols")) c.atlasCols = j["atlasCols"].get<int>();
        if (j.contains("atlasRows")) c.atlasRows = j["atlasRows"].get<int>();
        if (j.contains("playing")) c.playing = j["playing"].get<bool>();
        if (j.contains("loop")) c.loop = j["loop"].get<bool>();
        if (j.contains("additive")) c.additive = j["additive"].get<bool>();
        if (j.contains("spawnRate")) c.spawnRate = j["spawnRate"].get<float>();
        if (j.contains("maxParticles")) c.maxParticles = j["maxParticles"].get<std::uint32_t>();
        if (j.contains("minLifetime")) c.minLifetime = j["minLifetime"].get<float>();
        if (j.contains("maxLifetime")) c.maxLifetime = j["maxLifetime"].get<float>();
        if (j.contains("spawnBoxExtents")) c.spawnBoxExtents = JsonToVec3(j["spawnBoxExtents"], c.spawnBoxExtents);
        if (j.contains("initialVelocity")) c.initialVelocity = JsonToVec3(j["initialVelocity"], c.initialVelocity);
        if (j.contains("velocitySpread")) c.velocitySpread = JsonToVec3(j["velocitySpread"], c.velocitySpread);
        if (j.contains("acceleration")) c.acceleration = JsonToVec3(j["acceleration"], c.acceleration);
        if (j.contains("drag")) c.drag = j["drag"].get<float>();
        if (j.contains("startSize")) c.startSize = j["startSize"].get<float>();
        if (j.contains("endSize")) c.endSize = j["endSize"].get<float>();
        if (j.contains("startColor")) c.startColor = JsonToVec4(j["startColor"], c.startColor);
        if (j.contains("endColor")) c.endColor = JsonToVec4(j["endColor"], c.endColor);
    } else if (componentName == "InstancedMesh") {
        auto& c = world.GetOrAddComponent<InstancedMeshComponent>(entity);
        if (j.contains("meshPath")) c.meshPath = j["meshPath"].get<std::string>();
        if (j.contains("primitive")) c.primitive = static_cast<PrimitiveMeshType>(j["primitive"].get<int>());
        if (j.contains("material")) DeserializeMaterial(j["material"], c.material);
        if (j.contains("castShadows")) c.castShadows = j["castShadows"].get<bool>();
        if (j.contains("receiveShadows")) c.receiveShadows = j["receiveShadows"].get<bool>();
        if (j.contains("visible")) c.visible = j["visible"].get<bool>();
        if (j.contains("transforms") && j["transforms"].is_array()) {
            c.transforms.clear();
            for (const auto& tj : j["transforms"]) {
                if (tj.is_array() && tj.size() >= 16) {
                    Mat4 m(1.0f);
                    for (int col = 0; col < 4; ++col) {
                        for (int r = 0; r < 4; ++r) m[col][r] = tj[static_cast<std::size_t>(col * 4 + r)].get<float>();
                    }
                    c.transforms.push_back(m);
                }
            }
        }
        if (j.contains("colors") && j["colors"].is_array()) {
            c.colors.clear();
            for (const auto& cj : j["colors"]) c.colors.push_back(JsonToVec4(cj, Vec4(1.0f)));
        }
        c.dirty = true;
    } else if (componentName == "TrailRenderer") {
        auto& c = world.GetOrAddComponent<TrailRendererComponent>(entity);
        if (j.contains("width")) c.width = j["width"].get<float>();
        if (j.contains("lifetime")) c.lifetime = j["lifetime"].get<float>();
        if (j.contains("minVertexDistance")) c.minVertexDistance = j["minVertexDistance"].get<float>();
        if (j.contains("texturePath")) c.texturePath = j["texturePath"].get<std::string>();
        if (j.contains("additive")) c.additive = j["additive"].get<bool>();
        if (j.contains("emitting")) c.emitting = j["emitting"].get<bool>();
        if (j.contains("startColor")) c.startColor = JsonToVec4(j["startColor"], c.startColor);
        if (j.contains("endColor")) c.endColor = JsonToVec4(j["endColor"], c.endColor);
    } else if (componentName == "CameraRig") {
        auto& c = world.GetOrAddComponent<CameraRigComponent>(entity);
        if (j.contains("mode")) c.mode = static_cast<CameraRigMode>(j["mode"].get<int>());
        if (j.contains("targetUuid") && j["targetUuid"].is_string()) {
            const std::string us = j["targetUuid"].get<std::string>();
            if (us.empty()) {
                c.targetUuid = Uuid{};
                c.targetEntity = Entity::Null();
            } else {
                c.targetUuid = Uuid::FromHexString(us);
                c.targetEntity = c.targetUuid.IsValid() ? world.FindEntityByUuid(c.targetUuid) : Entity::Null();
            }
        }
        if (j.contains("pivotOffset")) c.pivotOffset = JsonToVec3(j["pivotOffset"], c.pivotOffset);
        if (j.contains("armLength")) c.armLength = j["armLength"].get<float>();
        if (j.contains("minArmLength")) c.minArmLength = j["minArmLength"].get<float>();
        if (j.contains("maxArmLength")) c.maxArmLength = j["maxArmLength"].get<float>();
        if (j.contains("yawDeg")) c.yawDeg = j["yawDeg"].get<float>();
        if (j.contains("pitchDeg")) c.pitchDeg = j["pitchDeg"].get<float>();
        if (j.contains("followSmoothness")) c.followSmoothness = j["followSmoothness"].get<float>();
        if (j.contains("collisionProbeRadius")) c.collisionProbeRadius = j["collisionProbeRadius"].get<float>();
        if (j.contains("baseFov")) c.baseFov = j["baseFov"].get<float>();
        if (j.contains("targetFov")) c.targetFov = j["targetFov"].get<float>();
    } else if (componentName == "NavAgent") {
        auto& c = world.GetOrAddComponent<NavAgentComponent>(entity);
        if (j.contains("moveSpeed")) c.moveSpeed = j["moveSpeed"].get<float>();
        if (j.contains("stoppingDistance")) c.stoppingDistance = j["stoppingDistance"].get<float>();
        if (j.contains("autoMove")) c.autoMove = j["autoMove"].get<bool>();
    } else if (componentName == "AiPerception") {
        auto& c = world.GetOrAddComponent<AiPerceptionComponent>(entity);
        if (j.contains("sightRange")) c.sightRange = j["sightRange"].get<float>();
        if (j.contains("sightFovDeg")) c.sightFovDeg = j["sightFovDeg"].get<float>();
        if (j.contains("hearingRange")) c.hearingRange = j["hearingRange"].get<float>();
        if (j.contains("leashDistance")) c.leashDistance = j["leashDistance"].get<float>();
        if (j.contains("homePosition")) c.homePosition = JsonToVec3(j["homePosition"], c.homePosition);
        if (j.contains("hasHome")) c.hasHome = j["hasHome"].get<bool>();
        if (j.contains("targetTag")) c.targetTag = j["targetTag"].get<std::string>();
        if (j.contains("activeScheduleRole")) c.activeScheduleRole = j["activeScheduleRole"].get<std::string>();
    } else if (componentName == "AttributeSet") {
        auto& c = world.GetOrAddComponent<AttributeSetComponent>(entity);
        if (j.contains("baseValues") && j["baseValues"].is_object()) {
            c.baseValues = j["baseValues"].get<std::unordered_map<std::string, float>>();
        }
        if (j.contains("shieldAmount")) c.shieldAmount = j["shieldAmount"].get<float>();
        if (j.contains("invulnerableTimer")) c.invulnerableTimer = j["invulnerableTimer"].get<float>();
    } else if (componentName == "StatusEffect") {
        auto& c = world.GetOrAddComponent<StatusEffectComponent>(entity);
        if (j.contains("effects") && j["effects"].is_array()) {
            c.effects.clear();
            for (const auto& ej : j["effects"]) {
                StatusEffectInstance ef;
                ef.id = ej.value("id", "");
                ef.tag = ej.value("tag", "");
                ef.duration = ej.value("duration", 5.0f);
                ef.remaining = ej.value("remaining", ef.duration);
                ef.stacks = ej.value("stacks", 1);
                ef.gaugeUnits = ej.value("gaugeUnits", 1.0f);
                c.effects.push_back(std::move(ef));
            }
        }
    } else if (componentName == "Inventory") {
        auto& c = world.GetOrAddComponent<InventoryComponent>(entity);
        if (j.contains("selectedSlot")) c.selectedSlot = j["selectedSlot"].get<int>();
        if (j.contains("slots") && j["slots"].is_array()) {
            c.slots.clear();
            for (const auto& sj : j["slots"]) {
                ItemStack s;
                s.itemId = sj.value("itemId", "");
                s.count = sj.value("count", 0);
                s.durability = sj.value("durability", 0);
                s.metadataJson = sj.value("metadataJson", "");
                c.slots.push_back(std::move(s));
            }
        }
    } else {
        return Result::Fail("未知组件名称: " + componentName);
    }

    return Result::Ok();
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("反序列化组件 ") + componentName + " 失败: " + ex.what());
    }
}

Result SceneSerializer::ApplyComponentJson(World& world, Entity entity, const std::string& componentName, const Json& j) {
    Result r = ApplyComponentJsonNoBump(world, entity, componentName, j);
    if (r.ok) {
        world.BumpVersion();
    }
    return r;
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

    struct ComponentCheckEntry {
        const char* name;
        bool (*hasFn)(const World&, Entity);
    };
    static const ComponentCheckEntry kChecks[] = {
        {"Tag",                 [](const World& w, Entity e) { return w.HasComponent<TagComponent>(e); }},
        {"Transform",           [](const World& w, Entity e) { return w.HasComponent<TransformComponent>(e); }},
        {"Camera",              [](const World& w, Entity e) { return w.HasComponent<CameraComponent>(e); }},
        {"MeshRenderer",        [](const World& w, Entity e) { return w.HasComponent<MeshRendererComponent>(e); }},
        {"Light",               [](const World& w, Entity e) { return w.HasComponent<LightComponent>(e); }},
        {"Environment",         [](const World& w, Entity e) { return w.HasComponent<EnvironmentComponent>(e); }},
        {"RigidBody",           [](const World& w, Entity e) { return w.HasComponent<RigidBodyComponent>(e); }},
        {"Collider",            [](const World& w, Entity e) { return w.HasComponent<ColliderComponent>(e); }},
        {"AudioSource",         [](const World& w, Entity e) { return w.HasComponent<AudioSourceComponent>(e); }},
        {"AudioListener",       [](const World& w, Entity e) { return w.HasComponent<AudioListenerComponent>(e); }},
        {"Script",              [](const World& w, Entity e) { return w.HasComponent<ScriptComponent>(e); }},
        {"Animator",            [](const World& w, Entity e) { return w.HasComponent<AnimatorComponent>(e); }},
        {"BoneAttachment",      [](const World& w, Entity e) { return w.HasComponent<BoneAttachmentComponent>(e); }},
        {"SkeletonLink",        [](const World& w, Entity e) { return w.HasComponent<SkeletonLinkComponent>(e); }},
        {"LodGroup",            [](const World& w, Entity e) { return w.HasComponent<LodGroupComponent>(e); }},
        {"CharacterController", [](const World& w, Entity e) { return w.HasComponent<CharacterControllerComponent>(e); }},
        {"Vehicle",             [](const World& w, Entity e) { return w.HasComponent<VehicleComponent>(e); }},
        {"Terrain",             [](const World& w, Entity e) { return w.HasComponent<TerrainComponent>(e); }},
        {"ParticleEmitter",     [](const World& w, Entity e) { return w.HasComponent<ParticleEmitterComponent>(e); }},
        {"InstancedMesh",       [](const World& w, Entity e) { return w.HasComponent<InstancedMeshComponent>(e); }},
        {"TrailRenderer",       [](const World& w, Entity e) { return w.HasComponent<TrailRendererComponent>(e); }},
        {"CameraRig",           [](const World& w, Entity e) { return w.HasComponent<CameraRigComponent>(e); }},
        {"NavAgent",            [](const World& w, Entity e) { return w.HasComponent<NavAgentComponent>(e); }},
        {"AiPerception",        [](const World& w, Entity e) { return w.HasComponent<AiPerceptionComponent>(e); }},
        {"AttributeSet",        [](const World& w, Entity e) { return w.HasComponent<AttributeSetComponent>(e); }},
        {"StatusEffect",        [](const World& w, Entity e) { return w.HasComponent<StatusEffectComponent>(e); }},
        {"Inventory",           [](const World& w, Entity e) { return w.HasComponent<InventoryComponent>(e); }},
    };

    Json comps = Json::object();
    for (const auto& entry : kChecks) {
        if (!entry.hasFn(world, entity)) continue;
        Json val = SerializeComponentJson(world, entity, entry.name);
        if (!val.is_null()) {
            comps[entry.name] = std::move(val);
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
    const auto& alive = world.GetAliveEntities();
    for (Entity e : alive) {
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
    std::unordered_map<Uuid, Entity> uuidToEntity;
    uuidToEntity.reserve(json["entities"].size());
    std::vector<std::pair<Entity, Uuid>> pendingParents;
    pendingParents.reserve(json["entities"].size());

    // 第一遍：创建实体与全部组件（使用 NoBump 版本，加载完毕统一递增版本号）
    for (const auto& ej : json["entities"]) {
        const std::string name = ej.value("name", "Entity");
        const std::string uuidStr = ej.value("uuid", "");
        const Uuid forcedUuid = uuidStr.empty() ? Uuid::Generate() : Uuid::FromHexString(uuidStr);

        Entity e = world.CreateEntity(name, forcedUuid);
        uuidToEntity[forcedUuid] = e;

        if (ej.contains("components") && ej["components"].is_object()) {
            for (const auto& [compName, compVal] : ej["components"].items()) {
                ApplyComponentJsonNoBump(world, e, compName, compVal);
            }
        }

        const std::string parentUuidStr = ej.value("parentUuid", "");
        if (!parentUuidStr.empty()) {
            const Uuid pUuid = Uuid::FromHexString(parentUuidStr);
            if (pUuid.IsValid()) {
                pendingParents.emplace_back(e, pUuid);
            }
        }
    }

    // 第二遍：根据 Uuid 恢复父子层级关系与骨骼挂点/相机目标引用
    for (const auto& [child, parentUuid] : pendingParents) {
        auto it = uuidToEntity.find(parentUuid);
        if (it != uuidToEntity.end()) {
            world.SetParent(child, it->second);
        }
    }
    for (Entity e : world.View<BoneAttachmentComponent>()) {
        auto* ba = world.GetComponent<BoneAttachmentComponent>(e);
        if (ba && ba->targetUuid.IsValid()) {
            auto it = uuidToEntity.find(ba->targetUuid);
            if (it != uuidToEntity.end()) ba->targetEntity = it->second;
        }
    }
    for (Entity e : world.View<SkeletonLinkComponent>()) {
        auto* sl = world.GetComponent<SkeletonLinkComponent>(e);
        if (sl && sl->animatorUuid.IsValid()) {
            auto it = uuidToEntity.find(sl->animatorUuid);
            if (it != uuidToEntity.end()) sl->animatorEntity = it->second;
        }
    }
    for (Entity e : world.View<CameraRigComponent>()) {
        auto* rig = world.GetComponent<CameraRigComponent>(e);
        if (rig && rig->targetUuid.IsValid()) {
            auto it = uuidToEntity.find(rig->targetUuid);
            if (it != uuidToEntity.end()) rig->targetEntity = it->second;
        }
    }

    TransformSystem::UpdateAll(world);
    world.BumpVersion();
    return Result::Ok();
}

Result SceneSerializer::SaveScene(const World& world, const std::string& path, bool prettyPrint) {
    const std::string resolved = FileSystem::ResolveWritePath(path);
    const std::string text = SerializeWorld(world).dump(prettyPrint ? 2 : -1);
    if (!FileSystem::WriteTextFile(resolved, text)) {
        return Result::Fail("写入场景文件失败: " + resolved);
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

    const auto* rootTag = world.GetComponent<TagComponent>(rootEntity);
    const std::string rootUuid = rootTag ? rootTag->uuid.ToHexString() : Uuid::Generate().ToHexString();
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

    const std::string resolved = FileSystem::ResolveWritePath(path);
    if (!FileSystem::WriteTextFile(resolved, doc.dump(2))) {
        return Result::Fail("写入预制体文件失败: " + resolved);
    }

    // 写回预制体后立即失效内存原型缓存（覆盖相对路径与绝对规范路径）
    {
        std::lock_guard<std::mutex> lock(PrefabCacheMutex());
        PrefabCacheMap().erase(resolved);
        const std::string assetResolved = FileSystem::ResolveAssetPath(path);
        PrefabCacheMap().erase(assetResolved);
    }
    return Result::Ok();
}

void SceneSerializer::ClearPrefabCache() {
    std::lock_guard<std::mutex> lock(PrefabCacheMutex());
    PrefabCacheMap().clear();
}

bool SceneSerializer::PrewarmPrefabCache(
    const std::string& prefabPath,
    std::size_t* outEstimatedBytes,
    std::uint32_t* outEntityCount
) {
    if (outEstimatedBytes) *outEstimatedBytes = 0;
    if (outEntityCount) *outEntityCount = 1u;
    const auto tmpl = GetOrBuildPrefabTemplate(prefabPath, outEstimatedBytes);
    if (!tmpl || tmpl->entities.empty()) return false;
    if (outEntityCount) *outEntityCount = static_cast<std::uint32_t>(tmpl->entities.size());
    return true;
}

Entity SceneSerializer::InstantiatePrefab(
    World& world,
    const std::string& path,
    std::optional<Vec3> positionOverride,
    std::optional<Quat> rotationOverride,
    const std::string& nameOverride,
    bool updateTransforms
) {
    std::shared_ptr<const PrefabTemplate> tmpl = GetOrBuildPrefabTemplate(path);
    if (!tmpl || tmpl->entities.empty()) return Entity::Null();

    // 使用 CopyEntityFrom 零 JSON 克隆实体节点并生成全新不重复 UUID
    std::vector<Entity> created(tmpl->entities.size(), Entity::Null());
    for (std::size_t i = 0; i < tmpl->entities.size(); ++i) {
        const Entity src = tmpl->entities[i];
        const auto* srcTag = tmpl->protoWorld.GetComponent<TagComponent>(src);
        const std::string name = (static_cast<int>(i) == tmpl->rootIndex && !nameOverride.empty())
            ? nameOverride
            : (srcTag ? srcTag->name : "PrefabEntity");
        Entity dst = world.CreateEntity(name);
        world.CopyEntityFrom(tmpl->protoWorld, src, dst, false);
        if (static_cast<int>(i) == tmpl->rootIndex && !nameOverride.empty()) {
            if (auto* dstTag = world.GetComponent<TagComponent>(dst)) {
                dstTag->name = nameOverride;
            }
        }
        created[i] = dst;
    }

    // 重建父子层级与预制体内部实体指针重映射
    for (std::size_t i = 0; i < created.size(); ++i) {
        const int pIdx = tmpl->parentIndices[i];
        if (pIdx >= 0 && static_cast<std::size_t>(pIdx) < created.size()) {
            world.SetParent(created[i], created[static_cast<std::size_t>(pIdx)]);
        }
        const int baIdx = tmpl->boneAttachTargetIndices[i];
        if (baIdx >= 0 && static_cast<std::size_t>(baIdx) < created.size()) {
            if (auto* ba = world.GetComponent<BoneAttachmentComponent>(created[i])) {
                ba->targetEntity = created[static_cast<std::size_t>(baIdx)];
                if (const auto* tTag = world.GetComponent<TagComponent>(ba->targetEntity)) {
                    ba->targetUuid = tTag->uuid;
                }
            }
        }
        const int rigIdx = tmpl->camRigTargetIndices[i];
        if (rigIdx >= 0 && static_cast<std::size_t>(rigIdx) < created.size()) {
            if (auto* rig = world.GetComponent<CameraRigComponent>(created[i])) {
                rig->targetEntity = created[static_cast<std::size_t>(rigIdx)];
                if (const auto* tTag = world.GetComponent<TagComponent>(rig->targetEntity)) {
                    rig->targetUuid = tTag->uuid;
                }
            }
        }
        const int slIdx = tmpl->skeletonLinkTargetIndices[i];
        if (slIdx >= 0 && static_cast<std::size_t>(slIdx) < created.size()) {
            if (auto* sl = world.GetComponent<SkeletonLinkComponent>(created[i])) {
                sl->animatorEntity = created[static_cast<std::size_t>(slIdx)];
                if (const auto* tTag = world.GetComponent<TagComponent>(sl->animatorEntity)) {
                    sl->animatorUuid = tTag->uuid;
                }
            }
        }
    }

    const Entity newRoot = created[static_cast<std::size_t>(tmpl->rootIndex)];
    if (world.IsAlive(newRoot)) {
        auto* tf = world.GetComponent<TransformComponent>(newRoot);
        if (positionOverride.has_value()) tf->position = *positionOverride;
        if (rotationOverride.has_value()) tf->rotation = *rotationOverride;
        tf->InvalidateLocalCache();
        if (updateTransforms) {
            TransformSystem::UpdateSubtree(world, newRoot);
        }
    }

    return newRoot;
}

} // namespace vipterra
