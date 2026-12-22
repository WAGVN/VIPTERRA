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

Json Vec2ToJson(const Vec2& v) { return Json::array({v.x, v.y}); }
Json Vec3ToJson(const Vec3& v) { return Json::array({v.x, v.y, v.z}); }
Json Vec4ToJson(const Vec4& v) { return Json::array({v.x, v.y, v.z, v.w}); }
Json QuatToJson(const Quat& q) { return Json::array({q.w, q.x, q.y, q.z}); }

Vec2 JsonToVec2(const Json& j, const Vec2& def) {
    if (j.is_array() && j.size() >= 2) {
        return Vec2(j[0].get<float>(), j[1].get<float>());
    }
    return def;
}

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
        {"nearestFilter", m.nearestFilter},
        {"uvScale", Vec2ToJson(m.uvScale)},
        {"uvOffset", Vec2ToJson(m.uvOffset)},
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
    if (j.contains("nearestFilter")) m.nearestFilter = j["nearestFilter"].get<bool>();
    if (j.contains("uvScale")) m.uvScale = JsonToVec2(j["uvScale"], m.uvScale);
    if (j.contains("uvOffset")) m.uvOffset = JsonToVec2(j["uvOffset"], m.uvOffset);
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
                {"rolloff", static_cast<int>(c->rolloff)}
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
                {"morphWeights", c->morphWeights}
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
                {"stance", static_cast<int>(c->stance)}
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
            Json out = {
                {"heightmapPath", c->heightmapPath},
                {"splatmapPath", c->splatmapPath},
                {"layerAlbedoPaths", std::move(lPaths)},
                {"layerUvScales", Vec4ToJson(c->layerUvScales)},
                {"layerRoughness", Vec4ToJson(c->layerRoughness)},
                {"sizeX", c->sizeX},
                {"sizeZ", c->sizeZ},
                {"maxHeight", c->maxHeight},
                {"sampleCount", c->sampleCount},
                {"castShadows", c->castShadows},
                {"receiveShadows", c->receiveShadows}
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
    } else if (componentName == "BoneAttachment") {
        auto& c = world.GetOrAddComponent<BoneAttachmentComponent>(entity);
        if (j.contains("targetUuid")) {
            const std::string us = j["targetUuid"].get<std::string>();
            if (!us.empty()) c.targetUuid = Uuid::FromHexString(us);
        }
        if (j.contains("boneName")) c.boneName = j["boneName"].get<std::string>();
        if (j.contains("localPosition")) c.localPosition = JsonToVec3(j["localPosition"], c.localPosition);
        if (j.contains("localEulerDeg")) c.localEulerDeg = JsonToVec3(j["localEulerDeg"], c.localEulerDeg);
        if (j.contains("localScale")) c.localScale = JsonToVec3(j["localScale"], c.localScale);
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
        if (j.contains("layerUvScales")) c.layerUvScales = JsonToVec4(j["layerUvScales"], c.layerUvScales);
        if (j.contains("layerRoughness")) c.layerRoughness = JsonToVec4(j["layerRoughness"], c.layerRoughness);
        if (j.contains("sizeX")) c.sizeX = j["sizeX"].get<float>();
        if (j.contains("sizeZ")) c.sizeZ = j["sizeZ"].get<float>();
        if (j.contains("maxHeight")) c.maxHeight = j["maxHeight"].get<float>();
        if (j.contains("sampleCount")) c.sampleCount = j["sampleCount"].get<std::uint32_t>();
        if (j.contains("castShadows")) c.castShadows = j["castShadows"].get<bool>();
        if (j.contains("receiveShadows")) c.receiveShadows = j["receiveShadows"].get<bool>();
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
        "RigidBody", "Collider", "AudioSource", "AudioListener", "Script",
        "Animator", "BoneAttachment", "LodGroup", "CharacterController",
        "Vehicle", "Terrain", "ParticleEmitter"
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

    // 第二遍：根据 UUID 恢复父子层级关系与骨骼挂点目标引用
    for (const auto& [child, parentUuid] : pendingParents) {
        auto it = uuidToEntity.find(parentUuid);
        if (it != uuidToEntity.end()) {
            world.SetParent(child, it->second);
        }
    }
    for (Entity e : world.View<BoneAttachmentComponent>()) {
        auto* ba = world.GetComponent<BoneAttachmentComponent>(e);
        if (ba && ba->targetUuid.IsValid()) {
            auto it = uuidToEntity.find(ba->targetUuid.ToHexString());
            if (it != uuidToEntity.end()) ba->targetEntity = it->second;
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
