/**
 * @file EditorCommandRegistry.cpp
 * @brief 编辑器 AI 原生 JSON-RPC 2.0 命令注册表实现（30+ 全功能结构化指令）
 */

#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/editor/GameExporter.h"
#include "vipterra/runtime/EngineApp.h"
#include "vipterra/runtime/ProjectConfig.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <stdexcept>

namespace vipterra::editor {

namespace {

Entity ResolveTargetEntity(const World& world, const Json& params) {
    if (params.contains("name") && params["name"].is_string()) {
        return world.FindEntityByName(params["name"].get<std::string>());
    }
    if (params.contains("uuid") && params["uuid"].is_string()) {
        return world.FindEntityByUuid(Uuid::FromHexString(params["uuid"].get<std::string>()));
    }
    if (params.contains("id") && params["id"].is_number_unsigned()) {
        return Entity::Unpack(params["id"].get<std::uint64_t>());
    }
    return Entity::Null();
}

Vec3 ReadVec3Param(const Json& j, const char* key, const Vec3& def = Vec3(0.0f)) {
    if (j.contains(key) && j[key].is_array() && j[key].size() >= 3) {
        return Vec3(j[key][0].get<float>(), j[key][1].get<float>(), j[key][2].get<float>());
    }
    return def;
}

bool IsFiniteVec3(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

Mat4 ComputeParentWorldMatrix(const World& world, Entity e) {
    const Entity parent = world.GetParent(e);
    if (world.IsAlive(parent)) {
        if (const auto* pTf = world.GetComponent<TransformComponent>(parent)) {
            return pTf->worldMatrix;
        }
    }
    return Mat4(1.0f);
}

struct SimpleTransformSnapshot {
    Vec3 position{0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 scale{1.0f};
};

bool IsSafeProjectDirName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (unsigned char uc : name) {
        if (uc < 0x20u || uc == 0x7Fu ||
            uc == '/' || uc == '\\' || uc == ':' || uc == '*' ||
            uc == '?' || uc == '"' || uc == '<' || uc == '>' || uc == '|') {
            return false;
        }
    }
    if (name.back() == ' ' || name.back() == '.') return false;
    std::string upper;
    upper.reserve(name.size());
    for (unsigned char uc : name) {
        upper.push_back(static_cast<char>(std::toupper(uc)));
    }
    static const char* kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    for (const char* r : kReserved) {
        if (upper == r) return false;
    }
    return true;
}

} // namespace

void EditorCommandRegistry::Register(CommandDescriptor descriptor) {
    const std::string key = descriptor.name;
    m_commands[key] = std::move(descriptor);
}

bool EditorCommandRegistry::HasCommand(const std::string& method) const {
    return m_commands.find(method) != m_commands.end();
}

Json EditorCommandRegistry::DescribeCapabilities() const {
    Json list = Json::array();
    for (const auto& kv : m_commands) {
        list.push_back({
            {"name", kv.second.name},
            {"description", kv.second.description},
            {"params", kv.second.paramsSchema}
        });
    }
    return { {"engine", "VIPTERRA"}, {"version", VIPTERRA_VERSION_STRING}, {"commands", std::move(list)} };
}

Json EditorCommandRegistry::Execute(const std::string& method, const Json& params) {
    auto it = m_commands.find(method);
    if (it == m_commands.end()) {
        return { {"ok", false}, {"error", "未知命令: " + method} };
    }
    try {
        Json result = it->second.handler(params.is_object() ? params : Json::object());
        return { {"ok", true}, {"result", std::move(result)} };
    } catch (const std::exception& ex) {
        return { {"ok", false}, {"error", std::string("命令执行异常 (") + method + "): " + ex.what()} };
    }
}

Json EditorCommandRegistry::HandleJsonRpc(const Json& request) {
    if (request.is_array()) {
        if (request.empty()) {
            return {
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32600}, {"message", "Invalid JSON-RPC Request: empty batch"}}}
            };
        }
        Json batch = Json::array();
        for (const auto& item : request) {
            batch.push_back(HandleJsonRpc(item));
        }
        return batch;
    }

    if (!request.is_object() || !request.contains("method") || !request["method"].is_string()) {
        return {
            {"jsonrpc", "2.0"},
            {"id", nullptr},
            {"error", {{"code", -32600}, {"message", "Invalid JSON-RPC Request"}}}
        };
    }

    const Json id = request.contains("id") ? request["id"] : Json(nullptr);
    const std::string method = request["method"].get<std::string>();
    if (request.contains("params") && !request["params"].is_object() && !request["params"].is_null()) {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32602}, {"message", "Invalid params: expected object or null"}}}
        };
    }
    const Json params = (request.contains("params") && request["params"].is_object()) ? request["params"] : Json::object();

    if (!HasCommand(method)) {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32601}, {"message", "Method not found: " + method}}}
        };
    }

    const Json wrapped = Execute(method, params);
    if (!wrapped.value("ok", false)) {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32000}, {"message", wrapped.value("error", "Execution error")}}}
        };
    }
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", wrapped["result"]}
    };
}

void EditorCommandRegistry::RegisterDefaults(const EditorStateRefs& refs) {
    m_commands.clear();
    EngineApp* app = refs.app;

    // -------------------------------------------------------------------------
    // 1. 能力自描述与退出
    // -------------------------------------------------------------------------
    Register({
        "editor.describe_capabilities", "返回全部 AI 原生命令与参数 Schema",
        Json::object(),
        [this](const Json&) { return DescribeCapabilities(); }
    });
    Register({
        "editor.quit", "请求关闭编辑器",
        Json::object(),
        [app](const Json&) -> Json {
            if (app) app->RequestQuit();
            return { {"quitting", true} };
        }
    });

    // -------------------------------------------------------------------------
    // 2. 场景管理命令（scene.*）
    // -------------------------------------------------------------------------
    Register({
        "scene.new", "清空当前世界创建空白场景",
        Json::object(),
        [app, refs](const Json&) -> Json {
            app->GetWorld().Clear();
            app->GetPhysics().ResetBodies();
            app->GetScripts().ResetInstances();
            app->SetActiveScenePath("");
            if (refs.selectedEntity) *refs.selectedEntity = Entity::Null();
            if (refs.undoStack) refs.undoStack->Clear();
            return { {"cleared", true} };
        }
    });
    Register({
        "scene.load", "从 .vscene 加载场景",
        { {"path", "string"} },
        [app, refs](const Json& p) -> Json {
            const std::string path = p.at("path").get<std::string>();
            app->GetAudio().StopAll();
            app->GetPhysics().ResetBodies();
            app->GetScripts().ResetInstances();
            const Result r = SceneSerializer::LoadScene(app->GetWorld(), path);
            if (!r.ok) throw std::runtime_error(r.message);
            app->SetActiveScenePath(path);
            if (refs.selectedEntity) *refs.selectedEntity = Entity::Null();
            if (refs.undoStack) refs.undoStack->Clear();
            return { {"path", path}, {"entityCount", app->GetWorld().GetAliveEntities().size()} };
        }
    });
    Register({
        "scene.save", "保存当前场景到 .vscene",
        { {"path", "string"} },
        [app](const Json& p) -> Json {
            const std::string path = p.at("path").get<std::string>();
            const Result r = SceneSerializer::SaveScene(app->GetWorld(), path);
            if (!r.ok) throw std::runtime_error(r.message);
            app->SetActiveScenePath(path);
            return { {"saved", true}, {"path", path} };
        }
    });
    Register({
        "scene.summary", "获取场景实体数量、渲染统计与活跃 HDRI",
        Json::object(),
        [app](const Json&) -> Json {
            const auto& stats = app->GetRenderer().GetStats();
            return {
                {"activeScene", app->GetActiveScenePath()},
                {"entityCount", app->GetWorld().GetAliveEntities().size()},
                {"physicsBodies", app->GetPhysics().GetBodyCount()},
                {"activeHdri", app->GetRenderer().GetActiveHdriPath()},
                {"drawCalls", stats.drawCalls},
                {"skinnedDrawCalls", stats.skinnedDrawCalls},
                {"skinnedMeshCount", stats.skinnedMeshCount},
                {"triangles", stats.triangleCount},
                {"viewportWidth", stats.viewportWidth},
                {"viewportHeight", stats.viewportHeight}
            };
        }
    });

    // -------------------------------------------------------------------------
    // 3. 实体管理命令（entity.*）
    // -------------------------------------------------------------------------
    Register({
        "entity.create", "创建实体（可选位置、父节点与初始组件）",
        { {"name", "string"}, {"position", "vec3?"}, {"parent", "string?"}, {"components", "object?"} },
        [app](const Json& p) -> Json {
            const std::string name = p.value("name", "Entity");
            Entity e = app->GetWorld().CreateEntity(name);
            if (p.contains("position")) {
                if (auto* tf = app->GetWorld().GetComponent<TransformComponent>(e)) {
                    tf->position = ReadVec3Param(p, "position");
                    tf->InvalidateLocalCache();
                }
            }
            if (p.contains("parent") && p["parent"].is_string()) {
                Entity par = app->GetWorld().FindEntityByName(p["parent"].get<std::string>());
                if (app->GetWorld().IsAlive(par)) app->GetWorld().SetParent(e, par);
            }
            if (p.contains("components") && p["components"].is_object()) {
                for (const auto& [compName, compVal] : p["components"].items()) {
                    SceneSerializer::ApplyComponentJson(app->GetWorld(), e, compName, compVal);
                }
            }
            TransformSystem::UpdateAll(app->GetWorld());
            return SceneSerializer::SerializeEntity(app->GetWorld(), e);
        }
    });
    Register({
        "entity.destroy", "销毁实体及其子树",
        { {"name", "string?"}, {"uuid", "string?"} },
        [app, refs](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            app->GetScripts().NotifyEntityDestroyed(e);
            app->GetWorld().DestroyEntity(e, true);
            if (refs.selectedEntity && *refs.selectedEntity == e) *refs.selectedEntity = Entity::Null();
            return { {"destroyed", true} };
        }
    });
    Register({
        "entity.find", "按名称查找实体",
        { {"name", "string"} },
        [app](const Json& p) -> Json {
            const Entity e = app->GetWorld().FindEntityByName(p.at("name").get<std::string>());
            if (!app->GetWorld().IsAlive(e)) return { {"found", false} };
            return { {"found", true}, {"entity", SceneSerializer::SerializeEntity(app->GetWorld(), e)} };
        }
    });
    Register({
        "entity.list", "列出场景内全部实体摘要",
        Json::object(),
        [app](const Json&) -> Json {
            Json arr = Json::array();
            for (Entity e : app->GetWorld().GetAliveEntities()) {
                const auto* tag = app->GetWorld().GetComponent<TagComponent>(e);
                const auto* tf = app->GetWorld().GetComponent<TransformComponent>(e);
                arr.push_back({
                    {"id", e.Pack()},
                    {"uuid", tag ? tag->uuid.ToHexString() : ""},
                    {"name", tag ? tag->name : ""},
                    {"position", tf ? Json::array({tf->position.x, tf->position.y, tf->position.z}) : Json::array({0,0,0})}
                });
            }
            return { {"entities", std::move(arr)} };
        }
    });
    Register({
        "entity.inspect", "完整导出指定实体的全部组件属性",
        { {"name", "string?"}, {"uuid", "string?"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            return SceneSerializer::SerializeEntity(app->GetWorld(), e);
        }
    });
    Register({
        "entity.set_parent", "调整实体父子层级关系",
        { {"child", "string"}, {"parent", "string"} },
        [app](const Json& p) -> Json {
            const Entity child = app->GetWorld().FindEntityByName(p.at("child").get<std::string>());
            const std::string pName = p.value("parent", "");
            const Entity parent = pName.empty() ? Entity::Null() : app->GetWorld().FindEntityByName(pName);
            const bool ok = app->GetWorld().SetParent(child, parent);
            if (!ok) throw std::runtime_error("设置父节点失败（实体不存在或成环）");
            TransformSystem::UpdateAll(app->GetWorld());
            return { {"ok", true} };
        }
    });

    // -------------------------------------------------------------------------
    // 4. 组件操作命令（component.*，支持全部 12 类组件）
    // -------------------------------------------------------------------------
    Register({
        "component.set", "添加或更新实体指定组件字段",
        { {"name", "string"}, {"component", "string"}, {"data", "object"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            const std::string comp = p.at("component").get<std::string>();
            const Result r = SceneSerializer::ApplyComponentJson(app->GetWorld(), e, comp, p.at("data"));
            if (!r.ok) throw std::runtime_error(r.message);
            TransformSystem::UpdateAll(app->GetWorld());
            return SceneSerializer::SerializeComponentJson(app->GetWorld(), e, comp);
        }
    });
    Register({
        "component.add", "为实体添加组件（component.set 语义别名）",
        { {"name", "string"}, {"component", "string"}, {"data", "object?"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            const std::string comp = p.at("component").get<std::string>();
            const Json data = p.value("data", Json::object());
            const Result r = SceneSerializer::ApplyComponentJson(app->GetWorld(), e, comp, data);
            if (!r.ok) throw std::runtime_error(r.message);
            return SceneSerializer::SerializeComponentJson(app->GetWorld(), e, comp);
        }
    });
    Register({
        "component.get", "读取实体指定组件 JSON",
        { {"name", "string"}, {"component", "string"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            return SceneSerializer::SerializeComponentJson(app->GetWorld(), e, p.at("component").get<std::string>());
        }
    });
    Register({
        "component.remove", "从实体移除组件",
        { {"name", "string"}, {"component", "string"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            const std::string comp = p.at("component").get<std::string>();
            auto& w = app->GetWorld();
            if (comp == "Camera") w.RemoveComponent<CameraComponent>(e);
            else if (comp == "MeshRenderer") w.RemoveComponent<MeshRendererComponent>(e);
            else if (comp == "Light") w.RemoveComponent<LightComponent>(e);
            else if (comp == "Environment") w.RemoveComponent<EnvironmentComponent>(e);
            else if (comp == "RigidBody") w.RemoveComponent<RigidBodyComponent>(e);
            else if (comp == "Collider") w.RemoveComponent<ColliderComponent>(e);
            else if (comp == "AudioSource") w.RemoveComponent<AudioSourceComponent>(e);
            else if (comp == "AudioListener") w.RemoveComponent<AudioListenerComponent>(e);
            else if (comp == "Script") w.RemoveComponent<ScriptComponent>(e);
            else throw std::runtime_error("不支持移除组件: " + comp);
            return { {"removed", true} };
        }
    });

    // -------------------------------------------------------------------------
    // 5. 资产与渲染控制（asset.* / renderer.* / camera.*）
    // -------------------------------------------------------------------------
    Register({
        "asset.import_gltf", "导入 glTF / GLB 模型到场景世界",
        { {"path", "string"}, {"name", "string?"}, {"position", "vec3?"} },
        [app](const Json& p) -> Json {
            const std::string path = p.at("path").get<std::string>();
            const std::string name = p.value("name", "");
            std::string err;
            const Entity root = app->GetAssets().ImportGltfIntoWorld(app->GetWorld(), path, name, &err);
            if (!app->GetWorld().IsAlive(root)) throw std::runtime_error("导入 glTF 失败: " + err);
            if (p.contains("position")) {
                if (auto* tf = app->GetWorld().GetComponent<TransformComponent>(root)) {
                    tf->position = ReadVec3Param(p, "position");
                    tf->InvalidateLocalCache();
                }
            }
            TransformSystem::UpdateAll(app->GetWorld());
            return SceneSerializer::SerializeEntity(app->GetWorld(), root);
        }
    });
    Register({
        "asset.load_hdri", "加载并烘焙 Poly Haven HDRI 环境贴图",
        { {"path", "string"} },
        [app](const Json& p) -> Json {
            const std::string path = p.at("path").get<std::string>();
            if (!app->GetRenderer().LoadHdriEnvironment(path)) {
                throw std::runtime_error("加载 HDRI 失败: " + path);
            }
            return { {"loaded", true}, {"hdri", path} };
        }
    });
    Register({
        "renderer.set_settings", "配置 PBR 渲染管线开关与色调映射参数",
        { {"enableShadows", "bool?"}, {"enableSSAO", "bool?"}, {"enableIBL", "bool?"},
          {"exposure", "number?"}, {"tonemapMode", "int(0=ACES,1=Reinhard,2=Neutral)?"}, {"drawGrid", "bool?"} },
        [app](const Json& p) -> Json {
            auto& s = app->GetRenderer().GetSettings();
            if (p.contains("enableShadows")) s.enableShadows = p["enableShadows"].get<bool>();
            if (p.contains("enableSSAO")) s.enableSSAO = p["enableSSAO"].get<bool>();
            if (p.contains("enableIBL")) s.enableIBL = p["enableIBL"].get<bool>();
            if (p.contains("drawSkybox")) s.drawSkybox = p["drawSkybox"].get<bool>();
            if (p.contains("drawGrid")) s.drawGrid = p["drawGrid"].get<bool>();
            if (p.contains("drawColliders")) s.drawColliders = p["drawColliders"].get<bool>();
            if (p.contains("exposure")) s.exposure = std::clamp(p["exposure"].get<float>(), 0.05f, 16.0f);
            if (p.contains("ssaoStrength")) s.ssaoStrength = std::clamp(p["ssaoStrength"].get<float>(), 0.0f, 4.0f);
            if (p.contains("tonemapMode")) {
                const int tm = p["tonemapMode"].get<int>();
                if (tm < 0 || tm > 2) throw std::invalid_argument("tonemapMode 必须在 [0, 2] 范围内");
                s.tonemapMode = static_cast<TonemapMode>(tm);
            }
            return { {"exposure", s.exposure}, {"ssao", s.enableSSAO}, {"shadows", s.enableShadows} };
        }
    });
    Register({
        "renderer.capture_screenshot", "执行一帧渲染并导出 PNG 截帧",
        { {"path", "string"} },
        [app, refs](const Json& p) -> Json {
            const std::string path = p.at("path").get<std::string>();
            DebugDraw dbg;
            if (refs.gizmo && refs.selectedEntity && app->GetWorld().IsAlive(*refs.selectedEntity)) {
                if (const auto* selTf = app->GetWorld().GetComponent<TransformComponent>(*refs.selectedEntity)) {
                    const Vec3 camPos = (refs.editorCamera && refs.editorCamera->enabled) ? refs.editorCamera->position : Vec3(0, 3, 6);
                    refs.gizmo->Draw(dbg, *selTf, camPos, ComputeParentWorldMatrix(app->GetWorld(), *refs.selectedEntity));
                }
            }
            app->GetRenderer().RenderScene(app->GetWorld(), (refs.editorCamera && refs.editorCamera->enabled) ? refs.editorCamera : nullptr, &dbg);
            if (!app->GetRenderer().CaptureViewportToPng(path)) {
                throw std::runtime_error("保存截帧失败: " + path);
            }
            return { {"captured", true}, {"path", path} };
        }
    });
    Register({
        "camera.set_editor_view", "设置编辑器视角位置与目标点",
        { {"position", "vec3"}, {"target", "vec3"}, {"fov", "number?"} },
        [app, refs](const Json& p) -> Json {
            if (!refs.editorCamera) return { {"applied", false} };
            const Vec3 pos = ReadVec3Param(p, "position", Vec3(0, 3, 6));
            const Vec3 tgt = ReadVec3Param(p, "target", Vec3(0, 0.5f, 0));
            if (!IsFiniteVec3(pos) || !IsFiniteVec3(tgt)) {
                throw std::invalid_argument("camera position/target 必须为有限浮点数");
            }
            const Vec3 diff = tgt - pos;
            if (glm::length2(diff) <= 1e-8f) {
                throw std::invalid_argument("camera position 与 target 不能重合");
            }
            const Vec3 dir = glm::normalize(diff);
            const Vec3 up = (std::fabs(glm::dot(dir, Vec3(0, 1, 0))) > 0.999f) ? Vec3(0, 0, 1) : Vec3(0, 1, 0);
            const float rawFov = p.value("fov", 60.0f);
            const float fov = std::isfinite(rawFov) ? std::clamp(rawFov, 10.0f, 160.0f) : 60.0f;
            const float aspect = static_cast<float>(app->GetRenderer().GetStats().viewportWidth > 0 ? app->GetRenderer().GetStats().viewportWidth : 1280)
                               / static_cast<float>(app->GetRenderer().GetStats().viewportHeight > 0 ? app->GetRenderer().GetStats().viewportHeight : 720);
            refs.editorCamera->enabled = true;
            refs.editorCamera->position = pos;
            refs.editorCamera->view = glm::lookAtRH(pos, tgt, up);
            refs.editorCamera->proj = SceneRenderer::BuildVulkanPerspective(fov, aspect, 0.1f, 500.0f);
            if (refs.editorCamPos) *refs.editorCamPos = pos;
            if (refs.editorCamPitch) *refs.editorCamPitch = glm::degrees(std::asin(std::clamp(dir.y, -1.0f, 1.0f)));
            if (refs.editorCamYaw) *refs.editorCamYaw = glm::degrees(std::atan2(dir.z, dir.x));
            return { {"applied", true} };
        }
    });

    // -------------------------------------------------------------------------
    // 6. Gizmo 与撤销重做（gizmo.* / undo.*）
    // -------------------------------------------------------------------------
    Register({
        "gizmo.set_mode", "切换 3D 变换 Gizmo 模式（translate/rotate/scale）",
        { {"mode", "string"} },
        [refs](const Json& p) -> Json {
            if (!refs.gizmo) return { {"ok", false} };
            const std::string mode = p.at("mode").get<std::string>();
            if (mode == "rotate") refs.gizmo->SetMode(GizmoMode::Rotate);
            else if (mode == "scale") refs.gizmo->SetMode(GizmoMode::Scale);
            else refs.gizmo->SetMode(GizmoMode::Translate);
            return { {"mode", mode} };
        }
    });
    Register({
        "gizmo.select_entity", "选中场景中的实体以显示 Gizmo",
        { {"name", "string"} },
        [app, refs](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            if (refs.selectedEntity) *refs.selectedEntity = e;
            const auto* tag = app->GetWorld().GetComponent<TagComponent>(e);
            return { {"selected", true}, {"name", tag ? tag->name : ""} };
        }
    });
    Register({
        "gizmo.apply_delta", "通过 Gizmo 对目标实体施加可撤销增量变换",
        { {"name", "string"}, {"mode", "string?"}, {"delta", "vec3"} },
        [app, refs](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            auto* tf = app->GetWorld().GetComponent<TransformComponent>(e);
            if (!tf) throw std::runtime_error("目标实体缺少 TransformComponent");
            const SimpleTransformSnapshot before{ tf->position, tf->rotation, tf->scale };
            GizmoMode mode = refs.gizmo ? refs.gizmo->GetMode() : GizmoMode::Translate;
            if (p.contains("mode")) {
                const std::string m = p["mode"].get<std::string>();
                if (m == "rotate") mode = GizmoMode::Rotate;
                else if (m == "scale") mode = GizmoMode::Scale;
                else mode = GizmoMode::Translate;
            }
            const Vec3 delta = ReadVec3Param(p, "delta");
            const Mat4 parentWorld = ComputeParentWorldMatrix(app->GetWorld(), e);
            TransformGizmo::ApplyDelta(*tf, mode, refs.gizmo ? refs.gizmo->GetSpace() : GizmoSpace::World, delta, parentWorld);
            const SimpleTransformSnapshot after{ tf->position, tf->rotation, tf->scale };
            const auto* tag = app->GetWorld().GetComponent<TagComponent>(e);
            const Uuid targetUuid = tag ? tag->uuid : Uuid{};
            if (refs.undoStack) {
                auto applySnap = [app, e, targetUuid](const SimpleTransformSnapshot& snap) {
                    auto& w = app->GetWorld();
                    Entity target = targetUuid.IsValid() ? w.FindEntityByUuid(targetUuid) : e;
                    if (!w.IsAlive(target)) return;
                    if (auto* t = w.GetComponent<TransformComponent>(target)) {
                        t->position = snap.position;
                        t->rotation = snap.rotation;
                        t->scale = snap.scale;
                        t->InvalidateLocalCache();
                        TransformSystem::UpdateSubtree(w, target);
                    }
                };
                refs.undoStack->Push({
                    "Gizmo Delta",
                    [applySnap, before]() { applySnap(before); },
                    [applySnap, after]()  { applySnap(after); }
                });
            }
            TransformSystem::UpdateSubtree(app->GetWorld(), e);
            return SceneSerializer::SerializeComponentJson(app->GetWorld(), e, "Transform");
        }
    });
    Register({
        "undo.undo", "撤销上一步操作", Json::object(),
        [refs](const Json&) -> Json { return { {"undone", refs.undoStack && refs.undoStack->Undo()} }; }
    });
    Register({
        "undo.redo", "重做上一步操作", Json::object(),
        [refs](const Json&) -> Json { return { {"redone", refs.undoStack && refs.undoStack->Redo()} }; }
    });

    // -------------------------------------------------------------------------
    // 7. 预制体与脚本（prefab.* / script.*）
    // -------------------------------------------------------------------------
    Register({
        "prefab.save", "将实体子树保存为 .vprefab 预制体",
        { {"name", "string"}, {"path", "string"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            const Result r = SceneSerializer::SavePrefab(app->GetWorld(), e, p.at("path").get<std::string>());
            if (!r.ok) throw std::runtime_error(r.message);
            return { {"saved", true} };
        }
    });
    Register({
        "prefab.instantiate", "从 .vprefab 实例化实体子树",
        { {"path", "string"}, {"position", "vec3?"}, {"name", "string?"} },
        [app](const Json& p) -> Json {
            std::optional<Vec3> pos;
            if (p.contains("position")) pos = ReadVec3Param(p, "position");
            const Entity e = SceneSerializer::InstantiatePrefab(app->GetWorld(), p.at("path").get<std::string>(), pos, std::nullopt, p.value("name", ""));
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("实例化预制体失败");
            return SceneSerializer::SerializeEntity(app->GetWorld(), e);
        }
    });
    Register({
        "script.attach", "为实体挂载 Lua 脚本文件或内联源码",
        { {"name", "string"}, {"scriptPath", "string?"}, {"inlineSource", "string?"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            auto& sc = app->GetWorld().GetOrAddComponent<ScriptComponent>(e);
            if (p.contains("scriptPath")) sc.scriptPath = p["scriptPath"].get<std::string>();
            if (p.contains("inlineSource")) sc.inlineSource = p["inlineSource"].get<std::string>();
            sc.enabled = true;
            return { {"attached", true} };
        }
    });
    Register({
        "script.reload", "热重载全部 Lua 脚本", Json::object(),
        [app](const Json&) -> Json {
            app->GetScripts().ReloadAllScripts();
            return { {"reloaded", true} };
        }
    });
    Register({
        "script.exec", "直接执行一段 Lua 脚本代码",
        { {"code", "string"} },
        [app](const Json& p) -> Json {
            const Result r = app->GetScripts().ExecuteString(p.at("code").get<std::string>());
            if (!r.ok) throw std::runtime_error(r.message);
            return { {"executed", true} };
        }
    });

    // -------------------------------------------------------------------------
    // 8. 仿真步进（sim.*）
    // -------------------------------------------------------------------------
    Register({
        "sim.play", "启动游戏仿真（保存场景快照）", Json::object(),
        [app, refs](const Json&) -> Json {
            app->CapturePlayModeSnapshot();
            app->SetSimulationRunning(true);
            if (refs.isPlaying) *refs.isPlaying = true;
            if (refs.isPaused) *refs.isPaused = false;
            return { {"playing", true} };
        }
    });
    Register({
        "sim.pause", "暂停游戏仿真", Json::object(),
        [app, refs](const Json&) -> Json {
            app->SetSimulationRunning(false);
            if (refs.isPaused) *refs.isPaused = true;
            return { {"paused", true} };
        }
    });
    Register({
        "sim.stop", "停止仿真并恢复快照", Json::object(),
        [app, refs](const Json&) -> Json {
            app->SetSimulationRunning(false);
            app->RestorePlayModeSnapshot();
            if (refs.isPlaying) *refs.isPlaying = false;
            if (refs.isPaused) *refs.isPaused = false;
            if (refs.undoStack) refs.undoStack->Clear();
            if (refs.selectedEntity && !app->GetWorld().IsAlive(*refs.selectedEntity)) {
                *refs.selectedEntity = Entity::Null();
            }
            return { {"stopped", true} };
        }
    });
    Register({
        "sim.step", "确定性推进指定帧数（物理 + Lua + 音频）",
        { {"frames", "int"}, {"dt", "number?"} },
        [app](const Json& p) -> Json {
            const int frames = std::clamp(p.value("frames", 1), 1, 10000);
            const float rawDt = p.value("dt", 1.0f / 60.0f);
            const float dt = std::isfinite(rawDt) ? std::clamp(rawDt, 1e-4f, 0.25f) : (1.0f / 60.0f);
            app->GetScripts().SyncScripts();
            for (int i = 0; i < frames; ++i) {
                app->GetPhysics().Step(app->GetWorld(), dt);
                const auto ev = app->GetPhysics().DrainEvents();
                app->GetScripts().OnFixedUpdate(app->GetPhysics().GetFixedTimeStep());
                app->GetScripts().DispatchPhysicsEvents(ev);
                app->GetScripts().OnUpdate(dt);
                app->GetAudio().Update(app->GetWorld());
            }
            return { {"steppedFrames", frames}, {"physicsBodies", app->GetPhysics().GetBodyCount()} };
        }
    });

    // -------------------------------------------------------------------------
    // 9. 游戏导出（project.export_game）
    // -------------------------------------------------------------------------
    Register({
        "project.export_game", "导出剔除编辑器的纯发布可执行游戏包",
        { {"gameName", "string"}, {"entryScene", "string"}, {"outputDir", "string"}, {"smokeTest", "bool?"} },
        [](const Json& p) -> Json {
            ExportOptions opt;
            opt.gameName = p.value("gameName", "VIPTERRAGame");
            opt.entryScene = p.value("entryScene", "scenes/main.vscene");
            opt.outputDir = p.value("outputDir", "export_test");
            if (p.contains("projectSourceDir")) opt.projectSourceDir = p["projectSourceDir"].get<std::string>();
            opt.runSmokeTest = p.value("smokeTest", false);
            if (p.contains("smokeTestFrames")) opt.smokeTestFrames = p["smokeTestFrames"].get<int>();

            const ExportReport rep = GameExporter::Export(opt);
            if (!rep.ok) throw std::runtime_error(rep.message);
            return {
                {"exported", true},
                {"executable", rep.exportedExecutablePath},
                {"projectManifest", rep.projectManifestPath},
                {"copiedAssets", rep.copiedAssetFiles},
                {"smokeTestPassed", rep.smokeTestPassed}
            };
        }
    });

    // -------------------------------------------------------------------------
    // 10. 新建游戏脚手架与高级引擎域（project.create_game / anim.* / voxel.* / terrain.* / ballistics.* / net.*）
    // -------------------------------------------------------------------------
    Register({
        "project.create_game", "在并行 games/<name> 目录下创建纯净空白游戏工程脚手架",
        { {"name", "string"}, {"baseDir", "string?"} },
        [](const Json& p) -> Json {
            const std::string name = p.at("name").get<std::string>();
            if (!IsSafeProjectDirName(name)) {
                throw std::invalid_argument("非法的游戏工程名称（禁止路径穿越、分隔符或系统保留名）: " + name);
            }
            const std::string base = p.value("baseDir", FileSystem::NormalizePath(FileSystem::GetEngineRoot() + "/../games"));
            const std::filesystem::path projRoot = std::filesystem::u8path(base) / std::filesystem::u8path(name);
            static const char* kDirs[] = {
                "assets/models", "assets/textures", "assets/ui",
                "assets/audio", "assets/scenes", "assets/scripts"
            };
            for (const char* sub : kDirs) {
                std::filesystem::create_directories(projRoot / sub);
            }
            ProjectConfig cfg;
            cfg.name = name;
            cfg.entryScene.clear();
            const std::string manifestPath = FileSystem::NormalizePath((projRoot / "project.vipproj").u8string());
            const Result r = ProjectConfig::SaveToFile(manifestPath, cfg);
            if (!r.ok) throw std::runtime_error(r.message);
            return {
                {"created", true},
                {"projectDir", FileSystem::NormalizePath(projRoot.u8string())},
                {"manifestPath", manifestPath}
            };
        }
    });
    Register({
        "anim.play", "播放目标实体上的骨骼动画片段",
        { {"name", "string"}, {"clip", "string"}, {"loop", "bool?"}, {"speed", "number?"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("目标实体不存在");
            auto& ac = app->GetWorld().GetOrAddComponent<AnimatorComponent>(e);
            ac.currentClip = p.at("clip").get<std::string>();
            ac.currentTime = 0.0f;
            ac.playing = true;
            if (p.contains("loop")) ac.loop = p["loop"].get<bool>();
            if (p.contains("speed")) ac.playbackSpeed = p["speed"].get<float>();
            return { {"playing", true}, {"clip", ac.currentClip} };
        }
    });
    Register({
        "anim.crossfade", "平滑交叉淡入过渡至新动画片段",
        { {"name", "string"}, {"clip", "string"}, {"duration", "number?"}, {"loop", "bool?"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            auto* ac = app->GetWorld().GetComponent<AnimatorComponent>(e);
            if (!ac) throw std::runtime_error("实体缺少 AnimatorComponent");
            ac->CrossFade(p.at("clip").get<std::string>(), p.value("duration", 0.2f), p.value("loop", true));
            return { {"crossfading", true} };
        }
    });
    Register({
        "voxel.generate_chunk", "生成体素地形区块并更新光照与网格",
        { {"cx", "int"}, {"cz", "int"}, {"seed", "int?"} },
        [app](const Json& p) -> Json {
            app->GetVoxels().BuildDefaultAtlas(app->GetAssets(), &app->GetRenderer());
            const int cx = p.at("cx").get<int>();
            const int cz = p.at("cz").get<int>();
            app->GetVoxels().GenerateChunkTerrain(cx, cz, static_cast<std::uint32_t>(p.value("seed", 1337)));
            app->GetVoxels().RecomputeLightingForChunk(cx, cz);
            app->GetVoxels().SyncToWorld(app->GetWorld(), app->GetAssets(), &app->GetRenderer(), &app->GetPhysics());
            return { {"chunkCount", app->GetVoxels().GetChunkCount()} };
        }
    });
    Register({
        "voxel.set_block", "设置指定整型体素世界坐标的方块 ID",
        { {"x", "int"}, {"y", "int"}, {"z", "int"}, {"id", "int"} },
        [app](const Json& p) -> Json {
            const bool ok = app->GetVoxels().SetBlock(
                p.at("x").get<int>(), p.at("y").get<int>(), p.at("z").get<int>(),
                static_cast<BlockId>(p.at("id").get<int>())
            );
            app->GetVoxels().SyncToWorld(app->GetWorld(), app->GetAssets(), &app->GetRenderer(), &app->GetPhysics());
            return { {"set", ok} };
        }
    });
    Register({
        "voxel.get_block", "查询指定世界体素坐标的方块与光照值",
        { {"x", "int"}, {"y", "int"}, {"z", "int"} },
        [app](const Json& p) -> Json {
            const int x = p.at("x").get<int>(), y = p.at("y").get<int>(), z = p.at("z").get<int>();
            return {
                {"blockId", app->GetVoxels().GetBlock(x, y, z)},
                {"sunLight", app->GetVoxels().GetSunLight(x, y, z)},
                {"blockLight", app->GetVoxels().GetBlockLight(x, y, z)}
            };
        }
    });
    Register({
        "voxel.raycast", "沿指定起点与方向执行 3D DDA 体素射线拾取",
        { {"origin", "vec3"}, {"direction", "vec3"}, {"maxDistance", "number?"} },
        [app](const Json& p) -> Json {
            const VoxelRaycastHit h = app->GetVoxels().Raycast(ReadVec3Param(p, "origin"), ReadVec3Param(p, "direction"), p.value("maxDistance", 64.0f));
            return {
                {"hit", h.hit},
                {"blockId", h.blockId},
                {"blockPos", {h.blockPos.x, h.blockPos.y, h.blockPos.z}},
                {"placePos", {h.placePos.x, h.placePos.y, h.placePos.z}}
            };
        }
    });
    Register({
        "terrain.sample_height", "采样地形实体的精确世界高度",
        { {"name", "string"}, {"x", "number"}, {"z", "number"} },
        [app](const Json& p) -> Json {
            const Entity e = ResolveTargetEntity(app->GetWorld(), p);
            if (!app->GetWorld().IsAlive(e)) throw std::runtime_error("地形实体不存在");
            return { {"height", TerrainSystem::SampleHeight(app->GetWorld(), e, p.at("x").get<float>(), p.at("z").get<float>())} };
        }
    });
    Register({
        "ballistics.fire", "发射一枚物理弹丸（支持空气阻力、重力下坠与部位爆头判定）",
        { {"origin", "vec3"}, {"direction", "vec3"}, {"speed", "number?"}, {"damage", "number?"} },
        [app](const Json& p) -> Json {
            ProjectileDesc pd;
            pd.origin = ReadVec3Param(p, "origin");
            pd.direction = ReadVec3Param(p, "direction");
            pd.muzzleSpeed = p.value("speed", 880.0f);
            pd.baseDamage = p.value("damage", 42.0f);
            const std::uint32_t id = app->GetBallistics().SpawnProjectile(pd);
            return { {"projectileId", id} };
        }
    });
    Register({
        "zone.shrink", "启动 PUBG 安全区/毒圈向目标中心收缩",
        { {"targetCenter", "vec2?"}, {"targetRadius", "number"}, {"duration", "number"}, {"dps", "number?"} },
        [app](const Json& p) -> Json {
            Vec2 tc(0.0f);
            if (p.contains("targetCenter") && p["targetCenter"].is_array() && p["targetCenter"].size() >= 2) {
                tc = Vec2(p["targetCenter"][0].get<float>(), p["targetCenter"][1].get<float>());
            }
            app->GetBallistics().GetPlayZone().StartShrink(tc, p.at("targetRadius").get<float>(), p.at("duration").get<float>(), p.value("dps", 2.0f));
            return { {"active", true}, {"currentRadius", app->GetBallistics().GetPlayZone().currentRadius} };
        }
    });
    Register({
        "net.status", "查询当前 UDP 多人联机角色、端口与连接对端数量",
        Json::object(),
        [app](const Json&) -> Json {
            return {
                {"role", static_cast<int>(app->GetNetwork().GetRole())},
                {"boundPort", app->GetNetwork().GetBoundPort()},
                {"peers", app->GetNetwork().GetConnectedPeerCount()}
            };
        }
    });

    // -------------------------------------------------------------------------
    // 11. 开放世界 / MC 1.14.4 / ARPG 新增能力指令集
    // -------------------------------------------------------------------------
    Register({
        "voxel.set_block_state", "设置指定体素世界坐标的方块 ID 与 16 位状态 meta",
        { {"x", "int"}, {"y", "int"}, {"z", "int"}, {"id", "int"}, {"meta", "int?"} },
        [app](const Json& p) -> Json {
            const bool ok = app->GetVoxels().SetBlockState(
                p.at("x").get<int>(), p.at("y").get<int>(), p.at("z").get<int>(),
                static_cast<BlockId>(p.at("id").get<int>()),
                static_cast<std::uint16_t>(p.value("meta", 0))
            );
            app->GetVoxels().SyncToWorld(app->GetWorld(), app->GetAssets(), &app->GetRenderer(), &app->GetPhysics());
            return { {"set", ok} };
        }
    });
    Register({
        "voxel.step_tick", "推进一步体素世界游戏刻（计划刻/随机刻/流体/红石）",
        { {"randomTicksPerSection", "int?"} },
        [app](const Json& p) -> Json {
            const VoxelTickResult r = app->GetVoxels().StepSimulationTick(static_cast<std::uint32_t>(p.value("randomTicksPerSection", 3)));
            app->GetVoxels().SyncToWorld(app->GetWorld(), app->GetAssets(), &app->GetRenderer(), &app->GetPhysics());
            return {
                {"tick", r.currentTick},
                {"scheduledCount", r.scheduledEvents.size()},
                {"randomCount", r.randomEvents.size()},
                {"fluidUpdated", r.fluidUpdated.size()},
                {"redstoneUpdated", r.redstoneUpdated.size()}
            };
        }
    });
    Register({
        "voxel.set_dimension", "切换体素世界维度（0=主世界, -1=下界, 1=末地）",
        { {"dimension", "int"} },
        [app](const Json& p) -> Json {
            app->GetVoxels().SetDimension(p.at("dimension").get<int>(), &app->GetWorld());
            app->GetVoxels().SyncToWorld(app->GetWorld(), app->GetAssets(), &app->GetRenderer(), &app->GetPhysics());
            return { {"dimension", app->GetVoxels().GetDimension()}, {"chunkCount", app->GetVoxels().GetChunkCount()} };
        }
    });
    Register({
        "renderer.set_sky_atmosphere", "配置程序化大气昼夜天空与全局天光倍率",
        { {"procedural", "bool"}, {"timeOfDay", "number?"}, {"sunDir", "vec3?"}, {"skyLightMultiplier", "number?"} },
        [app](const Json& p) -> Json {
            auto& s = app->GetRenderer().GetSettings();
            s.skyMode = p.at("procedural").get<bool>() ? SkyMode::ProceduralAtmosphere : SkyMode::HdriCubemap;
            if (p.contains("timeOfDay")) s.skyTimeOfDay = p["timeOfDay"].get<float>();
            if (p.contains("sunDir")) s.sunDirection = ReadVec3Param(p, "sunDir", s.sunDirection);
            if (p.contains("skyLightMultiplier")) {
                s.skyLightMultiplier = p["skyLightMultiplier"].get<float>();
                app->GetVoxels().SetSkyLightMultiplier(s.skyLightMultiplier);
            }
            return { {"skyMode", static_cast<int>(s.skyMode)}, {"timeOfDay", s.skyTimeOfDay} };
        }
    });
    Register({
        "nav.find_voxel_path", "计算 3D 体素 A* 导航路径",
        { {"start", "vec3"}, {"goal", "vec3"}, {"mode", "int?"} },
        [app](const Json& p) -> Json {
            const Vec3 s = ReadVec3Param(p, "start");
            const Vec3 g = ReadVec3Param(p, "goal");
            VoxelPathParams vp;
            vp.mode = static_cast<VoxelMoveMode>(p.value("mode", 0));
            const auto path = NavigationSystem::FindVoxelPath(
                app->GetVoxels(),
                IVec3(static_cast<int>(std::floor(s.x)), static_cast<int>(std::floor(s.y)), static_cast<int>(std::floor(s.z))),
                IVec3(static_cast<int>(std::floor(g.x)), static_cast<int>(std::floor(g.y)), static_cast<int>(std::floor(g.z))),
                vp
            );
            Json arr = Json::array();
            for (const Vec3& pt : path) arr.push_back({pt.x, pt.y, pt.z});
            return { {"found", !path.empty()}, {"waypoints", std::move(arr)} };
        }
    });
    Register({
        "combat.register_reaction", "注册数据驱动的元素/标签反应规则",
        { {"name", "string"}, {"aura", "string"}, {"trigger", "string"}, {"multiplier", "number?"}, {"bonusDamage", "number?"} },
        [app](const Json& p) -> Json {
            TagReactionDef def;
            def.name = p.at("name").get<std::string>();
            def.auraTag = p.at("aura").get<std::string>();
            def.triggerTag = p.at("trigger").get<std::string>();
            def.damageMultiplier = p.value("multiplier", 1.0f);
            def.bonusFlatDamage = p.value("bonusDamage", 0.0f);
            app->GetCombat().RegisterReaction(std::move(def));
            return { {"registered", true} };
        }
    });
    Register({
        "combat.apply_damage", "对目标实体执行统一战斗伤害与反应结算",
        { {"target", "string"}, {"damage", "number"}, {"element", "string?"} },
        [app](const Json& p) -> Json {
            const Entity target = app->GetWorld().FindEntityByName(p.at("target").get<std::string>());
            if (!app->GetWorld().IsAlive(target)) throw std::runtime_error("目标实体不存在");
            DamageRequest req;
            req.target = target;
            req.rawDamage = p.at("damage").get<float>();
            req.elementTag = p.value("element", "Physical");
            const DamageEvent ev = app->GetCombat().ApplyDamage(app->GetWorld(), req, &app->GetPhysics(), &app->GetEventBus());
            return {
                {"finalDamage", ev.finalDamage},
                {"isCrit", ev.isCrit},
                {"killed", ev.killed},
                {"reaction", ev.reactionTriggered}
            };
        }
    });
    Register({
        "quest.update_objective", "推进指定任务目标进度",
        { {"questId", "string"}, {"objectiveId", "string"}, {"addCount", "int?"} },
        [app](const Json& p) -> Json {
            const bool ok = app->GetQuests().UpdateObjective(
                p.at("questId").get<std::string>(), p.at("objectiveId").get<std::string>(), p.value("addCount", 1)
            );
            return { {"updated", ok}, {"state", static_cast<int>(app->GetQuests().GetQuestState(p.at("questId").get<std::string>()))} };
        }
    });
    Register({
        "save.write_slot", "保存当前世界场景快照至版本化校验和存档槽位",
        { {"path", "string"} },
        [app](const Json& p) -> Json {
            const Result r = SaveSystem::SaveJson(p.at("path").get<std::string>(), 1u, SceneSerializer::SerializeWorld(app->GetWorld()));
            if (!r.ok) throw std::runtime_error(r.message);
            return { {"saved", true} };
        }
    });
}

} // namespace vipterra::editor
