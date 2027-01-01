/**
 * @file ScriptEngine.cpp
 * @brief Lua 5.4.8 + sol2 完整游戏脚本 API 绑定与生命周期调度实现
 */

#include "vipterra/script/ScriptEngine.h"
#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/gameplay/CombatSystem.h"
#include "vipterra/gameplay/InventorySystem.h"
#include "vipterra/gameplay/QuestSystem.h"
#include "vipterra/localization/LocalizationSystem.h"
#include "vipterra/math/Noise.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/platform/Window.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/ui/UiCanvas.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <nlohmann/json.hpp>
#include <sol/sol.hpp>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace vipterra {

struct ScriptEngine::Impl {
    sol::state lua;

    enum HookFlags : std::uint32_t {
        kHookUpdate         = 1u << 0,
        kHookFixedUpdate    = 1u << 1,
        kHookLateUpdate     = 1u << 2,
        kHookCollisionEnter = 1u << 3,
        kHookCollisionExit  = 1u << 4,
        kHookTriggerEnter   = 1u << 5,
        kHookTriggerExit    = 1u << 6,
        kHookDestroy        = 1u << 7
    };

    struct ScriptInstance {
        sol::table self;
        sol::protected_function fnUpdate;
        sol::protected_function fnFixedUpdate;
        sol::protected_function fnLateUpdate;
        sol::protected_function fnCollisionEnter;
        sol::protected_function fnCollisionExit;
        sol::protected_function fnTriggerEnter;
        sol::protected_function fnTriggerExit;
        sol::protected_function fnDestroy;
        std::uint32_t hookMask = 0;

        bool created = false;
        bool started = false;
        bool isInline = false;
        std::size_t sourceLen = 0;
        std::uint64_t sourceHash = 0;
        std::string sourcePathCached;
    };

    std::unordered_map<std::uint64_t, ScriptInstance> instances;
    std::unordered_map<std::uint64_t, std::uint64_t> failedScriptHashes;
    std::vector<std::uint64_t> updateKeys;
    std::vector<std::uint64_t> fixedUpdateKeys;
    std::vector<std::uint64_t> iterScratch;
    std::size_t physicsHookCount = 0;
    bool hookListsDirty = false;
    int iterDepth = 0;

    static void CacheHook(sol::table& tbl, const char* name, std::uint32_t bit,
                          sol::protected_function& outFn, std::uint32_t& mask) {
        sol::object obj = tbl[name];
        if (obj.is<sol::protected_function>()) {
            outFn = obj.as<sol::protected_function>();
            mask |= bit;
        } else {
            outFn = sol::protected_function();
        }
    }

    void RefreshHookCache(ScriptInstance& inst) {
        inst.hookMask = 0;
        if (!inst.self.valid()) {
            hookListsDirty = true;
            return;
        }
        CacheHook(inst.self, "on_update",          kHookUpdate,         inst.fnUpdate,         inst.hookMask);
        CacheHook(inst.self, "on_fixed_update",    kHookFixedUpdate,    inst.fnFixedUpdate,    inst.hookMask);
        CacheHook(inst.self, "on_late_update",     kHookLateUpdate,     inst.fnLateUpdate,     inst.hookMask);
        CacheHook(inst.self, "on_collision_enter", kHookCollisionEnter, inst.fnCollisionEnter, inst.hookMask);
        CacheHook(inst.self, "on_collision_exit",  kHookCollisionExit,  inst.fnCollisionExit,  inst.hookMask);
        CacheHook(inst.self, "on_trigger_enter",   kHookTriggerEnter,   inst.fnTriggerEnter,   inst.hookMask);
        CacheHook(inst.self, "on_trigger_exit",    kHookTriggerExit,    inst.fnTriggerExit,    inst.hookMask);
        CacheHook(inst.self, "on_destroy",         kHookDestroy,        inst.fnDestroy,        inst.hookMask);
        hookListsDirty = true;
    }

    void RebuildHookLists() {
        updateKeys.clear();
        fixedUpdateKeys.clear();
        physicsHookCount = 0;
        for (const auto& kv : instances) {
            const std::uint32_t mask = kv.second.hookMask;
            if ((mask & kHookUpdate) != 0) updateKeys.push_back(kv.first);
            if ((mask & kHookFixedUpdate) != 0) fixedUpdateKeys.push_back(kv.first);
            if ((mask & (kHookCollisionEnter | kHookCollisionExit | kHookTriggerEnter | kHookTriggerExit)) != 0) {
                ++physicsHookCount;
            }
        }
        hookListsDirty = false;
    }

    std::string SafeToString(const sol::object& obj) {
        if (!obj.valid() || obj == sol::lua_nil) return {};
        sol::object tsObj = lua["tostring"];
        if (!tsObj.is<sol::protected_function>()) return {};
        sol::protected_function ts = tsObj.as<sol::protected_function>();
        sol::protected_function_result r = ts(obj);
        if (r.valid() && r.get_type() == sol::type::string) {
            return r.get<std::string>();
        }
        return {};
    }

    // 调用前按值拷贝函数句柄与 self 表，防止脚本回调内销毁实体或重置 instances 导致悬垂 UAF
    bool CallCachedFn(const ScriptInstance& inst, const sol::protected_function& fn, const char* hookName,
                      ScriptEngine& owner, sol::object arg1 = sol::lua_nil) {
        if (!fn.valid() || !inst.self.valid()) return true;
        sol::protected_function fnCopy = fn;
        sol::table selfCopy = inst.self;
        sol::protected_function_result res = (arg1.valid() && arg1 != sol::lua_nil)
            ? fnCopy(selfCopy, arg1)
            : fnCopy(selfCopy);
        if (!res.valid()) {
            sol::error err = res;
            owner.m_lastError = err.what();
            ++owner.m_errorCount;
            VIPTERRA_LOG_ERROR("Lua", "Callback ", hookName, " failed: ", owner.m_lastError);
            return false;
        }
        return true;
    }

    bool CallDynamicHook(const ScriptInstance& inst, const char* hookName, ScriptEngine& owner) {
        if (!inst.self.valid()) return false;
        sol::table selfCopy = inst.self;
        sol::object fnObj = selfCopy[hookName];
        if (!fnObj.is<sol::protected_function>()) return true;
        return CallCachedFn(inst, fnObj.as<sol::protected_function>(), hookName, owner);
    }

    bool CallPhysicsHook(const ScriptInstance& inst, PhysicsEventType type, ScriptEngine& owner,
                         Entity other, const Vec3& point, const Vec3& normal) {
        const sol::protected_function* fn = nullptr;
        const char* hookName = nullptr;
        switch (type) {
            case PhysicsEventType::CollisionEnter: fn = &inst.fnCollisionEnter; hookName = "on_collision_enter"; break;
            case PhysicsEventType::CollisionExit:  fn = &inst.fnCollisionExit;  hookName = "on_collision_exit"; break;
            case PhysicsEventType::TriggerEnter:   fn = &inst.fnTriggerEnter;   hookName = "on_trigger_enter"; break;
            case PhysicsEventType::TriggerExit:    fn = &inst.fnTriggerExit;    hookName = "on_trigger_exit"; break;
        }
        if (!fn || !fn->valid() || !inst.self.valid()) return true;
        sol::protected_function fnCopy = *fn;
        sol::table selfCopy = inst.self;
        sol::protected_function_result res = fnCopy(selfCopy, other, point, normal);
        if (!res.valid()) {
            sol::error err = res;
            owner.m_lastError = err.what();
            ++owner.m_errorCount;
            VIPTERRA_LOG_ERROR("Lua", "Physics callback ", hookName, " failed: ", owner.m_lastError);
            return false;
        }
        return true;
    }

    void NotifySubtreeDestroyed(ScriptEngine& owner, Entity root) {
        World* w = owner.m_ctx.world;
        if (!w || !w->IsAlive(root)) return;
        std::vector<Entity> stack{root};
        std::vector<Entity> order;
        while (!stack.empty()) {
            Entity cur = stack.back();
            stack.pop_back();
            if (!w->IsAlive(cur)) continue;
            order.push_back(cur);
            for (Entity child : w->GetChildrenRaw(cur)) {
                stack.push_back(child);
            }
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            if (owner.m_ctx.world && owner.m_ctx.world->IsAlive(*it)) {
                owner.NotifyEntityDestroyed(*it);
            }
        }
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

    // 沙盒加固：剔除系统命令执行与任意文件写入/删除原语；保留只读时间函数与 os.getenv（兼容 MiniCraft 截图目录变量）
    if (sol::object osObj = lua["os"]; osObj.is<sol::table>()) {
        sol::table osTbl = osObj.as<sol::table>();
        for (const char* banned : {"execute", "remove", "rename", "exit", "tmpname", "setlocale"}) {
            osTbl[banned] = sol::lua_nil;
        }
    }
    lua["dofile"] = sol::lua_nil;
    lua["loadfile"] = sol::lua_nil;
    if (sol::object origLoadObj = lua["load"]; origLoadObj.is<sol::protected_function>()) {
        sol::protected_function origLoad = origLoadObj.as<sol::protected_function>();
        lua.set_function("load", [origLoad](sol::object chunk, sol::optional<std::string> chunkname,
                                            sol::optional<std::string> /*mode*/, sol::optional<sol::object> env) -> sol::variadic_results {
            sol::variadic_results out;
            if (!chunk.is<std::string>()) {
                out.push_back(sol::make_object(origLoad.lua_state(), sol::lua_nil));
                out.push_back(sol::make_object(origLoad.lua_state(), "sandbox: only text chunks are allowed"));
                return out;
            }
            sol::protected_function_result r = env.has_value()
                ? origLoad(chunk, chunkname.value_or("=(load)"), std::string("t"), *env)
                : origLoad(chunk, chunkname.value_or("=(load)"), std::string("t"));
            for (auto it = r.begin(); it != r.end(); ++it) {
                out.push_back(sol::object(*it));
            }
            return out;
        });
    }

    // -------------------------------------------------------------------------
    // 1. Math 模块（Vec2 / Vec3 / Vec4 / Quat 完整运算元方法与安全归一化/除法）
    // -------------------------------------------------------------------------
    constexpr float kDivEps = 1e-8f;
    lua.new_usertype<Vec2>("Vec2",
        sol::constructors<Vec2(), Vec2(float, float)>(),
        "x", &Vec2::x,
        "y", &Vec2::y,
        "length", [](const Vec2& v) { return glm::length(v); },
        "normalize", [](const Vec2& v) { return glm::dot(v, v) > kDivEps ? glm::normalize(v) : Vec2(0.0f); },
        "dot", [](const Vec2& a, const Vec2& b) { return glm::dot(a, b); },
        "distance", [](const Vec2& a, const Vec2& b) { return glm::distance(a, b); },
        sol::meta_function::addition, [](const Vec2& a, const Vec2& b) { return a + b; },
        sol::meta_function::subtraction, [](const Vec2& a, const Vec2& b) { return a - b; },
        sol::meta_function::unary_minus, [](const Vec2& a) { return -a; },
        sol::meta_function::multiplication, sol::overload(
            [](const Vec2& a, float s) { return a * s; },
            [](float s, const Vec2& a) { return a * s; },
            [](const Vec2& a, const Vec2& b) { return a * b; }
        ),
        sol::meta_function::division, sol::overload(
            [](const Vec2& a, float s) { return std::fabs(s) > kDivEps ? (a / s) : Vec2(0.0f); },
            [](const Vec2& a, const Vec2& b) {
                return Vec2(
                    std::fabs(b.x) > kDivEps ? (a.x / b.x) : 0.0f,
                    std::fabs(b.y) > kDivEps ? (a.y / b.y) : 0.0f
                );
            }
        ),
        sol::meta_function::equal_to, [](const Vec2& a, const Vec2& b) { return a == b; }
    );
    lua.new_usertype<Vec3>("Vec3",
        sol::constructors<Vec3(), Vec3(float, float, float)>(),
        "x", &Vec3::x,
        "y", &Vec3::y,
        "z", &Vec3::z,
        "length", [](const Vec3& v) { return glm::length(v); },
        "normalize", [](const Vec3& v) { return glm::dot(v, v) > kDivEps ? glm::normalize(v) : Vec3(0.0f); },
        "dot", [](const Vec3& a, const Vec3& b) { return glm::dot(a, b); },
        "cross", [](const Vec3& a, const Vec3& b) { return glm::cross(a, b); },
        "distance", [](const Vec3& a, const Vec3& b) { return glm::distance(a, b); },
        sol::meta_function::addition, [](const Vec3& a, const Vec3& b) { return a + b; },
        sol::meta_function::subtraction, [](const Vec3& a, const Vec3& b) { return a - b; },
        sol::meta_function::unary_minus, [](const Vec3& a) { return -a; },
        sol::meta_function::multiplication, sol::overload(
            [](const Vec3& a, float s) { return a * s; },
            [](float s, const Vec3& a) { return a * s; },
            [](const Vec3& a, const Vec3& b) { return a * b; }
        ),
        sol::meta_function::division, sol::overload(
            [](const Vec3& a, float s) { return std::fabs(s) > kDivEps ? (a / s) : Vec3(0.0f); },
            [](const Vec3& a, const Vec3& b) {
                return Vec3(
                    std::fabs(b.x) > kDivEps ? (a.x / b.x) : 0.0f,
                    std::fabs(b.y) > kDivEps ? (a.y / b.y) : 0.0f,
                    std::fabs(b.z) > kDivEps ? (a.z / b.z) : 0.0f
                );
            }
        ),
        sol::meta_function::equal_to, [](const Vec3& a, const Vec3& b) { return a == b; }
    );
    lua.new_usertype<Vec4>("Vec4",
        sol::constructors<Vec4(), Vec4(float, float, float, float)>(),
        "x", &Vec4::x, "y", &Vec4::y, "z", &Vec4::z, "w", &Vec4::w,
        "length", [](const Vec4& v) { return glm::length(v); },
        "normalize", [](const Vec4& v) { return glm::dot(v, v) > kDivEps ? glm::normalize(v) : Vec4(0.0f); },
        "dot", [](const Vec4& a, const Vec4& b) { return glm::dot(a, b); },
        "distance", [](const Vec4& a, const Vec4& b) { return glm::distance(a, b); },
        sol::meta_function::addition, [](const Vec4& a, const Vec4& b) { return a + b; },
        sol::meta_function::subtraction, [](const Vec4& a, const Vec4& b) { return a - b; },
        sol::meta_function::unary_minus, [](const Vec4& a) { return -a; },
        sol::meta_function::multiplication, sol::overload(
            [](const Vec4& a, float s) { return a * s; },
            [](float s, const Vec4& a) { return a * s; },
            [](const Vec4& a, const Vec4& b) { return a * b; }
        ),
        sol::meta_function::division, sol::overload(
            [](const Vec4& a, float s) { return std::fabs(s) > kDivEps ? (a / s) : Vec4(0.0f); },
            [](const Vec4& a, const Vec4& b) {
                return Vec4(
                    std::fabs(b.x) > kDivEps ? (a.x / b.x) : 0.0f,
                    std::fabs(b.y) > kDivEps ? (a.y / b.y) : 0.0f,
                    std::fabs(b.z) > kDivEps ? (a.z / b.z) : 0.0f,
                    std::fabs(b.w) > kDivEps ? (a.w / b.w) : 0.0f
                );
            }
        ),
        sol::meta_function::equal_to, [](const Vec4& a, const Vec4& b) { return a == b; }
    );
    lua.new_usertype<Quat>("Quat",
        sol::constructors<Quat(), Quat(float, float, float, float)>(),
        "w", &Quat::w, "x", &Quat::x, "y", &Quat::y, "z", &Quat::z,
        "from_euler_deg", [](float x, float y, float z) { return glm::quat(glm::radians(Vec3(x, y, z))); },
        "normalize", [](const Quat& q) { return glm::dot(q, q) > kDivEps ? glm::normalize(q) : Quat(1.0f, 0.0f, 0.0f, 0.0f); },
        sol::meta_function::multiplication, sol::overload(
            [](const Quat& a, const Quat& b) { return a * b; },
            [](const Quat& q, const Vec3& v) { return q * v; }
        ),
        sol::meta_function::equal_to, [](const Quat& a, const Quat& b) { return a == b; }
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
                 "Crouching", CharacterStance::Crouching, "Prone", CharacterStance::Prone,
                 "Swimming", CharacterStance::Swimming);
    lua.new_enum("CharacterMovementMode", "Walking", CharacterMovementMode::Walking,
                 "Climbing", CharacterMovementMode::Climbing, "Gliding", CharacterMovementMode::Gliding,
                 "Swimming", CharacterMovementMode::Swimming, "Flying", CharacterMovementMode::Flying);
    lua.new_enum("MovementMode", "Walking", CharacterMovementMode::Walking,
                 "Climbing", CharacterMovementMode::Climbing, "Gliding", CharacterMovementMode::Gliding,
                 "Swimming", CharacterMovementMode::Swimming, "Flying", CharacterMovementMode::Flying);
    lua.new_enum("ShadingModel", "PBR", ShadingModel::PBR, "Toon", ShadingModel::Toon,
                 "Unlit", ShadingModel::Unlit, "Water", ShadingModel::Water);
    lua.new_enum("SkyMode", "HdriCubemap", SkyMode::HdriCubemap,
                 "ProceduralAtmosphere", SkyMode::ProceduralAtmosphere);
    lua.new_enum("CameraRigMode", "FirstPerson", CameraRigMode::FirstPerson,
                 "ThirdPersonBack", CameraRigMode::ThirdPersonBack,
                 "ThirdPersonFront", CameraRigMode::ThirdPersonFront,
                 "FreeOrbit", CameraRigMode::FreeOrbit);
    lua.new_enum("VoxelMoveMode", "Walk", VoxelMoveMode::Walk, "Swim", VoxelMoveMode::Swim, "Fly", VoxelMoveMode::Fly);
    lua.new_enum("QuestState", "Locked", QuestState::Locked, "Available", QuestState::Available,
                 "Active", QuestState::Active, "Completed", QuestState::Completed);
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
        "base_color_texture", &PbrMaterialData::baseColorTexture,
        "normal_texture", &PbrMaterialData::normalTexture,
        "emissive_texture", &PbrMaterialData::emissiveTexture,
        "metallic", &PbrMaterialData::metallicFactor,
        "roughness", &PbrMaterialData::roughnessFactor,
        "emissive", &PbrMaterialData::emissiveFactor,
        "normal_scale", &PbrMaterialData::normalScale,
        "occlusion_strength", &PbrMaterialData::occlusionStrength,
        "alpha_cutoff", &PbrMaterialData::alphaCutoff,
        "double_sided", &PbrMaterialData::doubleSided,
        "nearest_filter", &PbrMaterialData::nearestFilter,
        "uv_scale", &PbrMaterialData::uvScale,
        "uv_offset", &PbrMaterialData::uvOffset,
        "shading_model", &PbrMaterialData::shadingModel,
        "set_alpha_mode", [](PbrMaterialData& m, int mode) {
            m.alphaMode = static_cast<AlphaMode>(std::clamp(mode, 0, 2));
        },
        "toon_shadow_color", &PbrMaterialData::toonShadowColor,
        "toon_threshold", &PbrMaterialData::toonShadowThreshold,
        "toon_smoothness", &PbrMaterialData::toonShadowSmoothness,
        "rim_color", &PbrMaterialData::rimColor,
        "rim_power", &PbrMaterialData::rimPower,
        "rim_intensity", &PbrMaterialData::rimIntensity,
        "outline_width", &PbrMaterialData::outlineWidth,
        "outline_color", &PbrMaterialData::outlineColor,
        "wind_strength", &PbrMaterialData::windStrength,
        "wind_frequency", &PbrMaterialData::windFrequency,
        "water_wave_scale", &PbrMaterialData::waterWaveScale,
        "water_wave_speed", &PbrMaterialData::waterWaveSpeed
    );
    lua.new_usertype<CharacterControllerComponent>("CharacterControllerComponent",
        "radius", &CharacterControllerComponent::radius,
        "standing_height", &CharacterControllerComponent::standingHeight,
        "crouch_height", &CharacterControllerComponent::crouchHeight,
        "swim_height", &CharacterControllerComponent::swimHeight,
        "max_step_height", &CharacterControllerComponent::maxStepHeight,
        "gravity_scale", &CharacterControllerComponent::gravityScale,
        "jump_speed", &CharacterControllerComponent::jumpSpeed,
        "swim_speed", &CharacterControllerComponent::swimSpeed,
        "fly_speed", &CharacterControllerComponent::flySpeed,
        "stance", &CharacterControllerComponent::stance,
        "movement_mode", &CharacterControllerComponent::movementMode,
        "sneak_edge_clamp", &CharacterControllerComponent::sneakEdgeClamp,
        "desired_vertical_velocity", &CharacterControllerComponent::desiredVerticalVelocity,
        "is_grounded", &CharacterControllerComponent::isGrounded,
        "is_in_water", &CharacterControllerComponent::isInWater,
        "water_surface_y", &CharacterControllerComponent::waterSurfaceY,
        "fall_distance", &CharacterControllerComponent::fallDistance
    );
    lua.new_usertype<ParticleEmitterComponent>("ParticleEmitterComponent",
        "texture_path", &ParticleEmitterComponent::texturePath,
        "playing", &ParticleEmitterComponent::playing,
        "loop", &ParticleEmitterComponent::loop,
        "additive", &ParticleEmitterComponent::additive,
        "spawn_rate", &ParticleEmitterComponent::spawnRate,
        "max_particles", &ParticleEmitterComponent::maxParticles,
        "min_lifetime", &ParticleEmitterComponent::minLifetime,
        "max_lifetime", &ParticleEmitterComponent::maxLifetime,
        "spawn_box_extents", &ParticleEmitterComponent::spawnBoxExtents,
        "initial_velocity", &ParticleEmitterComponent::initialVelocity,
        "velocity_spread", &ParticleEmitterComponent::velocitySpread,
        "acceleration", &ParticleEmitterComponent::acceleration,
        "drag", &ParticleEmitterComponent::drag,
        "start_size", &ParticleEmitterComponent::startSize,
        "end_size", &ParticleEmitterComponent::endSize,
        "start_color", &ParticleEmitterComponent::startColor,
        "end_color", &ParticleEmitterComponent::endColor
    );
    lua.new_usertype<TagComponent>("TagComponent",
        "name", &TagComponent::name, "tag", &TagComponent::tag, "active", &TagComponent::active
    );
    lua.new_usertype<TransformComponent>("TransformComponent",
        "position", sol::property(
            [](TransformComponent& tf) -> Vec3& { return tf.position; },
            [](TransformComponent& tf, const Vec3& v) { tf.position = v; tf.dirty = true; }
        ),
        "rotation", sol::property(
            [](TransformComponent& tf) -> Quat& { return tf.rotation; },
            [](TransformComponent& tf, const Quat& q) { tf.rotation = q; tf.dirty = true; }
        ),
        "scale", sol::property(
            [](TransformComponent& tf) -> Vec3& { return tf.scale; },
            [](TransformComponent& tf, const Vec3& s) { tf.scale = s; tf.dirty = true; }
        ),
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
        "rolloff_factor", &AudioSourceComponent::rolloffFactor,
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
                m_impl->NotifySubtreeDestroyed(*this, e);
                m_ctx.world->DestroyEntity(e, true);
            }
        },
        // Transform
        "get_transform", [worldPtr](const Entity& e) -> TransformComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<TransformComponent>(e) : nullptr;
        },
        // Tag
        "get_tag", [worldPtr](const Entity& e) -> TagComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<TagComponent>(e) : nullptr;
        },
        // Camera
        "add_camera", [worldPtr](const Entity& e) -> CameraComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<CameraComponent>(e) : nullptr;
        },
        "get_camera", [worldPtr](const Entity& e) -> CameraComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<CameraComponent>(e) : nullptr;
        },
        "has_camera", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            return w && w->IsAlive(e) && w->HasComponent<CameraComponent>(e);
        },
        "remove_camera", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (w && w->IsAlive(e)) w->RemoveComponent<CameraComponent>(e);
        },
        // MeshRenderer
        "add_mesh_renderer", [worldPtr](const Entity& e) -> MeshRendererComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<MeshRendererComponent>(e) : nullptr;
        },
        "get_mesh_renderer", [worldPtr](const Entity& e) -> MeshRendererComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<MeshRendererComponent>(e) : nullptr;
        },
        "has_mesh_renderer", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            return w && w->IsAlive(e) && w->HasComponent<MeshRendererComponent>(e);
        },
        "remove_mesh_renderer", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (w && w->IsAlive(e)) w->RemoveComponent<MeshRendererComponent>(e);
        },
        // Light
        "add_light", [worldPtr](const Entity& e) -> LightComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<LightComponent>(e) : nullptr;
        },
        "get_light", [worldPtr](const Entity& e) -> LightComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<LightComponent>(e) : nullptr;
        },
        "has_light", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            return w && w->IsAlive(e) && w->HasComponent<LightComponent>(e);
        },
        "remove_light", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (w && w->IsAlive(e)) w->RemoveComponent<LightComponent>(e);
        },
        // Environment
        "add_environment", [worldPtr](const Entity& e) -> EnvironmentComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<EnvironmentComponent>(e) : nullptr;
        },
        "get_environment", [worldPtr](const Entity& e) -> EnvironmentComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<EnvironmentComponent>(e) : nullptr;
        },
        // RigidBody
        "add_rigidbody", [worldPtr](const Entity& e) -> RigidBodyComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<RigidBodyComponent>(e) : nullptr;
        },
        "get_rigidbody", [worldPtr](const Entity& e) -> RigidBodyComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<RigidBodyComponent>(e) : nullptr;
        },
        "has_rigidbody", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            return w && w->IsAlive(e) && w->HasComponent<RigidBodyComponent>(e);
        },
        "remove_rigidbody", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (w && w->IsAlive(e)) w->RemoveComponent<RigidBodyComponent>(e);
        },
        // Collider
        "add_collider", [worldPtr](const Entity& e) -> ColliderComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<ColliderComponent>(e) : nullptr;
        },
        "get_collider", [worldPtr](const Entity& e) -> ColliderComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<ColliderComponent>(e) : nullptr;
        },
        "has_collider", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            return w && w->IsAlive(e) && w->HasComponent<ColliderComponent>(e);
        },
        "remove_collider", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (w && w->IsAlive(e)) w->RemoveComponent<ColliderComponent>(e);
        },
        // AudioSource / AudioListener
        "add_audio_source", [worldPtr](const Entity& e) -> AudioSourceComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<AudioSourceComponent>(e) : nullptr;
        },
        "get_audio_source", [worldPtr](const Entity& e) -> AudioSourceComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<AudioSourceComponent>(e) : nullptr;
        },
        "add_audio_listener", [worldPtr](const Entity& e) -> AudioListenerComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<AudioListenerComponent>(e) : nullptr;
        },
        // Script
        "add_script", [worldPtr](const Entity& e) -> ScriptComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<ScriptComponent>(e) : nullptr;
        },
        "get_script", [worldPtr](const Entity& e) -> ScriptComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<ScriptComponent>(e) : nullptr;
        },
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
            if (!w || !w->IsAlive(e) || idx >= 256u) return false;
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
        "set_look_at", [worldPtr](const Entity& e, bool enabled, const Vec3& targetPos, sol::optional<std::string> boneName, sol::optional<float> weight) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto* ac = w->GetComponent<AnimatorComponent>(e);
            if (!ac) return false;
            ac->lookAtEnabled = enabled;
            ac->lookAtWorldTarget = targetPos;
            if (boneName.has_value()) ac->lookAtBoneName = *boneName;
            if (weight.has_value()) ac->lookAtWeight = *weight;
            return true;
        },
        "set_hitstop", [worldPtr](const Entity& e, float seconds) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return false;
            auto* ac = w->GetComponent<AnimatorComponent>(e);
            if (!ac) return false;
            ac->hitstopTimer = std::max(ac->hitstopTimer, seconds);
            return true;
        },
        "get_fired_events", [worldPtr](const Entity& e) {
            auto* w = worldPtr();
            if (!w || !w->IsAlive(e)) return std::vector<std::string>{};
            const auto* ac = w->GetComponent<AnimatorComponent>(e);
            return ac ? ac->firedEvents : std::vector<std::string>{};
        },
        "add_attribute_set", [worldPtr](const Entity& e) -> AttributeSetComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<AttributeSetComponent>(e) : nullptr;
        },
        "set_attr_base", [worldPtr](const Entity& e, const std::string& name, float val) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) {
                w->GetOrAddComponent<AttributeSetComponent>(e).SetBase(name, val);
            }
        },
        "get_attr", [worldPtr](const Entity& e, const std::string& name, sol::optional<float> defVal) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) {
                if (const auto* a = w->GetComponent<AttributeSetComponent>(e)) {
                    return a->GetValue(name, defVal.value_or(0.0f));
                }
            }
            return defVal.value_or(0.0f);
        },
        "add_inventory", [worldPtr](const Entity& e, std::size_t slots) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) {
                w->GetOrAddComponent<InventoryComponent>(e).Resize(std::min<std::size_t>(slots, 1024u));
            }
        },
        "add_character_controller", [worldPtr](const Entity& e) -> CharacterControllerComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<CharacterControllerComponent>(e) : nullptr;
        },
        "get_character_controller", [worldPtr](const Entity& e) -> CharacterControllerComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<CharacterControllerComponent>(e) : nullptr;
        },
        "add_particle_emitter", [worldPtr](const Entity& e) -> ParticleEmitterComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? &w->GetOrAddComponent<ParticleEmitterComponent>(e) : nullptr;
        },
        "get_particle_emitter", [worldPtr](const Entity& e) -> ParticleEmitterComponent* {
            auto* w = worldPtr();
            return (w && w->IsAlive(e)) ? w->GetComponent<ParticleEmitterComponent>(e) : nullptr;
        },
        "add_trail", [worldPtr](const Entity& e, float width, float lifetime, const Vec4& startCol, const Vec4& endCol) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) {
                auto& tr = w->GetOrAddComponent<TrailRendererComponent>(e);
                tr.width = width;
                tr.lifetime = lifetime;
                tr.startColor = startCol;
                tr.endColor = endCol;
            }
        },
        "set_trail_emitting", [worldPtr](const Entity& e, bool emitting) {
            if (auto* w = worldPtr(); w && w->IsAlive(e)) {
                if (auto* tr = w->GetComponent<TrailRendererComponent>(e)) tr->emitting = emitting;
            }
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
            m_impl->NotifySubtreeDestroyed(*this, e);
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
    physMod["invalidate_body"] = [this](Entity e) { return m_ctx.physics && m_ctx.physics->InvalidateBody(e); };
    physMod["set_character_movement_mode"] = [this](Entity e, CharacterMovementMode mode) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->SetCharacterMovementMode(*m_ctx.world, e, mode);
    };
    physMod["teleport_character"] = [this](Entity e, const Vec3& pos) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->TeleportCharacter(*m_ctx.world, e, pos);
    };
    physMod["apply_character_knockback"] = [this](Entity e, const Vec3& vel) {
        return (m_ctx.physics && m_ctx.world) && m_ctx.physics->ApplyCharacterKnockback(*m_ctx.world, e, vel);
    };
    physMod["get_character_fall_distance"] = [this](Entity e) {
        if (!m_ctx.world) return 0.0f;
        const auto* cc = m_ctx.world->GetComponent<CharacterControllerComponent>(e);
        return cc ? cc->fallDistance : 0.0f;
    };
    physMod["reset_character_fall_distance"] = [this](Entity e) {
        if (m_ctx.world) {
            if (auto* cc = m_ctx.world->GetComponent<CharacterControllerComponent>(e)) cc->fallDistance = 0.0f;
        }
    };
    physMod["set_character_sneak_edge_clamp"] = [this](Entity e, bool enabled) {
        if (m_ctx.world) {
            if (auto* cc = m_ctx.world->GetComponent<CharacterControllerComponent>(e)) cc->sneakEdgeClamp = enabled;
        }
    };
    physMod["overlap_box"] = [this](const Vec3& center, const Vec3& halfExtents, sol::optional<int> mask) {
        return m_ctx.physics ? m_ctx.physics->OverlapBox(center, halfExtents, Quat(1,0,0,0), static_cast<std::uint16_t>(mask.value_or(0xFFFF))) : std::vector<Entity>{};
    };
    physMod["overlap_cone"] = [this](const Vec3& origin, const Vec3& fwd, float radius, float halfAngleDeg, sol::optional<Entity> ignore) {
        return m_ctx.physics ? m_ctx.physics->OverlapCone(origin, fwd, radius, halfAngleDeg, 0xFFFF, ignore.value_or(Entity::Null())) : std::vector<Entity>{};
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
    audioMod["play_music"] = [this](const std::string& clip, sol::optional<float> vol, sol::optional<float> fadeIn, sol::optional<bool> loop) {
        return m_ctx.audio && m_ctx.audio->PlayMusic(clip, vol.value_or(0.8f), fadeIn.value_or(0.5f), loop.value_or(true));
    };
    audioMod["crossfade_music"] = [this](const std::string& clip, sol::optional<float> fadeSec, sol::optional<float> vol) {
        return m_ctx.audio && m_ctx.audio->CrossFadeMusic(clip, fadeSec.value_or(1.2f), vol.value_or(0.8f));
    };
    audioMod["stop_music"] = [this](sol::optional<float> fadeOut) {
        if (m_ctx.audio) m_ctx.audio->StopMusic(fadeOut.value_or(0.5f));
    };
    audioMod["set_master_volume"] = [this](float v) { if (m_ctx.audio) m_ctx.audio->SetMasterVolume(v); };
    audioMod["get_master_volume"] = [this]() { return m_ctx.audio ? m_ctx.audio->GetMasterVolume() : 1.0f; };
    audioMod["set_bus_volume"] = [this](AudioBus b, float v) { if (m_ctx.audio) m_ctx.audio->SetBusVolume(b, v); };
    audioMod["get_bus_volume"] = [this](AudioBus b) { return m_ctx.audio ? m_ctx.audio->GetBusVolume(b) : 1.0f; };

    auto inputMod = lua.create_named_table("Input");
    inputMod["is_key_down"] = [this](int key) { return m_ctx.input && m_ctx.input->IsKeyDown(key); };
    inputMod["is_key_pressed"] = [this](int key) { return m_ctx.input && m_ctx.input->IsKeyPressed(key); };
    inputMod["is_key_released"] = [this](int key) { return m_ctx.input && m_ctx.input->IsKeyReleased(key); };
    inputMod["is_mouse_down"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMouseDown(btn); };
    inputMod["is_mouse_pressed"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMousePressed(btn); };
    inputMod["is_mouse_released"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsMouseReleased(btn); };
    inputMod["get_mouse_position"] = [this]() { return m_ctx.input ? m_ctx.input->GetMousePosition() : Vec2(0.0f); };
    inputMod["get_mouse_delta"] = [this]() { return m_ctx.input ? m_ctx.input->GetMouseDelta() : Vec2(0.0f); };
    inputMod["get_scroll_delta"] = [this]() { return m_ctx.input ? m_ctx.input->GetScrollDelta() : Vec2(0.0f); };
    inputMod["get_text_input"] = [this]() { return m_ctx.input ? m_ctx.input->GetTextInputUtf8() : std::string{}; };
    inputMod["is_gamepad_connected"] = [this]() { return m_ctx.input && m_ctx.input->IsGamepadConnected(); };
    inputMod["is_gamepad_button_down"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsGamepadButtonDown(btn); };
    inputMod["is_gamepad_button_pressed"] = [this](int btn) { return m_ctx.input && m_ctx.input->IsGamepadButtonPressed(btn); };
    inputMod["get_gamepad_axis"] = [this](int axis, sol::optional<float> dz) {
        return m_ctx.input ? m_ctx.input->GetGamepadAxis(axis, dz.value_or(0.08f)) : 0.0f;
    };
    inputMod["bind_action_key"] = [this](const std::string& act, int key) { if (m_ctx.input) m_ctx.input->BindActionKey(act, key); };
    inputMod["bind_action_mouse"] = [this](const std::string& act, int btn) { if (m_ctx.input) m_ctx.input->BindActionMouse(act, btn); };
    inputMod["is_action_down"] = [this](const std::string& act) { return m_ctx.input && m_ctx.input->IsActionDown(act); };
    inputMod["is_action_pressed"] = [this](const std::string& act) { return m_ctx.input && m_ctx.input->IsActionPressed(act); };
    inputMod["is_action_released"] = [this](const std::string& act) { return m_ctx.input && m_ctx.input->IsActionReleased(act); };
    inputMod["get_window_size"] = [this]() {
        if (m_ctx.window) return Vec2(static_cast<float>(m_ctx.window->GetWidth()), static_cast<float>(m_ctx.window->GetHeight()));
        if (m_ctx.renderer) return Vec2(static_cast<float>(m_ctx.renderer->GetStats().viewportWidth), static_cast<float>(m_ctx.renderer->GetStats().viewportHeight));
        return Vec2(1280.0f, 720.0f);
    };
    inputMod["set_cursor_locked"] = [this](bool locked) { if (m_ctx.window) m_ctx.window->SetCursorLocked(locked); };
    inputMod["is_cursor_locked"] = [this]() { return m_ctx.window && m_ctx.window->IsCursorLocked(); };

    auto keyMod = lua.create_named_table("Key");
    keyMod["Space"] = static_cast<int>(KeyCode::Space);
    for (int i = 0; i <= 9; ++i) keyMod["Num" + std::to_string(i)] = static_cast<int>(KeyCode::Num0) + i;
    for (char c = 'A'; c <= 'Z'; ++c) keyMod[std::string(1, c)] = static_cast<int>(c);
    for (int i = 1; i <= 12; ++i) keyMod["F" + std::to_string(i)] = static_cast<int>(KeyCode::F1) + (i - 1);
    keyMod["Tab"] = static_cast<int>(KeyCode::Tab);
    keyMod["Enter"] = static_cast<int>(KeyCode::Enter);
    keyMod["Backspace"] = static_cast<int>(KeyCode::Backspace);
    keyMod["Delete"] = static_cast<int>(KeyCode::Delete);
    keyMod["Left"] = static_cast<int>(KeyCode::Left);
    keyMod["Right"] = static_cast<int>(KeyCode::Right);
    keyMod["Up"] = static_cast<int>(KeyCode::Up);
    keyMod["Down"] = static_cast<int>(KeyCode::Down);
    keyMod["Escape"] = static_cast<int>(KeyCode::Escape);
    keyMod["LeftShift"] = static_cast<int>(KeyCode::LeftShift);
    keyMod["LeftCtrl"] = static_cast<int>(KeyCode::LeftCtrl);
    keyMod["LeftAlt"] = static_cast<int>(KeyCode::LeftAlt);

    auto mouseMod = lua.create_named_table("Mouse");
    mouseMod["Left"] = 0;
    mouseMod["Right"] = 1;
    mouseMod["Middle"] = 2;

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
        const Vec3 rawRight = Mat3(worldMat) * Vec3(1.0f, 0.0f, 0.0f);
        const Vec3 rawUp    = Mat3(worldMat) * Vec3(0.0f, 1.0f, 0.0f);
        const Vec3 rawFwd   = Mat3(worldMat) * Vec3(0.0f, 0.0f, -1.0f);
        const Vec3 camRight = glm::length2(rawRight) > 1e-8f ? glm::normalize(rawRight) : Vec3(1.0f, 0.0f, 0.0f);
        const Vec3 camUp    = glm::length2(rawUp)    > 1e-8f ? glm::normalize(rawUp)    : Vec3(0.0f, 1.0f, 0.0f);
        const Vec3 camFwd   = glm::length2(rawFwd)   > 1e-8f ? glm::normalize(rawFwd)   : Vec3(0.0f, 0.0f, -1.0f);

        if (cam->projectionType == ProjectionType::Orthographic) {
            const float halfH = cam->orthoSize * 0.5f;
            const float halfW = halfH * aspect;
            tbl["origin"] = camPos + camRight * (ndcX * halfW) + camUp * (ndcY * halfH);
            tbl["direction"] = camFwd;
        } else {
            const float tanHalfFov = std::tan(glm::radians(cam->fovDegrees) * 0.5f);
            const Vec3 rawRay = camFwd + camRight * (ndcX * tanHalfFov * aspect) + camUp * (ndcY * tanHalfFov);
            tbl["origin"] = camPos;
            tbl["direction"] = glm::length2(rawRay) > 1e-8f ? glm::normalize(rawRay) : camFwd;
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
    rMod["set_sky_atmosphere"] = [this](SkyMode mode, float timeOfDay, const Vec3& sunDir, float skyLightMult) {
        if (!m_ctx.renderer) return;
        auto& s = m_ctx.renderer->GetSettings();
        s.skyMode = mode;
        s.skyTimeOfDay = timeOfDay;
        s.sunDirection = sunDir;
        s.skyLightMultiplier = skyLightMult;
        if (m_ctx.voxels) m_ctx.voxels->SetSkyLightMultiplier(skyLightMult);
    };
    rMod["set_ssao_quality"] = [this](bool halfRes, int sampleCount) {
        if (!m_ctx.renderer) return;
        auto& s = m_ctx.renderer->GetSettings();
        s.ssaoHalfResolution = halfRes;
        s.ssaoSampleCount = std::clamp(sampleCount, 8, 32);
    };
    rMod["get_stats"] = [this]() -> sol::table {
        sol::table t = m_impl->lua.create_table();
        if (!m_ctx.renderer) return t;
        const auto& st = m_ctx.renderer->GetStats();
        t["draw_calls"] = st.drawCalls;
        t["shadow_draw_calls"] = st.shadowDrawCalls;
        t["depth_draw_calls"] = st.depthDrawCalls;
        t["ssao_draw_calls"] = st.ssaoDrawCalls;
        t["main_draw_calls"] = st.mainDrawCalls;
        t["skinned_draw_calls"] = st.skinnedDrawCalls;
        t["skinned_meshes"] = st.skinnedMeshCount;
        t["auto_instanced_draws"] = st.autoInstancedDrawCalls;
        t["triangles"] = st.triangleCount;
        t["visible_meshes"] = st.visibleMeshCount;
        t["lights"] = st.lightCount;
        t["gpu_uploads"] = st.gpuUploadsThisFrame;
        t["ssbo_upload_bytes"] = st.ssboUploadBytesThisFrame;
        t["retired_resources"] = st.pendingRetiredResources;
        t["cpu_render_ms"] = st.cpuRenderMs;
        return t;
    };
    rMod["set_csm_splits"] = [this](const Vec4& splits, sol::optional<float> biasScale) {
        if (!m_ctx.renderer) return;
        m_ctx.renderer->GetSettings().csmSplitDistances = splits;
        if (biasScale.has_value()) m_ctx.renderer->GetSettings().csmBiasScale = *biasScale;
    };
    rMod["set_color_grading"] = [this](float saturation, float contrast) {
        if (!m_ctx.renderer) return;
        m_ctx.renderer->GetSettings().saturation = saturation;
        m_ctx.renderer->GetSettings().contrast = contrast;
    };
    rMod["set_wind"] = [this](const Vec2& dir) {
        if (m_ctx.renderer) m_ctx.renderer->GetSettings().windDirection = dir;
    };
    rMod["set_ibl_intensity"] = [this](float v) {
        if (m_ctx.renderer) m_ctx.renderer->GetSettings().iblIntensity = v;
    };
    rMod["set_sky_palette"] = [this](const Vec3& zenith, const Vec3& horizon, const Vec3& ground,
                                     const Vec3& sunCol, float cloudCov, float cloudSpeed, float starInt) {
        if (!m_ctx.renderer) return;
        auto& s = m_ctx.renderer->GetSettings();
        s.skyZenithColor = zenith;
        s.skyHorizonColor = horizon;
        s.skyGroundColor = ground;
        s.sunColor = sunCol;
        s.cloudCoverage = cloudCov;
        s.cloudSpeed = cloudSpeed;
        s.starIntensity = starInt;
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
        m_ctx.voxels->RecomputeLightingForChunk(cx, cz);
    };
    voxMod["recompute_chunk_lighting"] = [this](int cx, int cz) {
        if (m_ctx.voxels) m_ctx.voxels->RecomputeLightingForChunk(cx, cz);
    };
    voxMod["begin_bulk_edit"] = [this]() {
        if (m_ctx.voxels) m_ctx.voxels->BeginBulkEdit();
    };
    voxMod["end_bulk_edit"] = [this](sol::optional<bool> relightAll) {
        if (m_ctx.voxels) m_ctx.voxels->EndBulkEdit(relightAll.value_or(true));
    };
    voxMod["fill_column"] = [this](int wx, int wz, int yMin, int yMax, int id) {
        return m_ctx.voxels && m_ctx.voxels->FillColumn(wx, wz, yMin, yMax, static_cast<BlockId>(id));
    };
    voxMod["get_top_solid"] = [this](int wx, int wz) {
        return m_ctx.voxels ? m_ctx.voxels->GetTopSolidY(wx, wz) : -1;
    };
    voxMod["update_streaming"] = [this](const Vec3& pos, int loadR, int unloadR, sol::optional<std::uint32_t> seed, sol::optional<int> maxNewChunks, sol::optional<bool> strictCircle) {
        if (m_ctx.voxels) m_ctx.voxels->UpdateStreaming(pos, loadR, unloadR, seed.value_or(1337u), m_ctx.world, maxNewChunks.value_or(0), strictCircle.value_or(false));
    };
    voxMod["update_streaming_async"] = [this](const Vec3& pos, int loadR, int unloadR, sol::optional<std::uint32_t> seed, sol::optional<int> maxCommitPerFrame, sol::optional<bool> strictCircle) {
        if (m_ctx.voxels) m_ctx.voxels->UpdateStreamingAsync(pos, loadR, unloadR, seed.value_or(1337u), m_ctx.world, maxCommitPerFrame.value_or(1), strictCircle.value_or(false));
    };
    voxMod["set_terrain_profile"] = [this](sol::table tbl) {
        if (!m_ctx.voxels) return;
        VoxelTerrainProfile p;
        p.enabled = true;
        p.seaLevel = tbl.get_or("sea_level", 36);
        p.baseHeight = tbl.get_or("base_height", 40.0f);
        p.hillAmp = tbl.get_or("hill_amp", 14.0f);
        p.ridgeAmp = tbl.get_or("ridge_amp", 48.0f);
        p.glacierStartZ = tbl.get_or("glacier_start_z", -18.0f);
        p.spawnClearX = tbl.get_or("spawn_clear_x", 0);
        p.spawnClearZ = tbl.get_or("spawn_clear_z", 12);
        p.spawnClearY = tbl.get_or("spawn_clear_y", 41);
        p.spawnClearRadius = tbl.get_or("spawn_clear_radius", 3);
        auto getBid = [&](const char* k, BlockId def) {
            return static_cast<BlockId>(tbl.get_or(k, static_cast<int>(def)));
        };
        p.bedrock = getBid("bedrock", 32);
        p.stone = getBid("stone", 3);
        p.dirt = getBid("dirt", 2);
        p.grass = getBid("grass", 1);
        p.sand = getBid("sand", 7);
        p.water = getBid("water", 8);
        p.lava = getBid("lava", 13);
        p.obsidian = getBid("obsidian", 14);
        p.coalOre = getBid("coal_ore", 10);
        p.ironOre = getBid("iron_ore", 11);
        p.oakLog = getBid("oak_log", 5);
        p.oakLeaves = getBid("oak_leaves", 6);
        p.spruceLeaves = getBid("spruce_leaves", 31);
        p.tallGrass = getBid("tall_grass", 19);
        p.redFlower = getBid("red_flower", 25);
        p.yellowFlower = getBid("yellow_flower", 26);
        p.snowLayer = getBid("snow_layer", 24);
        p.snowBlock = getBid("snow_block", 29);
        p.glacierIce = getBid("glacier_ice", 27);
        p.blueIce = getBid("blue_ice", 28);
        p.torch = getBid("torch", 18);
        m_ctx.voxels->SetTerrainProfile(p);
    };
    voxMod["has_chunk"] = [this](int cx, int cz) {
        return m_ctx.voxels && m_ctx.voxels->HasChunk(cx, cz);
    };
    voxMod["try_restore_chunk"] = [this](int cx, int cz) {
        return m_ctx.voxels && m_ctx.voxels->TryRestoreChunk(cx, cz);
    };
    voxMod["unload_distant_chunks"] = [this](const Vec3& pos, int unloadR) {
        return m_ctx.voxels ? m_ctx.voxels->UnloadDistantChunks(pos, unloadR, m_ctx.world) : 0;
    };
    voxMod["sync_to_world"] = [this](sol::optional<int> maxChunksPerFrame, sol::optional<Vec3> priorityPos) {
        if (m_ctx.voxels && m_ctx.world && m_ctx.assets) {
            const Vec3* pPos = priorityPos.has_value() ? &(*priorityPos) : nullptr;
            m_ctx.voxels->SyncToWorld(*m_ctx.world, *m_ctx.assets, m_ctx.renderer, m_ctx.physics, maxChunksPerFrame.value_or(0), pPos);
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
    voxMod["set_persistence_dir"] = [this](const std::string& dir) {
        if (m_ctx.voxels) m_ctx.voxels->SetPersistenceDirectory(dir);
    };
    voxMod["flush_persistence"] = [this]() {
        if (m_ctx.voxels) m_ctx.voxels->FlushPersistence();
    };
    voxMod["set_block_state"] = [this](int x, int y, int z, int id, int meta) {
        return m_ctx.voxels && m_ctx.voxels->SetBlockState(x, y, z, static_cast<BlockId>(id), static_cast<std::uint16_t>(meta));
    };
    voxMod["get_block_meta"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetBlockMeta(x, y, z)) : 0;
    };
    voxMod["set_block_meta"] = [this](int x, int y, int z, int meta) {
        return m_ctx.voxels && m_ctx.voxels->SetBlockMeta(x, y, z, static_cast<std::uint16_t>(meta));
    };
    voxMod["set_biome"] = [this](int x, int z, int biomeId) {
        if (m_ctx.voxels) m_ctx.voxels->SetBiome(x, z, static_cast<std::uint8_t>(biomeId));
    };
    voxMod["get_biome"] = [this](int x, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetBiome(x, z)) : 0;
    };
    voxMod["set_block_entity"] = [this](int x, int y, int z, const std::string& json) {
        if (m_ctx.voxels) m_ctx.voxels->SetBlockEntityData(x, y, z, json);
    };
    voxMod["get_block_entity"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? m_ctx.voxels->GetBlockEntityData(x, y, z) : std::string{};
    };
    voxMod["set_dimension"] = [this](int dimId) {
        if (m_ctx.voxels) m_ctx.voxels->SetDimension(dimId, m_ctx.world);
    };
    voxMod["get_dimension"] = [this]() {
        return m_ctx.voxels ? m_ctx.voxels->GetDimension() : 0;
    };
    voxMod["set_sky_light_multiplier"] = [this](float mult01) {
        if (m_ctx.voxels) m_ctx.voxels->SetSkyLightMultiplier(mult01);
        if (m_ctx.renderer) m_ctx.renderer->GetSettings().skyLightMultiplier = std::clamp(mult01, 0.05f, 1.0f);
    };
    voxMod["schedule_tick"] = [this](int x, int y, int z, int delayTicks, sol::optional<std::string> tag) {
        if (m_ctx.voxels) m_ctx.voxels->ScheduleBlockTick(IVec3(x, y, z), static_cast<std::uint32_t>(std::max(1, delayTicks)), 0, tag.value_or(""));
    };
    voxMod["step_tick"] = [this](sol::optional<int> randomPerSec) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->StepSimulationTick(static_cast<std::uint32_t>(randomPerSec.value_or(3))).currentTick) : 0;
    };
    voxMod["step_fluid"] = [this](int x, int y, int z) {
        return m_ctx.voxels && m_ctx.voxels->StepFluidAt(x, y, z);
    };
    voxMod["update_redstone"] = [this](int x, int y, int z) {
        if (m_ctx.voxels) m_ctx.voxels->UpdateRedstoneNetwork(x, y, z);
    };
    voxMod["get_redstone_power"] = [this](int x, int y, int z) {
        return m_ctx.voxels ? static_cast<int>(m_ctx.voxels->GetRedstonePower(x, y, z)) : 0;
    };
    voxMod["recompute_lighting"] = [this]() {
        if (m_ctx.voxels) m_ctx.voxels->RecomputeAllLighting();
    };
    voxMod["set_realistic_water"] = [this](bool enabled) {
        if (m_ctx.voxels) m_ctx.voxels->SetRealisticWater(enabled);
    };
    voxMod["set_atlas_pbr"] = [this](const std::string& normalTex, sol::optional<float> rough, sol::optional<float> normalScale) {
        if (m_ctx.voxels) {
            m_ctx.voxels->SetAtlasPbr(normalTex, rough.value_or(0.88f), normalScale.value_or(0.85f));
        }
    };
    voxMod["set_foliage_tints"] = [this](const Vec3& grassRgb, const Vec3& leavesRgb) {
        if (m_ctx.voxels) m_ctx.voxels->SetFoliageTints(grassRgb, leavesRgb);
        if (m_ctx.renderer) {
            m_ctx.renderer->GetSettings().voxelGrassTint = grassRgb;
            m_ctx.renderer->GetSettings().voxelLeavesTint = leavesRgb;
        }
    };
    voxMod["register_block"] = [this](int id, sol::table tbl) {
        if (!m_ctx.voxels) return;
        BlockDef def;
        def.name = tbl.get_or("name", std::string("Block_") + std::to_string(id));
        def.solid = tbl.get_or("solid", true);
        def.opaque = tbl.get_or("opaque", true);
        def.liquid = tbl.get_or("liquid", false);
        def.cutout = tbl.get_or("cutout", false);
        def.lightEmission = static_cast<std::uint8_t>(std::clamp(tbl.get_or("emission", 0), 0, 15));
        def.hardness = tbl.get_or("hardness", 1.0f);
        def.shape = static_cast<BlockShape>(std::clamp(tbl.get_or("shape", 0), 0, 7));
        def.lightOpacity = static_cast<std::uint8_t>(std::clamp(tbl.get_or("light_opacity", def.opaque ? 15 : 0), 0, 15));
        def.isFluid = tbl.get_or("is_fluid", def.liquid);
        def.fluidViscosity = static_cast<std::uint8_t>(std::clamp(tbl.get_or("viscosity", 1), 1, 2));
        def.tintByBiome = tbl.get_or("tint_by_biome", false);
        if (tbl["tint"].is<Vec4>()) {
            def.tint = tbl["tint"].get<Vec4>();
        }
        if (tbl["tiles"].is<sol::table>()) {
            sol::table tiles = tbl["tiles"];
            for (std::size_t i = 0; i < 6; ++i) {
                if (tiles[i + 1].is<int>()) {
                    def.faceTiles[i] = static_cast<std::uint16_t>(tiles[i + 1].get<int>());
                }
            }
        }
        m_ctx.voxels->RegisterBlock(static_cast<BlockId>(id), std::move(def));
    };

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
        pd.fuseExplodeOnTimeout = true;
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
    uiMod["draw_texture"] = [this](const std::string& tex, const Vec2& pos, const Vec2& size, sol::optional<Vec4> tint, sol::optional<float> rotRad, sol::optional<bool> nearest) {
        if (m_ctx.ui) m_ctx.ui->DrawTexture(tex, pos, size, {0,0}, {1,1}, tint.value_or(Vec4(1.0f)), rotRad.value_or(0.0f), nearest.value_or(false));
    };
    uiMod["draw_texture_uv"] = [this](const std::string& tex, const Vec2& pos, const Vec2& size, const Vec2& uvMin, const Vec2& uvMax,
                                      sol::optional<Vec4> tint, sol::optional<float> rotRad, sol::optional<bool> nearest) {
        if (m_ctx.ui) m_ctx.ui->DrawTexture(tex, pos, size, uvMin, uvMax, tint.value_or(Vec4(1.0f)), rotRad.value_or(0.0f), nearest.value_or(true));
    };
    uiMod["draw_nine_slice"] = [this](const std::string& tex, const Vec2& pos, const Vec2& size, const Vec4& borders, sol::optional<Vec4> tint, sol::optional<bool> nearest) {
        if (m_ctx.ui) m_ctx.ui->DrawNineSlice(tex, pos, size, borders, tint.value_or(Vec4(1.0f)), nearest.value_or(false));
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
    uiMod["load_ttf_font"] = [this](const std::string& fontId, const std::string& fontPath, sol::optional<float> pixelHeight, sol::optional<int> fontIndex) {
        return m_ctx.ui && m_ctx.ui->LoadTrueTypeFont(fontId, fontPath, pixelHeight.value_or(28.0f), fontIndex.value_or(0));
    };
    uiMod["load_system_cjk_font"] = [this](const std::string& fontId, sol::optional<float> pixelHeight) {
        return m_ctx.ui && m_ctx.ui->LoadSystemCjkFont(fontId, pixelHeight.value_or(28.0f));
    };
    uiMod["set_default_font"] = [this](const std::string& fontId) {
        if (m_ctx.ui) m_ctx.ui->SetDefaultFont(fontId);
    };
    uiMod["get_default_font"] = [this]() {
        return m_ctx.ui ? m_ctx.ui->GetDefaultFont() : std::string{};
    };
    uiMod["push_clip_rect"] = [this](const Vec4& xywh) { if (m_ctx.ui) m_ctx.ui->PushClipRect(xywh); };
    uiMod["pop_clip_rect"] = [this]() { if (m_ctx.ui) m_ctx.ui->PopClipRect(); };
    uiMod["hit_test_rect"] = [](const Vec2& pt, const Vec2& pos, const Vec2& size) {
        return UiCanvas::HitTestRect(pt, pos, size);
    };
    uiMod["draw_radial_fill"] = [this](const Vec2& center, float rIn, float rOut, float frac01, float startAngleRad, const Vec4& col) {
        if (m_ctx.ui) m_ctx.ui->DrawRadialFill(center, rIn, rOut, frac01, startAngleRad, col);
    };
    uiMod["draw_circle_outline"] = [this](const Vec2& center, float radius, float thickness, const Vec4& col) {
        if (m_ctx.ui) m_ctx.ui->DrawCircleOutline(center, radius, thickness, col);
    };
    uiMod["world_to_screen"] = [this](const Vec3& worldPos) -> sol::table {
        sol::table res = m_impl->lua.create_table();
        res["visible"] = false;
        res["pos"] = Vec2(0.0f);
        if (!m_ctx.world) return res;
        const Entity camEnt = m_ctx.world->GetPrimaryCamera();
        const auto* cam = m_ctx.world->GetComponent<CameraComponent>(camEnt);
        if (!m_ctx.world->IsAlive(camEnt) || !cam) return res;
        float w = 1280.0f, h = 720.0f;
        if (m_ctx.ui) { w = m_ctx.ui->GetScreenWidth(); h = m_ctx.ui->GetScreenHeight(); }
        const float aspect = std::max(0.01f, w / std::max(1.0f, h));
        const Mat4 camWorld = TransformSystem::ComputeWorldMatrix(*m_ctx.world, camEnt);
        if (std::fabs(glm::determinant(camWorld)) < 1e-6f) return res;
        const Mat4 view = glm::inverse(camWorld);
        const Mat4 proj = (cam->projectionType == ProjectionType::Perspective)
            ? SceneRenderer::BuildVulkanPerspective(cam->fovDegrees, aspect, cam->nearPlane, cam->farPlane)
            : SceneRenderer::BuildVulkanOrtho(-cam->orthoSize * 0.5f * aspect, cam->orthoSize * 0.5f * aspect,
                                              -cam->orthoSize * 0.5f, cam->orthoSize * 0.5f, cam->nearPlane, cam->farPlane);
        Vec2 screenPos(0.0f);
        res["visible"] = UiCanvas::WorldToScreen(worldPos, proj * view, w, h, screenPos);
        res["pos"] = screenPos;
        return res;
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
    netMod["get_local_client_id"] = [this]() { return m_ctx.net ? m_ctx.net->GetLocalClientId() : 0u; };
    netMod["get_peer_rtt_ms"] = [this](sol::optional<std::uint32_t> cid) {
        return m_ctx.net ? m_ctx.net->GetPeerRttMs(cid.value_or(0u)) : 0.0f;
    };
    netMod["send_to_client"] = [this](std::uint32_t clientId, int ch, const std::string& msg) {
        if (!m_ctx.net) return false;
        const NetChannel channel = (ch == 1) ? NetChannel::ReliableOrdered : NetChannel::UnreliableSequenced;
        return m_ctx.net->SendToClient(clientId, channel, reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    };
    netMod["drain_events"] = [this](sol::this_state ts) {
        sol::state_view lv(ts);
        sol::table arr = lv.create_table();
        if (!m_ctx.net) return arr;
        const auto events = m_ctx.net->DrainEvents();
        int idx = 1;
        for (const auto& ev : events) {
            sol::table item = lv.create_table();
            item["type"] = static_cast<int>(ev.type);
            item["peer_id"] = ev.peerId;
            item["channel"] = static_cast<int>(ev.channel);
            item["payload"] = ev.payload.empty()
                ? std::string()
                : std::string(reinterpret_cast<const char*>(ev.payload.data()), ev.payload.size());
            arr[idx++] = item;
        }
        return arr;
    };

    // -------------------------------------------------------------------------
    // 7. Navigation / AI / Combat / Inventory / Quest / Save / Streamer / CameraRig
    // -------------------------------------------------------------------------
    auto navMod = lua.create_named_table("Navigation");
    navMod["find_voxel_path"] = [this](const Vec3& start, const Vec3& goal, sol::optional<VoxelMoveMode> mode) {
        if (!m_ctx.voxels) return std::vector<Vec3>{};
        VoxelPathParams vp;
        vp.mode = mode.value_or(VoxelMoveMode::Walk);
        return NavigationSystem::FindVoxelPath(
            *m_ctx.voxels,
            IVec3(static_cast<int>(std::floor(start.x)), static_cast<int>(std::floor(start.y)), static_cast<int>(std::floor(start.z))),
            IVec3(static_cast<int>(std::floor(goal.x)), static_cast<int>(std::floor(goal.y)), static_cast<int>(std::floor(goal.z))),
            vp
        );
    };
    navMod["set_agent_path"] = [this](Entity e, sol::table waypoints, sol::optional<float> speed) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return false;
        auto& nav = m_ctx.world->GetOrAddComponent<NavAgentComponent>(e);
        nav.waypoints.clear();
        for (std::size_t i = 1; i <= waypoints.size(); ++i) {
            if (waypoints[i].is<Vec3>()) nav.waypoints.push_back(waypoints[i].get<Vec3>());
        }
        nav.currentWaypoint = 0;
        nav.hasPath = !nav.waypoints.empty();
        if (speed.has_value()) nav.moveSpeed = *speed;
        return nav.hasPath;
    };
    navMod["set_nav_target"] = [this](Entity e, const Vec3& targetPos, sol::optional<float> speed) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return false;
        auto& nav = m_ctx.world->GetOrAddComponent<NavAgentComponent>(e);
        if (speed.has_value()) nav.moveSpeed = *speed;
        nav.autoMove = true;
        nav.waypoints.clear();
        if (m_ctx.voxels && m_ctx.voxels->GetChunkCount() > 0) {
            Vec3 curPos(0.0f);
            if (const auto* tf = m_ctx.world->GetComponent<TransformComponent>(e)) {
                curPos = tf->dirty ? Vec3(TransformSystem::ComputeWorldMatrix(*m_ctx.world, e)[3]) : tf->GetWorldPosition();
            }
            const glm::dvec3 off = m_ctx.voxels->GetWorldOriginOffsetD();
            const IVec3 sCell(
                static_cast<int>(std::floor(static_cast<double>(curPos.x) + off.x)),
                static_cast<int>(std::floor(static_cast<double>(curPos.y) + off.y)),
                static_cast<int>(std::floor(static_cast<double>(curPos.z) + off.z))
            );
            const IVec3 gCell(
                static_cast<int>(std::floor(static_cast<double>(targetPos.x) + off.x)),
                static_cast<int>(std::floor(static_cast<double>(targetPos.y) + off.y)),
                static_cast<int>(std::floor(static_cast<double>(targetPos.z) + off.z))
            );
            nav.waypoints = NavigationSystem::FindVoxelPath(*m_ctx.voxels, sCell, gCell);
        }
        if (nav.waypoints.empty()) {
            nav.waypoints.push_back(targetPos);
        }
        nav.currentWaypoint = 0;
        nav.hasPath = !nav.waypoints.empty();
        nav.pathPending = false;
        return nav.hasPath;
    };
    navMod["stop_agent"] = [this](Entity e) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return;
        if (m_ctx.navigation) m_ctx.navigation->CancelPathRequest(e);
        if (auto* nav = m_ctx.world->GetComponent<NavAgentComponent>(e)) {
            nav->waypoints.clear();
            nav->currentWaypoint = 0;
            nav->hasPath = false;
            nav->pathPending = false;
            nav->currentVelocity = Vec3(0.0f);
        }
    };

    auto aiMod = lua.create_named_table("AI");
    aiMod["register_schedule"] = [this](const std::string& role, float start01, float end01, const std::string& activity) {
        if (m_ctx.ai) m_ctx.ai->AppendScheduleEntry(role, {start01, end01, activity});
    };
    aiMod["query_schedule"] = [this](const std::string& role, float time01) {
        return m_ctx.ai ? m_ctx.ai->QueryScheduleActivity(role, time01) : std::string{};
    };
    aiMod["set_bb_string"] = [this](Entity e, const std::string& key, const std::string& val) {
        if (m_ctx.ai && m_ctx.world && m_ctx.world->IsAlive(e)) m_ctx.ai->GetBlackboard(e).Set<std::string>(key, val);
    };
    aiMod["set_bb_number"] = [this](Entity e, const std::string& key, float val) {
        if (m_ctx.ai && m_ctx.world && m_ctx.world->IsAlive(e)) m_ctx.ai->GetBlackboard(e).Set<float>(key, val);
    };
    aiMod["get_bb_string"] = [this](Entity e, const std::string& key, sol::optional<std::string> fallback) {
        if (!m_ctx.ai || !m_ctx.world || !m_ctx.world->IsAlive(e)) return fallback.value_or(std::string{});
        return m_ctx.ai->GetBlackboard(e).Get<std::string>(key, fallback.value_or(std::string{}));
    };
    aiMod["get_bb_number"] = [this](Entity e, const std::string& key, sol::optional<float> fallback) {
        if (!m_ctx.ai || !m_ctx.world || !m_ctx.world->IsAlive(e)) return fallback.value_or(0.0f);
        return m_ctx.ai->GetBlackboard(e).Get<float>(key, fallback.value_or(0.0f));
    };
    aiMod["get_primary_target"] = [this](Entity e) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return Entity::Null();
        const auto* ai = m_ctx.world->GetComponent<AiPerceptionComponent>(e);
        return ai ? ai->primaryTarget : Entity::Null();
    };
    aiMod["add_threat"] = [this](Entity e, Entity target, float amount) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return;
        if (auto* ai = m_ctx.world->GetComponent<AiPerceptionComponent>(e)) ai->AddThreat(target, amount);
    };

    auto combatMod = lua.create_named_table("Combat");
    combatMod["register_reaction"] = [this](const std::string& name, const std::string& aura, const std::string& trigger,
                                            float mult, float bonusDmg, sol::optional<float> icd) {
        if (!m_ctx.combat) return;
        TagReactionDef def;
        def.name = name; def.auraTag = aura; def.triggerTag = trigger;
        def.damageMultiplier = mult; def.bonusFlatDamage = bonusDmg;
        def.icdSeconds = icd.value_or(0.5f);
        m_ctx.combat->RegisterReaction(std::move(def));
    };
    combatMod["apply_damage"] = [this](Entity target, Entity attacker, float dmg, sol::optional<std::string> elem, sol::optional<Vec3> kb) -> sol::table {
        sol::table t = m_impl->lua.create_table();
        if (!m_ctx.combat || !m_ctx.world) return t;
        DamageRequest req;
        req.target = target; req.attacker = attacker; req.rawDamage = dmg;
        req.elementTag = elem.value_or("Physical");
        req.knockbackImpulse = kb.value_or(Vec3(0.0f));
        const DamageEvent ev = m_ctx.combat->ApplyDamage(*m_ctx.world, req, m_ctx.physics, m_ctx.eventBus);
        t["final_damage"] = ev.finalDamage;
        t["is_crit"] = ev.isCrit;
        t["killed"] = ev.killed;
        t["reaction"] = ev.reactionTriggered;
        return t;
    };
    combatMod["apply_status"] = [this](Entity target, const std::string& id, const std::string& tag, float dur, sol::optional<float> tickDmg, sol::optional<float> tickInt) {
        if (!m_ctx.combat || !m_ctx.world) return std::string{};
        StatusEffectInstance ef;
        ef.id = id; ef.tag = tag; ef.duration = dur; ef.remaining = dur;
        ef.tickDamage = tickDmg.value_or(0.0f); ef.tickInterval = tickInt.value_or(0.0f);
        return m_ctx.combat->ApplyStatusEffect(*m_ctx.world, target, ef, m_ctx.eventBus);
    };

    auto invMod = lua.create_named_table("Inventory");
    invMod["register_item"] = [this](const std::string& id, const std::string& displayName, sol::optional<int> maxStack) {
        if (!m_ctx.inventory) return;
        ItemDef d; d.id = id; d.displayName = displayName; d.maxStack = maxStack.value_or(64);
        m_ctx.inventory->RegisterItem(std::move(d));
    };
    invMod["add_item"] = [this](Entity e, const std::string& itemId, int count) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return count;
        auto& inv = m_ctx.world->GetOrAddComponent<InventoryComponent>(e);
        if (inv.slots.empty()) inv.Resize(36);
        const ItemDef* def = m_ctx.inventory ? m_ctx.inventory->GetItemDef(itemId) : nullptr;
        return inv.AddItem(ItemStack{itemId, count, def ? def->maxDurability : 0, {}}, def ? def->maxStack : 64);
    };
    invMod["remove_item"] = [this](Entity e, const std::string& itemId, int count) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return false;
        auto* inv = m_ctx.world->GetComponent<InventoryComponent>(e);
        return inv && inv->RemoveItem(itemId, count);
    };
    invMod["count_item"] = [this](Entity e, const std::string& itemId) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(e)) return 0;
        const auto* inv = m_ctx.world->GetComponent<InventoryComponent>(e);
        return inv ? inv->CountItem(itemId) : 0;
    };
    invMod["craft"] = [this](Entity e, const std::string& recipeId) {
        if (!m_ctx.inventory || !m_ctx.world || !m_ctx.world->IsAlive(e)) return false;
        auto* inv = m_ctx.world->GetComponent<InventoryComponent>(e);
        return inv && m_ctx.inventory->CraftInInventory(recipeId, *inv);
    };

    auto questMod = lua.create_named_table("Quest");
    questMod["register_quest"] = [this](const std::string& id, const std::string& title, const std::string& objId, int reqCount) {
        if (!m_ctx.quests) return;
        QuestDef q; q.id = id; q.title = title; q.state = QuestState::Available;
        q.objectives.push_back({objId, title, 0, std::max(1, reqCount), false});
        m_ctx.quests->RegisterQuest(std::move(q));
    };
    questMod["start_quest"] = [this](const std::string& id) { return m_ctx.quests && m_ctx.quests->StartQuest(id); };
    questMod["update_objective"] = [this](const std::string& qid, const std::string& oid, sol::optional<int> add) {
        return m_ctx.quests && m_ctx.quests->UpdateObjective(qid, oid, add.value_or(1));
    };
    questMod["get_state"] = [this](const std::string& id) {
        return m_ctx.quests ? m_ctx.quests->GetQuestState(id) : QuestState::Locked;
    };

    auto saveMod = lua.create_named_table("Save");
    saveMod["save_world_slot"] = [this](const std::string& path) {
        return m_ctx.world && SaveSystem::SaveJson(path, 1u, SceneSerializer::SerializeWorld(*m_ctx.world)).ok;
    };
    saveMod["load_world_slot"] = [this](const std::string& path) {
        if (!m_ctx.world) return false;
        std::uint32_t ver = 0;
        nlohmann::json j;
        if (!SaveSystem::LoadJson(path, ver, j).ok) return false;
        ResetInstances();
        return SceneSerializer::DeserializeWorld(*m_ctx.world, j).ok;
    };
    saveMod["save_json"] = [this](const std::string& path, sol::optional<sol::object> valOpt) -> bool {
        if (!valOpt.has_value() || *valOpt == sol::lua_nil) {
            return m_ctx.world && SaveSystem::SaveJson(path, 1u, SceneSerializer::SerializeWorld(*m_ctx.world)).ok;
        }
        std::function<nlohmann::json(const sol::object&, int)> toJson = [&](const sol::object& obj, int depth) -> nlohmann::json {
            if (depth > 16 || !obj.valid() || obj == sol::lua_nil) return nullptr;
            switch (obj.get_type()) {
                case sol::type::boolean: return obj.as<bool>();
                case sol::type::number: return obj.as<double>();
                case sol::type::string: return obj.as<std::string>();
                case sol::type::table: {
                    sol::table tbl = obj.as<sol::table>();
                    const std::size_t n = tbl.size();
                    bool isArray = (n > 0);
                    if (isArray) {
                        for (const auto& kv : tbl) {
                            if (!kv.first.is<lua_Integer>()) { isArray = false; break; }
                            const lua_Integer idx = kv.first.as<lua_Integer>();
                            if (idx < 1 || idx > static_cast<lua_Integer>(n)) { isArray = false; break; }
                        }
                    }
                    if (isArray) {
                        nlohmann::json arr = nlohmann::json::array();
                        for (std::size_t i = 1; i <= n; ++i) arr.push_back(toJson(tbl[i], depth + 1));
                        return arr;
                    }
                    nlohmann::json objJson = nlohmann::json::object();
                    for (const auto& kv : tbl) {
                        if (kv.first.is<std::string>()) objJson[kv.first.as<std::string>()] = toJson(kv.second, depth + 1);
                    }
                    return objJson;
                }
                default: return nullptr;
            }
        };
        const sol::object& val = *valOpt;
        nlohmann::json doc;
        if (val.is<std::string>()) {
            try {
                doc = nlohmann::json::parse(val.as<std::string>());
            } catch (...) {
                doc = val.as<std::string>();
            }
        } else {
            doc = toJson(val, 0);
        }
        return SaveSystem::SaveJson(path, 1u, doc).ok;
    };
    saveMod["load_json"] = [this](const std::string& path) -> sol::object {
        std::uint32_t ver = 0;
        nlohmann::json doc;
        if (!SaveSystem::LoadJson(path, ver, doc).ok) return sol::make_object(m_impl->lua, sol::lua_nil);
        std::function<sol::object(const nlohmann::json&)> toLua = [&](const nlohmann::json& v) -> sol::object {
            if (v.is_null()) return sol::make_object(m_impl->lua, sol::lua_nil);
            if (v.is_boolean()) return sol::make_object(m_impl->lua, v.get<bool>());
            if (v.is_number()) return sol::make_object(m_impl->lua, v.get<double>());
            if (v.is_string()) return sol::make_object(m_impl->lua, v.get<std::string>());
            if (v.is_array()) {
                sol::table arr = m_impl->lua.create_table();
                int idx = 1;
                for (const auto& el : v) arr[idx++] = toLua(el);
                return arr;
            }
            if (v.is_object()) {
                sol::table objTbl = m_impl->lua.create_table();
                for (const auto& [k, el] : v.items()) objTbl[k] = toLua(el);
                return objTbl;
            }
            return sol::make_object(m_impl->lua, sol::lua_nil);
        };
        return toLua(doc);
    };
    saveMod["save_voxel_region"] = [this](const std::string& path, int minCx, int minCz, int maxCx, int maxCz) {
        if (!m_ctx.voxels) return false;
        std::vector<IVec2> coords;
        for (int cz = minCz; cz <= maxCz; ++cz) {
            for (int cx = minCx; cx <= maxCx; ++cx) coords.emplace_back(cx, cz);
        }
        return SaveSystem::SaveVoxelRegion(*m_ctx.voxels, coords, path).ok;
    };
    saveMod["load_voxel_region"] = [this](const std::string& path) {
        return m_ctx.voxels && SaveSystem::LoadVoxelRegion(*m_ctx.voxels, path).ok;
    };

    auto streamMod = lua.create_named_table("Streamer");
    streamMod["configure"] = [this](float cellSize, int loadR, int unloadR, sol::optional<int> maxPerFrame) {
        if (m_ctx.streamer) m_ctx.streamer->Configure(cellSize, loadR, unloadR, maxPerFrame.value_or(2));
    };
    streamMod["shift_origin"] = [this](const Vec3& delta) {
        if (m_ctx.streamer && m_ctx.world) {
            WorldShiftTargets targets;
            targets.voxels = m_ctx.voxels;
            targets.ai = m_ctx.ai;
            targets.navigation = m_ctx.navigation;
            targets.ballistics = m_ctx.ballistics;
            targets.particles = m_ctx.particles;
            targets.renderer = m_ctx.renderer;
            m_ctx.streamer->ShiftWorldOrigin(*m_ctx.world, delta, m_ctx.physics, &targets);
        }
    };
    streamMod["get_origin_offset"] = [this]() {
        if (!m_ctx.streamer) return Vec3(0.0f);
        const glm::dvec3 o = m_ctx.streamer->GetWorldOriginOffset();
        return Vec3(static_cast<float>(o.x), static_cast<float>(o.y), static_cast<float>(o.z));
    };
    streamMod["set_persistence_dir"] = [this](const std::string& dir) {
        if (m_ctx.streamer) m_ctx.streamer->SetPersistenceDirectory(dir);
    };
    streamMod["flush_persistence"] = [this]() {
        if (m_ctx.streamer) m_ctx.streamer->FlushPersistence(m_ctx.world);
    };
    streamMod["is_cell_loaded"] = [this](int cx, int cz) {
        return m_ctx.streamer ? m_ctx.streamer->IsCellLoaded(cx, cz) : false;
    };
    streamMod["bind_prefab"] = [this](int cx, int cz, const std::string& prefabPath) {
        if (m_ctx.streamer) m_ctx.streamer->BindCellPrefab(cx, cz, prefabPath);
    };
    streamMod["get_loaded_count"] = [this]() {
        return m_ctx.streamer ? m_ctx.streamer->GetLoadedCellCount() : 0u;
    };
    streamMod["loaded_count"] = [this]() {
        return m_ctx.streamer ? m_ctx.streamer->GetLoadedCellCount() : 0u;
    };

    auto rigMod = lua.create_named_table("CameraRig");
    rigMod["configure"] = [this](Entity cam, Entity target, CameraRigMode mode, float armLen, const Vec3& pivotOffset) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(cam)) return;
        auto& rig = m_ctx.world->GetOrAddComponent<CameraRigComponent>(cam);
        rig.targetEntity = target;
        rig.mode = mode;
        rig.armLength = armLen;
        rig.pivotOffset = pivotOffset;
    };
    rigMod["set_angles"] = [this](Entity cam, float yawDeg, float pitchDeg) {
        if (!m_ctx.world || !m_ctx.world->IsAlive(cam)) return;
        if (auto* rig = m_ctx.world->GetComponent<CameraRigComponent>(cam)) {
            rig->yawDeg = yawDeg;
            rig->pitchDeg = pitchDeg;
        }
    };
    rigMod["add_shake"] = [this](Entity cam, float trauma01) {
        if (m_ctx.world) CameraSystem::AddShakeTrauma(*m_ctx.world, cam, trauma01);
    };

    // Locale (游戏多语言本地化) 模块
    auto locMod = lua.create_named_table("Locale");
    locMod["load_file"] = [this](const std::string& jsonPath) {
        return m_ctx.localization && m_ctx.localization->LoadLanguageFile(jsonPath);
    };
    locMod["load_directory"] = [this](const std::string& dirPath) {
        return m_ctx.localization ? m_ctx.localization->LoadDirectory(dirPath) : 0;
    };
    locMod["register_language"] = [this](const std::string& code, const std::string& displayName,
                                          sol::optional<std::string> fontId, sol::optional<std::string> fallback) {
        if (!m_ctx.localization) return;
        LanguageInfo info;
        info.code = code;
        info.displayName = displayName;
        info.fontId = fontId.value_or("");
        info.fallback = fallback.value_or("");
        m_ctx.localization->RegisterLanguage(info);
    };
    locMod["set_string"] = [this](const std::string& langCode, const std::string& key, const std::string& val) {
        if (m_ctx.localization) m_ctx.localization->SetString(langCode, key, val);
    };
    locMod["set_language"] = [this](const std::string& langCode) {
        return m_ctx.localization && m_ctx.localization->SetLanguage(langCode, m_ctx.eventBus);
    };
    locMod["get_language"] = [this]() {
        return m_ctx.localization ? m_ctx.localization->GetLanguage() : std::string("en-US");
    };
    locMod["set_default_language"] = [this](const std::string& langCode) {
        if (m_ctx.localization) m_ctx.localization->SetDefaultLanguage(langCode);
    };
    locMod["get_available_languages"] = [this]() -> sol::table {
        sol::table arr = m_impl->lua.create_table();
        if (!m_ctx.localization) return arr;
        int idx = 1;
        for (const auto& info : m_ctx.localization->GetAvailableLanguages()) {
            sol::table item = m_impl->lua.create_table();
            item["code"] = info.code;
            item["display_name"] = info.displayName;
            item["font_id"] = info.fontId;
            item["fallback"] = info.fallback;
            arr[idx++] = item;
        }
        return arr;
    };
    locMod["get_language_info"] = [this](const std::string& code) -> sol::table {
        sol::table item = m_impl->lua.create_table();
        if (!m_ctx.localization) return item;
        if (const auto* info = m_ctx.localization->GetLanguageInfo(code)) {
            item["code"] = info->code;
            item["display_name"] = info->displayName;
            item["font_id"] = info->fontId;
            item["fallback"] = info->fallback;
        }
        return item;
    };
    locMod["tr"] = [this](const std::string& key) {
        return m_ctx.localization ? m_ctx.localization->Translate(key) : key;
    };
    locMod["format"] = [this](const std::string& key, sol::optional<sol::table> argsTbl) {
        if (!m_ctx.localization) return key;
        std::unordered_map<std::string, std::string> args;
        if (argsTbl.has_value()) {
            for (const auto& kv : *argsTbl) {
                if (kv.first.is<std::string>()) {
                    const std::string valStr = m_impl->SafeToString(kv.second);
                    args[kv.first.as<std::string>()] = valStr;
                }
            }
        }
        return m_ctx.localization->Format(key, args);
    };
    locMod["resolve_asset"] = [this](const std::string& path) {
        return m_ctx.localization ? m_ctx.localization->ResolveLocalizedAsset(path) : path;
    };
    locMod["save_preference"] = [this](const std::string& path) {
        return m_ctx.localization && m_ctx.localization->SavePreference(path);
    };
    locMod["load_preference"] = [this](const std::string& path) {
        return m_ctx.localization && m_ctx.localization->LoadPreference(path, m_ctx.eventBus);
    };

    m_initialized = true;
    VIPTERRA_LOG_INFO("ScriptEngine", "Lua 5.4.8 + sol2 script system initialized");
    return true;
}

void ScriptEngine::SyncScripts() {
    if (!m_initialized || !m_ctx.world) return;
    auto& world = *m_ctx.world;

    // 清理已销毁或已卸载/禁用的 ScriptComponent 脚本实例与失败缓存
    for (auto it = m_impl->instances.begin(); it != m_impl->instances.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<ScriptComponent>(e)) {
            m_impl->failedScriptHashes.erase(it->first);
            it = m_impl->instances.erase(it);
            m_impl->hookListsDirty = true;
        } else {
            ++it;
        }
    }

    const auto* scriptPool = world.GetPool<ScriptComponent>();
    if (scriptPool && scriptPool->Size() > 0) {
        const auto& poolEntities = scriptPool->Entities();
        const auto& poolComps = scriptPool->Data();

        // 稳态快路径：仅读遍历，有未初始化或已热改的脚本再收集待加载队列，实现稳态零堆分配
        std::vector<Entity> pendingToLoad;
        for (std::size_t i = 0; i < poolEntities.size(); ++i) {
            const Entity e = poolEntities[i];
            if (!world.IsAlive(e)) continue;
            const auto& sc = poolComps[i];
            if (!sc.enabled) continue;
            if (sc.scriptPath.empty() && sc.inlineSource.empty()) continue;

            const bool isInline = !sc.inlineSource.empty();
            const std::size_t srcLen = isInline ? sc.inlineSource.size() : 0;
            const std::uint64_t srcHash = isInline
                ? FileSystem::HashString64(sc.inlineSource)
                : FileSystem::HashString64(sc.scriptPath);

            if (auto failIt = m_impl->failedScriptHashes.find(e.Pack());
                failIt != m_impl->failedScriptHashes.end() && failIt->second == srcHash) {
                continue;
            }

            const auto instIt = m_impl->instances.find(e.Pack());
            if (instIt != m_impl->instances.end() && instIt->second.created) {
                const auto& inst = instIt->second;
                if (isInline && inst.isInline && inst.sourceLen == srcLen && inst.sourceHash == srcHash) {
                    continue;
                }
                if (!isInline && !inst.isInline && inst.sourcePathCached == sc.scriptPath) {
                    continue;
                }
            }
            pendingToLoad.push_back(e);
        }

        for (Entity e : pendingToLoad) {
            if (!world.IsAlive(e)) continue;
            const auto* sc = world.GetComponent<ScriptComponent>(e);
            if (!sc || !sc->enabled) continue;
            if (sc->scriptPath.empty() && sc->inlineSource.empty()) continue;

            const bool isInline = !sc->inlineSource.empty();
            const std::string inlineCopy = isInline ? sc->inlineSource : std::string{};
            const std::string pathCopy = isInline ? std::string{} : sc->scriptPath;
            const std::size_t srcLen = isInline ? inlineCopy.size() : 0;
            const std::uint64_t srcHash = isInline
                ? FileSystem::HashString64(inlineCopy)
                : FileSystem::HashString64(pathCopy);

            std::string fileCode;
            std::string chunkName = "inline";
            if (!isInline) {
                const std::string resolved = FileSystem::ResolveAssetPath(pathCopy);
                if (!FileSystem::ReadTextFile(resolved, fileCode)) {
                    m_lastError = "无法读取脚本文件: " + resolved;
                    ++m_errorCount;
                    m_impl->failedScriptHashes[e.Pack()] = srcHash;
                    VIPTERRA_LOG_ERROR("Lua", m_lastError);
                    continue;
                }
                chunkName = resolved;
            }

            const std::string& codeRef = isInline ? inlineCopy : fileCode;
            sol::protected_function_result loadRes = m_impl->lua.safe_script(codeRef, sol::script_pass_on_error, chunkName);
            if (!loadRes.valid()) {
                sol::error err = loadRes;
                m_lastError = err.what();
                ++m_errorCount;
                m_impl->failedScriptHashes[e.Pack()] = srcHash;
                VIPTERRA_LOG_ERROR("Lua", "Failed to load script (", chunkName, "): ", m_lastError);
                continue;
            }

            const std::uint64_t key = e.Pack();
            if (!world.IsAlive(e)) continue;
            auto* scNow = world.GetComponent<ScriptComponent>(e);
            if (!scNow || !scNow->enabled) continue;

            Impl::ScriptInstance newInst;
            if (loadRes.get_type() == sol::type::table) {
                newInst.self = loadRes.get<sol::table>();
            } else {
                newInst.self = m_impl->lua.create_table();
            }
            newInst.self["entity"] = e;
            newInst.isInline = isInline;
            newInst.sourceLen = srcLen;
            newInst.sourceHash = srcHash;
            newInst.sourcePathCached = pathCopy;
            newInst.created = true;
            newInst.started = false;
            scNow->started = true;
            m_impl->failedScriptHashes.erase(key);

            m_impl->RefreshHookCache(newInst);
            m_impl->instances[key] = std::move(newInst);
            if (auto itCreate = m_impl->instances.find(key); itCreate != m_impl->instances.end()) {
                m_impl->CallDynamicHook(itCreate->second, "on_create", *this);
            }
            if (!m_ctx.world || !m_ctx.world->IsAlive(e)) continue;
            auto itAfterCreate = m_impl->instances.find(key);
            if (itAfterCreate == m_impl->instances.end()) continue;
            // 关键：on_create 内部可能动态绑定生命周期钩子，调用后立即刷新（防止回调内部销毁/重建实体导致引用失效）
            m_impl->RefreshHookCache(itAfterCreate->second);
            m_impl->CallDynamicHook(itAfterCreate->second, "on_start", *this);
            if (!m_ctx.world || !m_ctx.world->IsAlive(e)) continue;
            auto itAfterStart = m_impl->instances.find(key);
            if (itAfterStart == m_impl->instances.end()) continue;
            itAfterStart->second.started = true;
            m_impl->RefreshHookCache(itAfterStart->second);
        }
    }

    if (m_impl->hookListsDirty) {
        m_impl->RebuildHookLists();
    }
}

void ScriptEngine::OnUpdate(float deltaTime) {
    if (!m_initialized) return;
    SyncScripts();
    if (m_impl->updateKeys.empty()) return;

    const bool topLevel = (m_impl->iterDepth == 0);
    std::vector<std::uint64_t> localKeys;
    std::vector<std::uint64_t>& keysRef = topLevel ? m_impl->iterScratch : localKeys;
    keysRef = m_impl->updateKeys;

    ++m_impl->iterDepth;
    const sol::object dtArg = sol::make_object(m_impl->lua, deltaTime);
    for (std::uint64_t key : keysRef) {
        auto it = m_impl->instances.find(key);
        if (it == m_impl->instances.end()) continue;
        const Entity e = Entity::Unpack(key);
        if (m_ctx.world) {
            if (!m_ctx.world->IsAlive(e)) continue;
            const auto* sc = m_ctx.world->GetComponent<ScriptComponent>(e);
            if (!sc || !sc->enabled) continue;
        }
        m_impl->CallCachedFn(it->second, it->second.fnUpdate, "on_update", *this, dtArg);
    }
    --m_impl->iterDepth;
}

void ScriptEngine::OnFixedUpdate(float fixedDeltaTime) {
    if (!m_initialized) return;
    if (m_impl->hookListsDirty) {
        m_impl->RebuildHookLists();
    }
    if (m_impl->fixedUpdateKeys.empty()) return;

    const bool topLevel = (m_impl->iterDepth == 0);
    std::vector<std::uint64_t> localKeys;
    std::vector<std::uint64_t>& keysRef = topLevel ? m_impl->iterScratch : localKeys;
    keysRef = m_impl->fixedUpdateKeys;

    ++m_impl->iterDepth;
    const sol::object dtArg = sol::make_object(m_impl->lua, fixedDeltaTime);
    for (std::uint64_t key : keysRef) {
        auto it = m_impl->instances.find(key);
        if (it == m_impl->instances.end()) continue;
        const Entity e = Entity::Unpack(key);
        if (m_ctx.world) {
            if (!m_ctx.world->IsAlive(e)) continue;
            const auto* sc = m_ctx.world->GetComponent<ScriptComponent>(e);
            if (!sc || !sc->enabled) continue;
        }
        m_impl->CallCachedFn(it->second, it->second.fnFixedUpdate, "on_fixed_update", *this, dtArg);
    }
    --m_impl->iterDepth;
}

void ScriptEngine::DispatchPhysicsEvents(const std::vector<PhysicsContactEvent>& events) {
    if (!m_initialized || events.empty()) return;
    if (m_impl->hookListsDirty) {
        m_impl->RebuildHookLists();
    }
    if (m_impl->physicsHookCount == 0) return;

    for (const auto& ev : events) {
        if (auto itA = m_impl->instances.find(ev.entityA.Pack()); itA != m_impl->instances.end()) {
            const auto* scA = m_ctx.world ? m_ctx.world->GetComponent<ScriptComponent>(ev.entityA) : nullptr;
            if (!m_ctx.world || (m_ctx.world->IsAlive(ev.entityA) && scA && scA->enabled)) {
                m_impl->CallPhysicsHook(itA->second, ev.type, *this, ev.entityB, ev.contactPoint, ev.contactNormal);
            }
        }
        if (auto itB = m_impl->instances.find(ev.entityB.Pack()); itB != m_impl->instances.end()) {
            const auto* scB = m_ctx.world ? m_ctx.world->GetComponent<ScriptComponent>(ev.entityB) : nullptr;
            if (!m_ctx.world || (m_ctx.world->IsAlive(ev.entityB) && scB && scB->enabled)) {
                m_impl->CallPhysicsHook(itB->second, ev.type, *this, ev.entityA, ev.contactPoint, -ev.contactNormal);
            }
        }
    }
}

void ScriptEngine::NotifyEntityDestroyed(Entity entity) {
    if (!m_initialized) return;
    auto it = m_impl->instances.find(entity.Pack());
    if (it != m_impl->instances.end()) {
        // 先移除索引条目再派发 on_destroy，防止脚本回调内重入销毁/创建实体导致迭代器失效或重复触发
        auto inst = std::move(it->second);
        m_impl->instances.erase(it);
        m_impl->hookListsDirty = true;
        if (inst.fnDestroy.valid()) {
            m_impl->CallCachedFn(inst, inst.fnDestroy, "on_destroy", *this);
        }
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
        VIPTERRA_LOG_ERROR("Lua", "Execution failed: ", m_lastError);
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
    if (!obj.valid() || obj == sol::lua_nil) return {};
    return m_impl->SafeToString(obj);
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
    m_impl->failedScriptHashes.clear();
    m_impl->updateKeys.clear();
    m_impl->fixedUpdateKeys.clear();
    m_impl->physicsHookCount = 0;
    m_impl->hookListsDirty = false;
    m_impl->lua.collect_garbage();
}

void ScriptEngine::Shutdown() {
    if (!m_initialized) return;
    ResetInstances();
    m_ctx = ScriptContext{};
    m_impl->lua = sol::state{};
    m_initialized = false;
}

} // namespace vipterra
