#pragma once
/**
 * @file ScriptEngine.h
 * @brief 基于 Lua 5.4.8 + sol2 的脚本与游戏行为系统
 * @details
 *  完整能力：
 *   - 生命周期钩子：on_create / on_start / on_update(dt) / on_fixed_update(dt) / on_destroy
 *   - 物理事件回调：on_collision_enter / on_collision_exit / on_trigger_enter / on_trigger_exit
 *   - 全模块 API 绑定：Math / World / Entity / Physics / Audio / Input / Renderer / Time / Log
 *   - 安全沙盒：任何 Lua 语法或运行时错误均被捕获记录日志，绝不崩溃引擎
 */

#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/Clock.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/platform/Input.h"

#include <memory>
#include <string>

namespace vipterra {

class AssetManager;
class SceneRenderer;
class Window;
class VoxelWorld;
class TerrainSystem;
class BallisticsSystem;
class ParticleSystem;
class UiCanvas;
class NetworkManager;
class EventBus;
class NavigationSystem;
class AiSystem;
class WorldStreamer;
class CombatSystem;
class InventoryRegistry;
class CameraSystem;
class QuestSystem;
class LocalizationSystem;

struct ScriptContext {
    World* world = nullptr;
    PhysicsWorld* physics = nullptr;
    AudioEngine* audio = nullptr;
    Input* input = nullptr;
    Clock* clock = nullptr;
    AssetManager* assets = nullptr;
    SceneRenderer* renderer = nullptr;
    Window* window = nullptr;
    VoxelWorld* voxels = nullptr;
    TerrainSystem* terrain = nullptr;
    BallisticsSystem* ballistics = nullptr;
    ParticleSystem* particles = nullptr;
    UiCanvas* ui = nullptr;
    NetworkManager* net = nullptr;
    EventBus* eventBus = nullptr;
    NavigationSystem* navigation = nullptr;
    AiSystem* ai = nullptr;
    WorldStreamer* streamer = nullptr;
    CombatSystem* combat = nullptr;
    InventoryRegistry* inventory = nullptr;
    CameraSystem* camera = nullptr;
    QuestSystem* quests = nullptr;
    LocalizationSystem* localization = nullptr;
};

class ScriptEngine {
public:
    ScriptEngine();
    ~ScriptEngine();

    ScriptEngine(const ScriptEngine&) = delete;
    ScriptEngine& operator=(const ScriptEngine&) = delete;

    bool Initialize(const ScriptContext& ctx);
    void Shutdown();

    /// 启动/同步全部新挂载 ScriptComponent 的实体
    void SyncScripts();

    /// 帧更新与固定步长更新
    void OnUpdate(float deltaTime);
    void OnFixedUpdate(float fixedDeltaTime);

    /// 派发物理碰撞与触发器事件到相关实体的 Lua 回调
    void DispatchPhysicsEvents(const std::vector<PhysicsContactEvent>& events);

    /// 通知实体即将销毁
    void NotifyEntityDestroyed(Entity entity);

    /// 热重载全部脚本组件
    void ReloadAllScripts();

    /// 直接执行一段 Lua 代码（供 AI JSON-RPC script.exec 与单元测试使用）
    Result ExecuteString(const std::string& luaCode);

    /// 执行磁盘上的 Lua 文件
    Result ExecuteFile(const std::string& path);

    /// 获取 Lua 全局变量值（字符串化，方便测试与自动化断言）
    std::string GetGlobalString(const std::string& varName) const;
    bool GetGlobalBool(const std::string& varName, bool fallback = false) const;
    double GetGlobalNumber(const std::string& varName, double fallback = 0.0) const;

    std::uint32_t GetErrorCount() const noexcept { return m_errorCount; }
    void ClearErrorCount() noexcept { m_errorCount = 0; }
    const std::string& GetLastError() const noexcept { return m_lastError; }

    /// 清理所有实体绑定状态（场景切换时调用）
    void ResetInstances();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    ScriptContext m_ctx;
    std::uint32_t m_errorCount = 0;
    std::string m_lastError;
    bool m_initialized = false;
};

} // namespace vipterra
