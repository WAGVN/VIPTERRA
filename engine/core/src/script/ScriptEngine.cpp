/**
 * @file ScriptEngine.cpp
 * @brief Lua 5.4.8 + sol2 完整游戏脚本 API 绑定与生命周期调度实现
 */

#include "vipterra/script/ScriptEngine.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/math/Noise.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/platform/Window.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/ui/UiCanvas.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <sol/sol.hpp>
#include <unordered_map>

namespace vipterra {

struct ScriptEngine::Impl {
    sol::state lua;

    struct ScriptInstance {
        sol::table self;
        bool created = false;
        bool started = false;
        std::string sourceKey;
    };
    std::unordered_map<std::uint64_t, ScriptInstance> instances;

    bool CallHook(ScriptInstance& inst, const char* hookName, ScriptEngine& owner, sol::object arg1 = sol::nil) {
        if (!inst.self.valid()) return false;
        sol::object fnObj = inst.self[hookName];
        if (!fnObj.is<sol::protected_function>()) return true;

        sol::protected_function fn = fnObj.as<sol::protected_function>();
        sol::protected_function_result res = arg1.valid() && arg1 != sol::nil
            ? fn(inst.self, arg1)
            : fn(inst.self);
        if (!res.valid()) {
            sol::error err = res;
            owner.m_lastError = err.what();
            ++owner.m_errorCount;
            VIPTERRA_LOG_ERROR("Lua", "回调 ", hookName, " 执行失败: ", owner.m_lastError);
            return false;
        }
        return true;
    }

    bool CallPhysicsHook(ScriptInstance& inst, const char* hookName, ScriptEngine& owner,
                         Entity other, const Vec3& point, const Vec3& normal) {
        if (!inst.self.valid()) return false;
        sol::object fnObj = inst.self[hookName];
        if (!fnObj.is<sol::protected_function>()) return true;
        sol::protected_function fn = fnObj.as<sol::protected_function>();
        sol::protected_function_result res = fn(inst.self, other, point, normal);
        if (!res.valid()) {
            sol::error err = res;
            owner.m_lastError = err.what();
            ++owner.m_errorCount;
            VIPTERRA_LOG_ERROR("Lua", "物理回调 ", hookName, " 执行失败: ", owner.m_lastError);
            return false;
        }
        return true;
    }
};

ScriptEngine::ScriptEngine() : m_impl(std::make_unique<Impl>()) {}
ScriptEngine::~ScriptEngine() { Shutdown(); }

bool ScriptEngine::Initialize(const ScriptContext& ctx) {
    m_ctx = ctx;
    if (m_initialized) return true;

    auto& lua = m_impl->lua;
    lua.open_libraries(
        sol::lib::base,
        sol::lib::math,
        sol::lib::table,
        sol::lib::string,
        sol::lib::os,
        sol::lib::utf8
    );

    // -------------------------------------------------------------------------
    // 1. Math 模块（Vec2 / Vec3 / Vec4 / Quat）
    // -------------------------------------------------------------------------
    lua.new_usertype<Vec2>("Vec2",
        sol::constructors<Vec2(), Vec2(float, float)>(),
        "x", &Vec2::x,
        "y", &Vec2::y,
        "length", [](const Vec2& v) { return glm::length(v); }
    );
    lua.new_usertype<Vec3>("Vec3",
        sol::constructors<Vec3(), Vec3(float, float, float)>(),
        "x", &Vec3::x,
        "y", &Vec3::y,
        "z", &Vec3::z,
        "length", [](const Vec3& v) { return glm::length(v); },
        "normalize", [](const Vec3& v) { return glm::length2(v) > 1e-8f ? glm::normalize(v) : Vec3(0.0f); },
        "dot", [](const Vec3& a, const Vec3& b) { return glm::dot(a, b); },
        "cross", [](const Vec3& a, const Vec3& b) { return glm::cross(a, b); },
        sol::meta_function::addition, [](const Vec3& a, const Vec3& b) { return a + b; },
        sol::meta_function::subtraction, [](const Vec3& a, const Vec3& b) { return a - b; },
        sol::meta_function::multiplication, sol::overload(
            [](const Vec3& a, float s) { return a * s; },
            [](float s, const Vec3& a) { return a * s; }
        )
    );
    lua.new_usertype<Vec4>("Vec4",
        sol::constructors<Vec4(), Vec4(float, float, float, float)>(),
        "x", &Vec4::x, "y", &Vec4::y, "z", &Vec4::z, "w", &Vec4::w
    );
    lua.new_usertype<Quat>("Quat",
        sol::constructors<Quat(), Quat(float, float, float, float)>(),
        "w", &Quat::w, "x", &Quat::x, "y", &Quat::y, "z", &Quat::z,
        "from_euler_deg", [](float x, float y, float z) { return glm::quat(glm::radians(Vec3(x, y, z))); }
    );

    auto mathMod = lua.create_named_table("Math");
    mathMod["vec2"] = [](float x, float y) { return Vec2(x, y); };
    mathMod["vec3"] = [](float x, float y, float z) { return Vec3(x, y, z); };
    mathMod["vec4"] = [](float x, float y, float z, float w) { return Vec4(x, y, z, w); };
    mathMod["quat_euler"] = [](float x, float y, float z) { return glm::quat(glm::radians(Vec3(x, y, z))); };
    mathMod["lerp"] = [](float a, float b, float t) { return a + (b - a) * t; };
    mathMod["clamp"] = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
    mathMod["distance"] = [](const Vec3& a, const Vec3& b) { return glm::distance(a, b); };

    // -------------------------------------------------------------------------
    // 2. 枚举与组件 usertype 绑定
    // -------------------------------------------------------------------------
    lua.new_enum("LightType", "Directional", LightType::Directional, "Point", LightType::Point, "Spot", LightType::Spot);
    lua.new_enum("MotionType", "Static", BodyMotionType::Static, "Dynamic", BodyMotionType::Dynamic, "Kinematic", BodyMotionType::Kinematic);
    lua.new_enum("ColliderShape", "Box", ColliderShapeType::Box, "Sphere", ColliderShapeType::Sphere,
                 "Capsule", ColliderShapeType::Capsule, "Cylinder", ColliderShapeType::Cylinder,
                 "Mesh", ColliderShapeType::Mesh, "HeightField", ColliderShapeType::HeightField);
    lua.new_enum("CharacterStance", "Standing", CharacterStance::Standing,
                 "Crouching", CharacterStance::Crouching, "Prone", CharacterStance::Prone);
    lua.new_enum("AudioBus", "Master", AudioBus::Master, "SFX", AudioBus::SFX,
                 "Music", AudioBus::Music, "Voice", AudioBus::Voice, "Ambient", AudioBus::Ambient);
    lua.new_enum("PrimitiveMesh", "None", PrimitiveMeshType::None, "Cube", PrimitiveMeshType::Cube,
                 "Sphere", PrimitiveMeshType::Sphere, "Plane", PrimitiveMeshType::Plane,
                 "Cylinder", PrimitiveMeshType::Cylinder, "Capsule", PrimitiveMeshType::Capsule);
    lua.new_enum("ProjectionType", "Perspective", ProjectionType::Perspective, "Orthographic", ProjectionType::Orthographic);
    lua.new_enum("TonemapMode", "ACES", TonemapMode::ACES, "Reinhard", TonemapMode::Reinhard, "Neutral", TonemapMode::Neutral);

    lua.new_usertype<PbrMaterialData>("Material",
        "name", &PbrMaterialData::name,
        "base_color", &PbrMaterialData::baseColorFactor,
        "metallic", &PbrMaterialData::metallicFactor,
        "roughness", &PbrMaterialData::roughnessFactor,
        "emissive", &PbrMaterialData::emissiveFactor,
        "normal_scale", &PbrMaterialData::normalScale,
        "occlusion_strength", &PbrMaterialData::occlusionStrength
    );
    lua.new_usertype<TagComponent>("TagComponent",
        "name", &TagComponent::name, "tag", &TagComponent::tag, "active", &TagComponent::active
    );
    lua.new_usertype<TransformComponent>("TransformComponent",
        "position", &TransformComponent::position,
        "rotation", &TransformComponent::rotation,
        "scale", &TransformComponent::scale,
        "get_euler_deg", &TransformComponent::GetEulerDegrees,
        "set_euler_deg", &TransformComponent::SetEulerDegrees,
        "get_world_position", &TransformComponent::GetWorldPosition,
        "get_forward", &TransformComponent::GetForward
    );
    lua.new_usertype<CameraComponent>("CameraComponent",
        "projection_type", &CameraComponent::projectionType,
        "fov", &CameraComponent::fovDegrees,
        "ortho_size", &CameraComponent::orthoSize,
        "near_plane", &CameraComponent::nearPlane,
        "far_plane", &CameraComponent::farPlane,
        "is_primary", &CameraComponent::isPrimary
    );
    lua.new_usertype<MeshRendererComponent>("MeshRendererComponent",
        "mesh_path", &MeshRendererComponent::meshPath,
        "primitive", &MeshRendererComponent::primitive,
        "visible", &MeshRendererComponent::visible,
        "cast_shadows", &MeshRendererComponent::castShadows,
        "material", &MeshRendererComponent::material
    );
    lua.new_usertype<LightComponent>("LightComponent",
        "type", &LightComponent::type,
        "color", &LightComponent::color,
        "intensity", &LightComponent::intensity,
        "range", &LightComponent::range,
        "cast_shadows", &LightComponent::castShadows
    );
    lua.new_usertype<EnvironmentComponent>("EnvironmentComponent",
        "hdri_path", &EnvironmentComponent::hdriPath,
        "intensity", &EnvironmentComponent::intensity,
        "draw_skybox", &EnvironmentComponent::drawSkybox
    );
    lua.new_usertype<RigidBodyComponent>("RigidBodyComponent",
        "motion_type", &RigidBodyComponent::motionType,
        "mass", &RigidBodyComponent::mass,
        "friction", &RigidBodyComponent::friction,
        "restitution", &RigidBodyComponent::restitution,
        "use_gravity", &RigidBodyComponent::useGravity
    );
    lua.new_usertype<ColliderComponent>("ColliderComponent",
        "shape_type", &ColliderComponent::shapeType,
        "box_half_extents", &ColliderComponent::boxHalfExtents,
        "sphere_radius", &ColliderComponent::sphereRadius,
        "is_trigger", &ColliderComponent::isTrigger
    );
    lua.new_usertype<AudioSourceComponent>("AudioSourceComponent",
        "clip_path", &AudioSourceComponent::clipPath,
        "volume", &AudioSourceComponent::volume,
        "pitch", &AudioSourceComponent::pitch,
        "loop", &AudioSourceComponent::loop,
        "spatial_3d", &AudioSourceComponent::spatial3D,
        "is_playing", &AudioSourceComponent::isPlaying,
        "play", [](AudioSourceComponent& s) { s.requestPlay = true; },
        "pause", [](AudioSourceComponent& s) { s.requestPause = true; },
        "stop", [](AudioSourceComponent& s) { s.requestStop = true; }
    );
    lua.new_usertype<AudioListenerComponent>("AudioListenerComponent",
        "is_primary", &AudioListenerComponent::isPrimary,
        "master_gain", &AudioListenerComponent::masterGain
    );
    lua.new_usertype<ScriptComponent>("ScriptComponent",
        "script_path", &ScriptComponent::scriptPath,
        "enabled", &ScriptComponent::enabled
    );

    // -------------------------------------------------------------------------
    // 3. Entity usertype（完整 12 类组件读写辅助）
    // -------------------------------------------------------------------------
    auto worldPtr = [this]() -> World* { return m_ctx.world; };
    lua.new_usertype<Entity>("Entity",
        "id", &Entity::Pack,
        "is_valid", [worldPtr](const Entity& e) { return worldPtr() && worldPtr()->IsAlive(e); },
        "get_name", [worldPtr](const Entity& e) -> std::string {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return "";
            if (auto* t = w->GetComponent<TagComponent>(e)) return t->name;
            return "";
        },
        "set_name", [worldPtr](const Entity& e, const std::string& name) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) w->GetOrAddComponent<TagComponent>(e).name = name;
        },
        "destroy", [this](const Entity& e) {
            if (m_ctx.world && m_ctx.world->IsAlive(e)) {
                NotifyEntityDestroyed(e);
                m_ctx.world->DestroyEntity(e, true);
            }
        },
        // Transform
        "get_transform", [worldPtr](const Entity& e) -> TransformComponent* { return worldPtr() ? worldPtr()->GetComponent<TransformComponent>(e) : nullptr; },
        // Tag
        "get_tag", [worldPtr](const Entity& e) -> TagComponent* { return worldPtr() ? worldPtr()->GetComponent<TagComponent>(e) : nullptr; },
        // Camera
        "add_camera", [worldPtr](const Entity& e) -> CameraComponent& { return worldPtr()->GetOrAddComponent<CameraComponent>(e); },
        "get_camera", [worldPtr](const Entity& e) -> CameraComponent* { return worldPtr()->GetComponent<CameraComponent>(e); },
        "has_camera", [worldPtr](const Entity& e) { return worldPtr()->HasComponent<CameraComponent>(e); },
        "remove_camera", [worldPtr](const Entity& e) { worldPtr()->RemoveComponent<CameraComponent>(e); },
        // MeshRenderer
        "add_mesh_renderer", [worldPtr](const Entity& e) -> MeshRendererComponent& { return worldPtr()->GetOrAddComponent<MeshRendererComponent>(e); },
        "get_mesh_renderer", [worldPtr](const Entity& e) -> MeshRendererComponent* { return worldPtr()->GetComponent<MeshRendererComponent>(e); },
        "has_mesh_renderer", [worldPtr](const Entity& e) { return worldPtr()->HasComponent<MeshRendererComponent>(e); },
        "remove_mesh_renderer", [worldPtr](const Entity& e) { worldPtr()->RemoveComponent<MeshRendererComponent>(e); },
        // Light
        "add_light", [worldPtr](const Entity& e) -> LightComponent& { return worldPtr()->GetOrAddComponent<LightComponent>(e); },
        "get_light", [worldPtr](const Entity& e) -> LightComponent* { return worldPtr()->GetComponent<LightComponent>(e); },
        "has_light", [worldPtr](const Entity& e) { return worldPtr()->HasComponent<LightComponent>(e); },
        "remove_light", [worldPtr](const Entity& e) { worldPtr()->RemoveComponent<LightComponent>(e); },
        // Environment
        "add_environment", [worldPtr](const Entity& e) -> EnvironmentComponent& { return worldPtr()->GetOrAddComponent<EnvironmentComponent>(e); },
        "get_environment", [worldPtr](const Entity& e) -> EnvironmentComponent* { return worldPtr()->GetComponent<EnvironmentComponent>(e); },
        // RigidBody
        "add_rigidbody", [worldPtr](const Entity& e) -> RigidBodyComponent& { return worldPtr()->GetOrAddComponent<RigidBodyComponent>(e); },
        "get_rigidbody", [worldPtr](const Entity& e) -> RigidBodyComponent* { return worldPtr()->GetComponent<RigidBodyComponent>(e); },
        "has_rigidbody", [worldPtr](const Entity& e) { return worldPtr()->HasComponent<RigidBodyComponent>(e); },
        "remove_rigidbody", [worldPtr](const Entity& e) { worldPtr()->RemoveComponent<RigidBodyComponent>(e); },
        // Collider
        "add_collider", [worldPtr](const Entity& e) -> ColliderComponent& { return worldPtr()->GetOrAddComponent<ColliderComponent>(e); },
        "get_collider", [worldPtr](const Entity& e) -> ColliderComponent* { return worldPtr()->GetComponent<ColliderComponent>(e); },
        "has_collider", [worldPtr](const Entity& e) { return worldPtr()->HasComponent<ColliderComponent>(e); },
        "remove_collider", [worldPtr](const Entity& e) { worldPtr()->RemoveComponent<ColliderComponent>(e); },
        // AudioSource / AudioListener
        "add_audio_source", [worldPtr](const Entity& e) -> AudioSourceComponent& { return worldPtr()->GetOrAddComponent<AudioSourceComponent>(e); },
        "get_audio_source", [worldPtr](const Entity& e) -> AudioSourceComponent* { return worldPtr()->GetComponent<AudioSourceComponent>(e); },
        "add_audio_listener", [worldPtr](const Entity& e) -> AudioListenerComponent& { return worldPtr()->GetOrAddComponent<AudioListenerComponent>(e); },
        // Script
        "add_script", [worldPtr](const Entity& e) -> ScriptComponent& { return worldPtr()->GetOrAddComponent<ScriptComponent>(e); },
        "get_script", [worldPtr](const Entity& e) -> ScriptComponent* { return worldPtr()->GetComponent<ScriptComponent>(e); },
        // Animator & BoneAttachment
        "play_anim", [worldPtr](const Entity& e, const std::string& clip, sol::optional<bool> loop, sol::optional<float> speed) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto& ac = w->GetOrAddComponent<AnimatorComponent>(e);
            ac.currentClip = clip;
            ac.currentTime = 0.0f;
            ac.playing = true;
            if (loop.has_value()) ac.loop = *loop;
            if (speed.has_value()) ac.playbackSpeed = *speed;
            return true;
        },
        "crossfade_anim", [worldPtr](const Entity& e, const std::string& clip, float dur, sol::optional<bool> loop) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto* ac = w->GetComponent<AnimatorComponent>(e);
            if (!ac) return false;
            ac->CrossFade(clip, dur, loop.value_or(true));
            return true;
        },
        "set_upper_body_anim", [worldPtr](const Entity& e, const std::string& clip, float weight, const std::string& rootBone) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto* ac = w->GetComponent<AnimatorComponent>(e);
            if (!ac) return false;
            ac->upperBodyClip = clip;
            ac->upperBodyWeight = weight;
            ac->upperBodyRootBone = rootBone;
            return true;
        },
        "set_morph_weight", [worldPtr](const Entity& e, std::size_t idx, float weight) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto* ac = w->GetComponent<AnimatorComponent>(e);
            if (!ac) return false;
            if (ac->morphWeights.size() <= idx) ac->morphWeights.resize(idx + 1, 0.0f);
            ac->morphWeights[idx] = weight;
            return true;
        },
        "attach_to_bone", [worldPtr](const Entity& e, Entity target, const std::string& boneName, const Vec3& localPos) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e) || !w->IsAlive(target)) return false;
            auto& ba = w->GetOrAddComponent<BoneAttachmentComponent>(e);
            ba.targetEntity = target;
            if (const auto* tt = w->GetComponent<TagComponent>(target)) ba.targetUuid = tt->uuid;
            ba.boneName = boneName;
            ba.localPosition = localPos;
            return true;
        },
        sol::meta_function::equal_to, [](const Entity& a, const Entity& b) { return a == b; }
    );

    // -------------------------------------------------------------------------
    // 4. World 模块（实体管理、层级、预制体、场景保存加载）
    // -------------------------------------------------------------------------
    auto worldMod = lua.create_named_table("World");
    worldMod["create_entity"] = [this](const std::string& name) {
        return m_ctx.world ? m_ctx.world->CreateEntity(name) : Entity::Null();
    };
    worldMod["destroy_entity"] = [this](Entity e) {
        if (m_ctx.world && m_ctx.world->IsAlive(e)) {
            NotifyEntityDestroyed(e);
            m_ctx.world->DestroyEntity(e, true);
        }
    };
    worldMod["find_entity"] = [this](const std::string& name) {
        return m_ctx.world ? m_ctx.world->FindEntityByName(name) : Entity::Null();
    };
    worldMod["is_alive"] = [this](Entity e) { return m_ctx.world && m_ctx.world->IsAlive(e); };
    worldMod["entity_count"] = [this]() { return m_ctx.world ? m_ctx.world->GetAliveEntities().size() : 0u; };
    worldMod["get_all_entities"] = [this]() {
        return m_ctx.world ? m_ctx.world->GetAliveEntities() : std::vector<Entity>{};
    };
    worldMod["set_parent"] = [this](Entity child, Entity parent) {
        return m_ctx.world && m_ctx.world->SetParent(child, parent);
    };
    worldMod["get_parent"] = [this](Entity e) {
        return m_ctx.world ? m_ctx.world->GetParent(e) : Entity::Null();
    };
    worldMod["get_children"] = [this](Entity e) {
        return m_ctx.world ? m_ctx.world->GetChildren(e) : std::vector<Entity>{};
    };
    worldMod["get_primary_camera"] = [this]() {
        return m_ctx.world ? m_ctx.world->GetPrimaryCamera() : Entity::Null();
    };
    worldMod["update_transforms"] = [this]() {
        if (m_ctx.world) TransformSystem::UpdateAll(*m_ctx.world);
    };
    worldMod["save_prefab"] = [this](Entity root, const std::string& path) {
        return m_ctx.world && SceneSerializer::SavePrefab(*m_ctx.world, root, path).ok;
    };
    worldMod["instantiate_prefab"] = sol::overload(
        [this](const std::string& path) {
            return m_ctx.world ? SceneSerializer::InstantiatePrefab(*m_ctx.world, path) : Entity::Null();
        },
        [this](const std::string& path, const Vec3& pos) {
            return m_ctx.world ? SceneSerializer::InstantiatePrefab(*m_ctx.world, path, pos) : Entity::Null();
        },
        [this](const std::string& path, const Vec3& pos, const std::string& nameOverride) {
            return m_ctx.world ? SceneSerializer::InstantiatePrefab(*m_ctx.world, path, pos, std::nullopt, nameOverride) : Entity::Null();
        }
    );
    worldMod["save_scene"] = [this](const std::string& path) {
        return m_ctx.world && SceneSerializer::SaveScene(*m_ctx.world, path).ok;
    };
    worldMod["load_scene"] = [this](const std::string& path) {
        if (!m_ctx.world) return false;
        ResetInstances();
        return SceneSerializer::LoadScene(*m_ctx.world, path).ok;
    };

    // -------------------------------------------------------------------------
    // 5. Physics 模块
    // -------------------------------------------------------------------------
    lua.new_usertype<RaycastHit>("RaycastHit",
        "hit", &RaycastHit::hit,
        "entity", &RaycastHit::entity,
        "point", &RaycastHit::point,
        "normal", &RaycastHit::normal,
        "distance", &RaycastHit::distance
    );
    auto physMod = lua.create_named_table("Physics");
    physMod["set_gravity"] = [this](const Vec3& g) { if (m_ctx.physics) m_ctx.physics->SetGravity(g); };
    physMod["get_gravity"] = [this]() { return m_ctx.physics ? m_ctx.physics->GetGravity() : Vec3(0, -9.81f, 0); };
    physMod["add_force"] = [this](Entity e, const Vec3& f) { return m_ctx.physics && m_ctx.physics->AddForce(e, f); };
    physMod["add_impulse"] = [this](Entity e, const Vec3& i) { return m_ctx.physics && m_ctx.physics->AddImpulse(e, i); };
    physMod["add_torque"] = [this](Entity e, const Vec3& t) { return m_ctx.physics && m_ctx.physics->AddTorque(e, t); };
    physMod["set_linear_velocity"] = [this](Entity e, const Vec3& v) { return m_ctx.physics && m_ctx.physics->SetLinearVelocity(e, v); };
    physMod["get_linear_velocity"] = [this](Entity e) { return m_ctx.physics ? m_ctx.physics->GetLinearVelocity(e) : Vec3(0.0f); };
    physMod["set_angular_velocity"] = [this](Entity e, const Vec3& v) { return m_ctx.physics && m_ctx.physics->SetAngularVelocity(e, v); };
    physMod["get_angular_velocity"] = [this](Entity e) { return m_ctx.physics ? m_ctx.physics->GetAngularVelocity(e) : Vec3(0.0f); };
    physMod["raycast"] = [this](const Vec3& origin, const Vec3& dir, float maxDist) {
        return m_ctx.physics ? m_ctx.physics->Raycast(origin, dir, maxDist) : RaycastHit{};
    };
    physMod["overlap_sphere"] = [this](const Vec3& center, float radius) {
        return m_ctx.physics ? m_ctx.physics->OverlapSphere(center, radius) : std::vector<Entity>{};
    };
    physMod["teleport_body"] = [this](Entity e, const Vec3& pos, const Quat& rot) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->TeleportBody(*m_ctx.world, e, pos, rot);
    };
    physMod["raycast_masked"] = [this](const Vec3& origin, const Vec3& dir, float maxDist, int mask) {
        return m_ctx.physics ? m_ctx.physics->Raycast(origin, dir, maxDist, true, static_cast<std::uint16_t>(mask)) : RaycastHit{};
    };
    physMod["sphere_cast"] = [this](const Vec3& origin, float radius, const Vec3& dir, float maxDist, sol::optional<int> mask) {
        return m_ctx.physics ? m_ctx.physics->SphereCast(origin, radius, dir, maxDist, static_cast<std::uint16_t>(mask.value_or(0xFFFF))) : RaycastHit{};
    };
    physMod["move_character"] = [this](Entity e, const Vec3& horizVel, sol::optional<bool> jump) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->MoveCharacter(*m_ctx.world, e, horizVel, jump.value_or(false));
    };
    physMod["set_character_stance"] = [this](Entity e, CharacterStance st) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->SetCharacterStance(*m_ctx.world, e, st);
    };
    physMod["is_character_grounded"] = [this](Entity e) {
        if (!m_ctx.world) return false;
        const auto* cc = m_ctx.world->GetComponent<CharacterControllerComponent>(e);
        return cc && cc->isGrounded;
    };
    physMod["control_vehicle"] = [this](Entity e, float throttle, float steer, float brake, float handbrake) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->SetVehicleControls(*m_ctx.world, e, throttle, steer, brake, handbrake);
    };
    physMod["get_vehicle_speed_kmh"] = [this](Entity e) {
        if (!m_ctx.world) return 0.0f;
        const auto* vc = m_ctx.world->GetComponent<VehicleComponent>(e);
        return vc ? vc->speedKmh : 0.0f;
    };

    // -------------------------------------------------------------------------
    // 6. Audio / Input / Renderer / Time / Log / Noise / Voxel / Terrain / Ballistics / Particles / UI / Net
    // -------------------------------------------------------------------------
    auto audioMod = lua.create_named_table("Audio");
    audioMod["play_oneshot"] = [this](const std::string& clip, float volume) {
        return m_ctx.audio && m_ctx.audio->PlayOneShot(clip, volume);
    };
    audioMod["play_oneshot_3d"] = [this](const std::string& clip, const Vec3& pos, float volume, float pitch, float minD, float maxD, AudioBus bus) {
        return m_ctx.audio && m_ctx.audio->PlayOneShot3D(clip, pos, volume, pitch, minD, maxD, bus);
    };
    audioMod["set_master_volume"] = [this](float v) { if (m_ctx.audio) m_ctx.audio->SetMasterVolume(v); };
    audioMod["get_master_volume"] = [this]() { return m_ctx.audio ? m_ctx.audio->GetMasterVolume() : 1.0f; };
    audioMod["set_bus_volume"] = [this](AudioBus b, float v) { if (m_ctx.audio) m_ctx.audio->SetBusVolume(b, v); };
    audioMod["get_bus_volume"] = [this](AudioBus b) { return m_ctx.audio ? m_ctx.audio->GetBusVolume(b) : 1.0f; };

    auto inputMod = lua.create_named_table("Input");
    inputMod["is_key_down"] = [this](int key) { return m_ctx.input && m_ctx.input->IsKeyDown(key); };
    inputMod["is_key_pressed"] = [this](int key) { return m_ctx.input && m_ctx.input->IsKeyPressed(key); };
    inputMod["is_mouse_down"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMouseDown(btn); };
    inputMod["is_mouse_pressed"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMousePressed(btn); };
    inputMod["is_mouse_released"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMouseReleased(btn); };
    inputMod["get_mouse_position"] = [this]() { return m_ctx.input ? m_ctx.input->GetMousePosition() : Vec2(0.0f); };
    inputMod["get_mouse_delta"] = [this]() { return m_ctx.input ? m_ctx.input->GetMouseDelta() : Vec2(0.0f); };
    inputMod["get_scroll_delta"] = [this]() { return m_ctx.input ? m_ctx.input->GetScrollDelta() : Vec2(0.0f); };
    inputMod["get_window_size"] = [this]() {
        if (m_ctx.window) return Vec2(static_cast<float>(m_ctx.window->GetWidth()), static_cast<float>(m_ctx.window->GetHeight()));
        if (m_ctx.renderer) return Vec2(static_cast<float>(m_ctx.renderer->GetStats().viewportWidth), static_cast<float>(m_ctx.renderer->GetStats().viewportHeight));
        return Vec2(1280.0f, 720.0f);
    };
    inputMod["set_cursor_locked"] = [this](bool locked) { if (m_ctx.window) m_ctx.window->SetCursorLocked(locked); };
    inputMod["is_cursor_locked"] = [this]() { return m_ctx.window && m_ctx.window->IsCursorLocked(); };

    auto keyMod = lua.create_named_table("Key");
    keyMod["Space"] = static_cast<int>(KeyCode::Space);
    keyMod["Num1"] = static_cast<int>(KeyCode::Num1);
    keyMod["Num2"] = static_cast<int>(KeyCode::Num2);
    keyMod["Num3"] = static_cast<int>(KeyCode::Num3);
    keyMod["Num4"] = static_cast<int>(KeyCode::Num4);
    keyMod["W"] = static_cast<int>(KeyCode::W);
    keyMod["A"] = static_cast<int>(KeyCode::A);
    keyMod["S"] = static_cast<int>(KeyCode::S);
    keyMod["D"] = static_cast<int>(KeyCode::D);
    keyMod["Q"] = static_cast<int>(KeyCode::Q);
    keyMod["E"] = static_cast<int>(KeyCode::E);
    keyMod["R"] = static_cast<int>(KeyCode::R);
    keyMod["F"] = static_cast<int>(KeyCode::F);
    keyMod["Tab"] = static_cast<int>(KeyCode::Tab);
    keyMod["Enter"] = static_cast<int>(KeyCode::Enter);
    keyMod["Left"] = static_cast<int>(KeyCode::Left);
    keyMod["Right"] = static_cast<int>(KeyCode::Right);
    keyMod["Up"] = static_cast<int>(KeyCode::Up);
    keyMod["Down"] = static_cast<int>(KeyCode::Down);
    keyMod["Escape"] = static_cast<int>(KeyCode::Escape);

    auto winMod = lua.create_named_table("Window");
    winMod["set_title"] = [this](const std::string& title) {
        if (m_ctx.window) m_ctx.window->SetTitle(title);
    };

    auto camMod = lua.create_named_table("Camera");
    camMod["screen_to_ray"] = [this](float screenX, float screenY) -> sol::table {
        sol::table tbl = m_impl->lua.create_table();
        if (!m_ctx.world) {
            tbl["origin"] = Vec3(0.0f);
            tbl["direction"] = Vec3(0.0f, 0.0f, -1.0f);
            return tbl;
        }
        const Entity camEnt = m_ctx.world->GetPrimaryCamera();
        const auto* cam = m_ctx.world->GetComponent<CameraComponent>(camEnt);
        if (!m_ctx.world->IsAlive(camEnt) || !cam) {
            tbl["origin"] = Vec3(0.0f);
            tbl["direction"] = Vec3(0.0f, 0.0f, -1.0f);
            return tbl;
        }

        float w = 1280.0f, h = 720.0f;
        if (m_ctx.window && m_ctx.window->GetWidth() > 0 && m_ctx.window->GetHeight() > 0) {
            w = static_cast<float>(m_ctx.window->GetWidth());
            h = static_cast<float>(m_ctx.window->GetHeight());
        } else if (m_ctx.renderer && m_ctx.renderer->GetStats().viewportWidth > 0) {
            w = static_cast<float>(m_ctx.renderer->GetStats().viewportWidth);
            h = static_cast<float>(m_ctx.renderer->GetStats().viewportHeight);
        }
        const float aspect = std::max(0.01f, w / std::max(1.0f, h));
        const float ndcX = (screenX / w) * 2.0f - 1.0f;
        const float ndcY = 1.0f - (screenY / h) * 2.0f;

        const Mat4 worldMat = TransformSystem::ComputeWorldMatrix(*m_ctx.world, camEnt);
        const Vec3 camPos(worldMat[3]);
        const Vec3 camRight = glm::normalize(Mat3(worldMat) * Vec3(1.0f, 0.0f, 0.0f));
        const Vec3 camUp    = glm::normalize(Mat3(worldMat) * Vec3(0.0f, 1.0f, 0.0f));
        const Vec3 camFwd   = glm::normalize(Mat3(worldMat) * Vec3(0.0f, 0.0f, -1.0f));

        if (cam->projectionType == ProjectionType::Orthographic) {
            const float halfH = cam->orthoSize * 0.5f;
            const float halfW = halfH * aspect;
            tbl["origin"] = camPos + camRight * (ndcX * halfW) + camUp * (ndcY * halfH);
            tbl["direction"] = camFwd;
        } else {
            const float tanHalfFov = std::tan(glm::radians(cam->fovDegrees) * 0.5f);
            tbl["origin"] = camPos;
            tbl["direction"] = glm::normalize(camFwd + camRight * (ndcX * tanHalfFov * aspect) + camUp * (ndcY * tanHalfFov));
        }
        return tbl;
    };

    auto rMod = lua.create_named_table("Renderer");
    rMod["set_exposure"] = [this](float v) { if (m_ctx.renderer) m_ctx.renderer->GetSettings().exposure = v; };
    rMod["set_tonemap_mode"] = [this](TonemapMode m) { if (m_ctx.renderer) m_ctx.renderer->GetSettings().tonemapMode = m; };
    rMod["set_ssao_enabled"] = [this](bool en) { if (m_ctx.renderer) m_ctx.renderer->GetSettings().enableSSAO = en; };
    rMod["set_shadows_enabled"] = [this](bool en) { if (m_ctx.renderer) m_ctx.renderer->GetSettings().enableShadows = en; };
    rMod["load_hdri"] = [this](const std::string& p) { return m_ctx.renderer && m_ctx.renderer->LoadHdriEnvironment(p); };
    rMod["import_gltf"] = [this](const std::string& path, const std::string& name) {
        return (m_ctx.assets && m_ctx.world) ? m_ctx.assets->ImportGltfIntoWorld(*m_ctx.world, path, name) : Entity::Null();
    };
    rMod["capture_screenshot"] = [this](const std::string& p) { return m_ctx.renderer && m_ctx.renderer->CaptureViewportToPng(p); };
    rMod["set_fog"] = [this](bool en, const Vec3& col, float density, float startDist, float heightFalloff) {
        if (!m_ctx.renderer) return;
        auto& s = m_ctx.renderer->GetSettings();
        s.enableFog = en; s.fogColor = col; s.fogDensity = density; s.fogStart = startDist; s.fogHeightFalloff = heightFalloff;
    };
    rMod["set_bloom"] = [this](bool en, float threshold, float intensity) {
        if (!m_ctx.renderer) return;
        auto& s = m_ctx.renderer->GetSettings();
        s.enableBloom = en; s.bloomThreshold = threshold; s.bloomIntensity = intensity;
    };
    rMod["set_vignette"] = [this](float intensity) {
        if (m_ctx.renderer) m_ctx.renderer->GetSettings().vignetteIntensity = intensity;
    };
    rMod["set_screen_tint"] = [this](const Vec3& rgb) {
        if (m_ctx.renderer) m_ctx.renderer->GetSettings().screenTint = rgb;
    };

    auto timeMod = lua.create_named_table("Time");
    timeMod["delta_time"] = [this]() { return m_ctx.clock ? m_ctx.clock->DeltaTime() : (1.0f / 60.0f); };
    timeMod["fixed_delta_time"] = [this]() { return m_ctx.physics ? m_ctx.physics->GetFixedTimeStep() : (1.0f / 60.0f); };
    timeMod["elapsed_time"] = [this]() { return m_ctx.clock ? m_ctx.clock->ElapsedTime() : 0.0; };
    timeMod["frame_count"] = [this]() { return m_ctx.clock ? m_ctx.clock->FrameCount() : 0u; };
    timeMod["set_time_scale"] = [this](float s) { if (m_ctx.clock) m_ctx.clock->SetTimeScale(s); };

    auto logMod = lua.create_named_table("Log");
    logMod["trace"] = [](const std::string& msg) { VIPTERRA_LOG_TRACE("Lua", msg); };
    logMod["info"]  = [](const std::string& msg) { VIPTERRA_LOG_INFO("Lua", msg); };
    logMod["warn"]  = [](const std::string& msg) { VIPTERRA_LOG_WARN("Lua", msg); };
    logMod["error"] = [](const std::string& msg) { VIPTERRA_LOG_ERROR("Lua", msg); };

    // Noise 模块
    auto noiseMod = lua.create_named_table("Noise");
    noiseMod["perlin2d"] = [](float x, float y, sol::optional<std::uint32_t> seed) { return Noise::Perlin2D(x, y, seed.value_or(0u)); };
    noiseMod["perlin3d"] = [](float x, float y, float z, sol::optional<std::uint32_t> seed) { return Noise::Perlin3D(x, y, z, seed.value_or(0u)); };
    noiseMod["simplex2d"] = [](float x, float y, sol::optional<std::uint32_t> seed) { return Noise::Simplex2D(x, y, seed.value_or(0u)); };
    noiseMod["simplex3d"] = [](float x, float y, float z, sol::optional<std::uint32_t> seed) { return Noise::Simplex3D(x, y, z, seed.value_or(0u)); };
    noiseMod["fbm2d"] = [](float x, float y, sol::optional<int> oct, sol::optional<float> lac, sol::optional<float> gain, sol::optional<std::uint32_t> seed) {
        return Noise::Fbm2D(x, y, oct.value_or(4), lac.value_or(2.0f), gain.value_or(0.5f), seed.value_or(0u));
    };
    noiseMod["fbm3d"] = [](float x, float y, float z, sol::optional<int> oct, sol::optional<float> lac, sol::optional<float> gain, sol::optional<std::uint32_t> seed) {
        return Noise::Fbm3D(x, y, z, oct.value_or(4), lac.value_or(2.0f), gain.value_or(0.5f), seed.value_or(0u));
    };
    noiseMod["ridged3d"] = [](float x, float y, float z, sol::optional<int> oct, sol::optional<float> lac, sol::optional<float> gain, sol::optional<std::uint32_t> seed) {
        return Noise::Ridged3D(x, y, z, oct.value_or(4), lac.value_or(2.0f), gain.value_or(0.5f), seed.value_or(0u));
    };
    noiseMod["cellular2d"] = [](float x, float y, sol::optional<std::uint32_t> seed) { return Noise::Cellular2D(x, y, seed.value_or(0u)); };

    // Voxel 模块
    auto voxMod = lua.create_named_table("Voxel");
    voxMod["build_default_atlas"] = [this]() {
        if (m_ctx.voxels && m_ctx.assets) m_ctx.voxels->BuildDefaultAtlas(*m_ctx.assets, m_ctx.renderer);
    };
    voxMod["configure_atlas"] = [this](const std::string& texKey, int cols, int rows) {
        if (m_ctx.voxels) m_ctx.voxels->ConfigureAtlas(texKey, cols, rows);
    };
    voxMod["set_block"] = [this](int x, int y, int z, int id) {
        return m_ctx.voxels && m_ctx.voxels->SetBlock(x, y, z, static_cast<BlockId>(id));
    };
    voxMod["get_block"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetBlock(x, y, z)) : 0;
    };
    voxMod["get_sun_light"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetSunLight(x, y, z)) : 15;
    };
    voxMod["get_block_light"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetBlockLight(x, y, z)) : 0;
    };
    voxMod["generate_chunk"] = [this](int cx, int cz, sol::optional<std::uint32_t> seed) {
        if (!m_ctx.voxels) return;
        m_ctx.voxels->GenerateChunkTerrain(cx, cz, seed.value_or(1337u));
        m_ctx.voxels->RecomputeAllLighting();
    };
    voxMod["update_streaming"] = [this](const Vec3& pos, int loadR, int unloadR, sol::optional<std::uint32_t> seed) {
        if (m_ctx.voxels) m_ctx.voxels->UpdateStreaming(pos, loadR, unloadR, seed.value_or(1337u), m_ctx.world);
    };
    voxMod["sync_to_world"] = [this]() {
        if (m_ctx.voxels && m_ctx.world && m_ctx.assets) {
            m_ctx.voxels->SyncToWorld(*m_ctx.world, *m_ctx.assets, m_ctx.renderer, m_ctx.physics);
        }
    };
    voxMod["raycast"] = [this](const Vec3& origin, const Vec3& dir, sol::optional<float> maxDist) -> sol::table {
        sol::table t = m_impl->lua.create_table();
        if (!m_ctx.voxels) { t["hit"] = false; return t; }
        const VoxelRaycastHit h = m_ctx.voxels->Raycast(origin, dir, maxDist.value_or(64.0f));
        t["hit"] = h.hit;
        t["block_id"] = static_cast<int>(h.blockId);
        t["distance"] = h.distance;
        t["block_x"] = h.blockPos.x; t["block_y"] = h.blockPos.y; t["block_z"] = h.blockPos.z;
        t["place_x"] = h.placePos.x; t["place_y"] = h.placePos.y; t["place_z"] = h.placePos.z;
        t["normal"] = Vec3(static_cast<float>(h.faceNormal.x), static_cast<float>(h.faceNormal.y), static_cast<float>(h.faceNormal.z));
        return t;
    };
    voxMod["clear"] = [this]() { if (m_ctx.voxels) m_ctx.voxels->Clear(m_ctx.world); };

    // Terrain 模块
    auto terMod = lua.create_named_table("Terrain");
    terMod["sample_height"] = [this](Entity e, float wx, float wz) {
        return m_ctx.world ? TerrainSystem::SampleHeight(*m_ctx.world, e, wx, wz) : 0.0f;
    };
    terMod["sample_normal"] = [this](Entity e, float wx, float wz) {
        return m_ctx.world ? TerrainSystem::SampleNormal(*m_ctx.world, e, wx, wz) : Vec3(0.0f, 1.0f, 0.0f);
    };
    terMod["rebuild"] = [this]() {
        if (m_ctx.terrain && m_ctx.world && m_ctx.assets) {
            m_ctx.terrain->Update(*m_ctx.world, *m_ctx.assets, m_ctx.renderer, m_ctx.physics);
        }
    };

    // Ballistics 模块
    auto balMod = lua.create_named_table("Ballistics");
    balMod["fire_bullet"] = [this](const Vec3& origin, const Vec3& dir, sol::optional<float> speed, sol::optional<float> dmg, sol::optional<Entity> instigator) {
        if (!m_ctx.ballistics) return 0u;
        ProjectileDesc pd;
        pd.origin = origin;
        pd.direction = dir;
        pd.muzzleSpeed = speed.value_or(880.0f);
        pd.baseDamage = dmg.value_or(42.0f);
        pd.instigator = instigator.value_or(Entity::Null());
        return m_ctx.ballistics->SpawnProjectile(pd);
    };
    balMod["throw_grenade"] = [this](const Vec3& origin, const Vec3& dir, float speed, float radius, float dmg) {
        if (!m_ctx.ballistics) return 0u;
        ProjectileDesc pd;
        pd.origin = origin;
        pd.direction = dir;
        pd.muzzleSpeed = speed;
        pd.airDrag = 0.01f;
        pd.isExplosive = true;
        pd.maxBounces = 2;
        pd.explosionRadius = radius;
        pd.explosionImpulse = 120.0f;
        pd.baseDamage = dmg;
        return m_ctx.ballistics->SpawnProjectile(pd);
    };
    balMod["start_zone_shrink"] = [this](const Vec2& targetCenter, float targetRadius, float duration, float dps) {
        if (m_ctx.ballistics) m_ctx.ballistics->GetPlayZone().StartShrink(targetCenter, targetRadius, duration, dps);
    };
    balMod["is_inside_zone"] = [this](const Vec3& pos) {
        return !m_ctx.ballistics || m_ctx.ballistics->GetPlayZone().IsInside(pos);
    };
    balMod["get_zone_radius"] = [this]() {
        return m_ctx.ballistics ? m_ctx.ballistics->GetPlayZone().currentRadius : 0.0f;
    };
    balMod["drain_hits"] = [this]() -> sol::table {
        sol::table arr = m_impl->lua.create_table();
        if (!m_ctx.ballistics) return arr;
        int idx = 1;
        for (const auto& h : m_ctx.ballistics->DrainHitEvents()) {
            sol::table item = m_impl->lua.create_table();
            item["projectile_id"] = h.projectileId;
            item["entity"] = h.hitEntity;
            item["point"] = h.hitPoint;
            item["damage"] = h.finalDamage;
            item["hitbox"] = h.hitboxTag;
            item["headshot"] = h.wasHeadshot;
            item["exploded"] = h.exploded;
            arr[idx++] = item;
        }
        return arr;
    };

    // Particles 模块
    auto partMod = lua.create_named_table("Particles");
    partMod["emit_burst"] = [this](Entity e, std::uint32_t count) {
        if (m_ctx.particles && m_ctx.world) m_ctx.particles->EmitBurst(*m_ctx.world, e, count);
    };

    // UI (2D HUD 画布) 模块
    auto uiMod = lua.create_named_table("UI");
    uiMod["draw_rect"] = [this](const Vec2& pos, const Vec2& size, const Vec4& col) {
        if (m_ctx.ui) m_ctx.ui->DrawRect(pos, size, col);
    };
    uiMod["draw_rect_outline"] = [this](const Vec2& pos, const Vec2& size, float thickness, const Vec4& col) {
        if (m_ctx.ui) m_ctx.ui->DrawRectOutline(pos, size, thickness, col);
    };
    uiMod["draw_texture"] = [this](const std::string& tex, const Vec2& pos, const Vec2& size, sol::optional<Vec4> tint, sol::optional<float> rotRad) {
        if (m_ctx.ui) m_ctx.ui->DrawTexture(tex, pos, size, {0,0}, {1,1}, tint.value_or(Vec4(1.0f)), rotRad.value_or(0.0f));
    };
    uiMod["draw_nine_slice"] = [this](const std::string& tex, const Vec2& pos, const Vec2& size, const Vec4& borders, sol::optional<Vec4> tint) {
        if (m_ctx.ui) m_ctx.ui->DrawNineSlice(tex, pos, size, borders, tint.value_or(Vec4(1.0f)));
    };
    uiMod["draw_progress_bar"] = [this](const Vec2& pos, const Vec2& size, float frac, const Vec4& fg, const Vec4& bg) {
        if (m_ctx.ui) m_ctx.ui->DrawProgressBar(pos, size, frac, fg, bg);
    };
    uiMod["draw_crosshair"] = [this](const Vec2& center, float gap, float len, float thick, const Vec4& col) {
        if (m_ctx.ui) m_ctx.ui->DrawCrosshair(center, gap, len, thick, col, true);
    };
    uiMod["draw_text"] = [this](const std::string& text, const Vec2& pos, float sizePx, const Vec4& col, sol::optional<std::string> fontId) {
        if (m_ctx.ui) m_ctx.ui->DrawString(text, pos, sizePx, col, fontId.value_or(""));
    };
    uiMod["measure_text"] = [this](const std::string& text, float sizePx, sol::optional<std::string> fontId) {
        return m_ctx.ui ? m_ctx.ui->MeasureString(text, sizePx, fontId.value_or("")) : Vec2(0.0f);
    };
    uiMod["load_font"] = [this](const std::string& fontId, const std::string& jsonPath) {
        return (m_ctx.ui && m_ctx.assets) && m_ctx.ui->LoadBitmapFont(fontId, jsonPath, *m_ctx.assets);
    };
    uiMod["push_clip_rect"] = [this](const Vec4& xywh) { if (m_ctx.ui) m_ctx.ui->PushClipRect(xywh); };
    uiMod["pop_clip_rect"] = [this]() { if (m_ctx.ui) m_ctx.ui->PopClipRect(); };
    uiMod["hit_test_rect"] = [](const Vec2& pt, const Vec2& pos, const Vec2& size) {
        return UiCanvas::HitTestRect(pt, pos, size);
    };

    // Net 模块
    auto netMod = lua.create_named_table("Net");
    netMod["start_server"] = [this](std::uint16_t port, sol::optional<std::uint32_t> maxClients) {
        return m_ctx.net && m_ctx.net->StartServer(port, maxClients.value_or(100u));
    };
    netMod["connect"] = [this](const std::string& host, std::uint16_t port) {
        return m_ctx.net && m_ctx.net->Connect(host, port);
    };
    netMod["disconnect"] = [this]() { if (m_ctx.net) m_ctx.net->Disconnect(); };
    netMod["send_reliable"] = [this](const std::string& msg) {
        return m_ctx.net && m_ctx.net->SendToServer(NetChannel::ReliableOrdered, reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    };
    netMod["send_unreliable"] = [this](const std::string& msg) {
        return m_ctx.net && m_ctx.net->SendToServer(NetChannel::UnreliableSequenced, reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    };
    netMod["broadcast_reliable"] = [this](const std::string& msg) {
        return m_ctx.net && m_ctx.net->Broadcast(NetChannel::ReliableOrdered, reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    };
    netMod["broadcast_unreliable"] = [this](const std::string& msg) {
        return m_ctx.net && m_ctx.net->Broadcast(NetChannel::UnreliableSequenced, reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    };
    netMod["get_role"] = [this]() { return m_ctx.net ? static_cast<int>(m_ctx.net->GetRole()) : 0; };
    netMod["get_bound_port"] = [this]() { return m_ctx.net ? m_ctx.net->GetBoundPort() : 0; };
    netMod["get_peer_count"] = [this]() { return m_ctx.net ? m_ctx.net->GetConnectedPeerCount() : 0u; };

    m_initialized = true;
    VIPTERRA_LOG_INFO("ScriptEngine", "Lua 5.4.8 + sol2 脚本系统初始化完成");
    return true;
}

void ScriptEngine::SyncScripts() {
    if (!m_initialized || !m_ctx.world) return;
    auto& world = *m_ctx.world;

    // 清理已销毁实体的脚本实例
    for (auto it = m_impl->instances.begin(); it != m_impl->instances.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<ScriptComponent>(e)) {
            it = m_impl->instances.erase(it);
        } else {
            ++it;
        }
    }

    const auto entities = world.View<ScriptComponent>();
    for (Entity e : entities) {
        if (!world.IsAlive(e)) continue;
        auto* sc = world.GetComponent<ScriptComponent>(e);
        if (!sc || !sc->enabled) continue;
        if (sc->scriptPath.empty() && sc->inlineSource.empty()) continue;

        const std::string sourceKey = !sc->inlineSource.empty() ? ("inline:" + sc->inlineSource) : ("file:" + sc->scriptPath);
        auto& inst = m_impl->instances[e.Pack()];
        if (inst.created && inst.sourceKey == sourceKey) continue;

        std::string code = sc->inlineSource;
        std::string chunkName = "inline";
        if (code.empty()) {
            const std::string resolved = FileSystem::ResolveAssetPath(sc->scriptPath);
            if (!FileSystem::ReadTextFile(resolved, code)) {
                m_lastError = "无法读取脚本文件: " + resolved;
                ++m_errorCount;
                VIPTERRA_LOG_ERROR("Lua", m_lastError);
                continue;
            }
            chunkName = resolved;
        }

        sol::protected_function_result loadRes = m_impl->lua.safe_script(code, sol::script_pass_on_error, chunkName);
        if (!loadRes.valid()) {
            sol::error err = loadRes;
            m_lastError = err.what();
            ++m_errorCount;
            VIPTERRA_LOG_ERROR("Lua", "加载脚本失败 (", chunkName, "): ", m_lastError);
            continue;
        }

        // 若脚本返回一个 table 作为实例对象，则挂载 entity 字段并调用生命周期回调
        if (loadRes.get_type() == sol::type::table) {
            inst.self = loadRes.get<sol::table>();
        } else {
            inst.self = m_impl->lua.create_table();
        }
        inst.self["entity"] = e;
        inst.sourceKey = sourceKey;
        inst.created = true;
        inst.started = false;
        sc->started = true;

        m_impl->CallHook(inst, "on_create", *this);
        m_impl->CallHook(inst, "on_start", *this);
        inst.started = true;
    }
}

void ScriptEngine::OnUpdate(float deltaTime) {
    if (!m_initialized) return;
    SyncScripts();
    // 拷贝键快照防止回调内增删实体导致迭代器失效
    std::vector<std::uint64_t> keys;
    keys.reserve(m_impl->instances.size());
    for (const auto& kv : m_impl->instances) keys.push_back(kv.first);

    for (std::uint64_t key : keys) {
        auto it = m_impl->instances.find(key);
        if (it == m_impl->instances.end()) continue;
        const Entity e = Entity::Unpack(key);
        if (m_ctx.world && !m_ctx.world->IsAlive(e)) continue;
        m_impl->CallHook(it->second, "on_update", *this, sol::make_object(m_impl->lua, deltaTime));
    }
}

void ScriptEngine::OnFixedUpdate(float fixedDeltaTime) {
    if (!m_initialized) return;
    std::vector<std::uint64_t> keys;
    keys.reserve(m_impl->instances.size());
    for (const auto& kv : m_impl->instances) keys.push_back(kv.first);

    for (std::uint64_t key : keys) {
        auto it = m_impl->instances.find(key);
        if (it == m_impl->instances.end()) continue;
        const Entity e = Entity::Unpack(key);
        if (m_ctx.world && !m_ctx.world->IsAlive(e)) continue;
        m_impl->CallHook(it->second, "on_fixed_update", *this, sol::make_object(m_impl->lua, fixedDeltaTime));
    }
}

void ScriptEngine::DispatchPhysicsEvents(const std::vector<PhysicsContactEvent>& events) {
    if (!m_initialized || events.empty()) return;
    for (const auto& ev : events) {
        const char* hook = "on_collision_enter";
        switch (ev.type) {
            case PhysicsEventType::CollisionEnter: hook = "on_collision_enter"; break;
            case PhysicsEventType::CollisionExit:  hook = "on_collision_exit"; break;
            case PhysicsEventType::TriggerEnter:   hook = "on_trigger_enter"; break;
            case PhysicsEventType::TriggerExit:    hook = "on_trigger_exit"; break;
        }
        if (auto itA = m_impl->instances.find(ev.entityA.Pack()); itA != m_impl->instances.end()) {
            m_impl->CallPhysicsHook(itA->second, hook, *this, ev.entityB, ev.contactPoint, ev.contactNormal);
        }
        if (auto itB = m_impl->instances.find(ev.entityB.Pack()); itB != m_impl->instances.end()) {
            m_impl->CallPhysicsHook(itB->second, hook, *this, ev.entityA, ev.contactPoint, -ev.contactNormal);
        }
    }
}

void ScriptEngine::NotifyEntityDestroyed(Entity entity) {
    if (!m_initialized) return;
    auto it = m_impl->instances.find(entity.Pack());
    if (it != m_impl->instances.end()) {
        m_impl->CallHook(it->second, "on_destroy", *this);
        m_impl->instances.erase(it);
    }
}

void ScriptEngine::ReloadAllScripts() {
    ResetInstances();
    SyncScripts();
}

Result ScriptEngine::ExecuteString(const std::string& luaCode) {
    if (!m_initialized) return Result::Fail("ScriptEngine 未初始化");
    sol::protected_function_result res = m_impl->lua.safe_script(luaCode, sol::script_pass_on_error, "exec");
    if (!res.valid()) {
        sol::error err = res;
        m_lastError = err.what();
        ++m_errorCount;
        VIPTERRA_LOG_ERROR("Lua", "执行失败: ", m_lastError);
        return Result::Fail(m_lastError);
    }
    return Result::Ok();
}

Result ScriptEngine::ExecuteFile(const std::string& path) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::string code;
    if (!FileSystem::ReadTextFile(resolved, code)) {
        return Result::Fail("无法读取 Lua 文件: " + resolved);
    }
    return ExecuteString(code);
}

std::string ScriptEngine::GetGlobalString(const std::string& varName) const {
    if (!m_initialized) return {};
    sol::object obj = m_impl->lua[varName];
    if (!obj.valid() || obj == sol::nil) return {};
    return m_impl->lua["tostring"](obj).get<std::string>();
}

bool ScriptEngine::GetGlobalBool(const std::string& varName, bool fallback) const {
    if (!m_initialized) return fallback;
    sol::object obj = m_impl->lua[varName];
    if (obj.is<bool>()) return obj.as<bool>();
    return fallback;
}

double ScriptEngine::GetGlobalNumber(const std::string& varName, double fallback) const {
    if (!m_initialized) return fallback;
    sol::object obj = m_impl->lua[varName];
    if (obj.is<double>()) return obj.as<double>();
    return fallback;
}

void ScriptEngine::ResetInstances() {
    if (!m_initialized) return;
    m_impl->instances.clear();
}

void ScriptEngine::Shutdown() {
    if (!m_initialized) return;
    m_impl->instances.clear();
    m_initialized = false;
}

} // namespace vipterra
