#pragma once
/**
 * @file EditorCommandRegistry.h
 * @brief 编辑器 AI 原生结构化命令总线（JSON-RPC 2.0 + 自描述能力 Schema）
 * @details
 *  将编辑器所有功能统一暴露为可编程、可组合的结构化命令，供以下三方共同调用：
 *   1. 编辑器 UI 菜单与工具栏；
 *   2. AI 自动化代理（Batch / Stdio / Local HTTP JSON-RPC）；
 *   3. 自动化端到端测试。
 */

#include "vipterra/editor/TransformGizmo.h"
#include "vipterra/editor/UndoRedo.h"
#include "vipterra/runtime/EngineApp.h"

#include <nlohmann/json.hpp>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra::editor {

using Json = nlohmann::json;

struct CommandDescriptor {
    std::string name;
    std::string description;
    Json paramsSchema;
    std::function<Json(const Json& params)> handler;
};

struct EditorStateRefs {
    EngineApp* app = nullptr;
    TransformGizmo* gizmo = nullptr;
    UndoRedoStack* undoStack = nullptr;
    Entity* selectedEntity = nullptr;
    CameraViewOverride* editorCamera = nullptr;
    Vec3* editorCamPos = nullptr;
    float* editorCamYaw = nullptr;
    float* editorCamPitch = nullptr;
    bool* isPlaying = nullptr;
    bool* isPaused = nullptr;
};

class EditorCommandRegistry {
public:
    void RegisterDefaults(const EditorStateRefs& refs);
    void Register(CommandDescriptor descriptor);

    /// 执行单个结构化命令，返回 { "ok": bool, "result": ..., "error": ... }
    Json Execute(const std::string& method, const Json& params = Json::object());

    /// 处理完整的 JSON-RPC 2.0 请求对象（支持单个对象或批量数组）
    Json HandleJsonRpc(const Json& request);

    /// 导出所有已注册命令的能力自描述清单（供 AI 代理动态发现 API）
    Json DescribeCapabilities() const;

    bool HasCommand(const std::string& method) const;

private:
    std::unordered_map<std::string, CommandDescriptor> m_commands;
};

} // namespace vipterra::editor
