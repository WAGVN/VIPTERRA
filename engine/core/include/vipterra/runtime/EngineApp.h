#pragma once
/**
 * @file EngineApp.h
 * @brief VIPTERRA 核心运行时宿主（支持纯发布无编辑器运行与嵌入编辑器运行）
 * @details 通过 IEngineOverlay 钩子彻底解耦运行时与编辑器：发布构建不链接任何编辑器/ImGui 代码
 */

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/Clock.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/gameplay/CombatSystem.h"
#include "vipterra/gameplay/InventorySystem.h"
#include "vipterra/gameplay/QuestSystem.h"
#include "vipterra/localization/LocalizationSystem.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/platform/Window.h"
#include "vipterra/renderer/DebugDraw.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/runtime/ProjectConfig.h"
#include "vipterra/script/ScriptEngine.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/ui/UiCanvas.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <atomic>
#include <optional>
#include <string>

namespace vipterra {

class EngineApp;

/// 编辑器覆盖层抽象接口（由 vipterra_editor_lib 实现，核心库绝不包含 ImGui）
class IEngineOverlay {
public:
    virtual ~IEngineOverlay() = default;
    virtual bool OnAttach(EngineApp& app) = 0;
    virtual void OnDetach() = 0;
    virtual void OnUpdate(float deltaTime) = 0;
    virtual void OnBeforeSceneRender(CameraViewOverride& outCameraOverride, DebugDraw& outDebugDraw) = 0;
    virtual void OnRenderUI(nvrhi::ITexture* backBuffer) = 0;
    virtual void OnBeforeSwapChainResize() {}
    virtual bool ShouldSimulateGame() const = 0;
    virtual bool ShouldRenderDirectlyToBackBuffer() const { return false; }
};

struct VoxelStreamingConfig {
    bool enabled = false;
    int loadRadiusChunks = 4;
    int unloadRadiusChunks = 6;
    std::uint32_t seed = 1337u;
    int maxNewChunksPerFrame = 2;
    int maxSyncChunksPerFrame = 2;
    bool strictCircle = false;
};

struct EngineConfig {
    ProjectConfig project;
    std::string projectPath;
    std::string sceneOverride;
    bool headless = false;
#ifdef NDEBUG
    bool enableValidation = false;
#else
    bool enableValidation = true;
#endif
    bool enableAudioNullFallback = false;
    bool startPlaying = true;
    int maxFrames = -1; // >0 时运行指定帧数后自动退出（用于自动化冒烟测试）
    int maxFps = 0;     // >0 时覆盖项目帧率上限（仅非 headless 窗口主循环生效）
};

class EngineApp {
public:
    EngineApp() = default;
    ~EngineApp();

    EngineApp(const EngineApp&) = delete;
    EngineApp& operator=(const EngineApp&) = delete;

    bool Initialize(const EngineConfig& config);
    void Shutdown();

    /// 注册可选的编辑器覆盖层（发布态不调用）
    void SetOverlay(IEngineOverlay* overlay);

    /// 运行完整主循环
    int Run();

    /// 手动推进一帧（用于确定性测试、AI sim.step 与编辑器单步调试）
    bool TickFrame(float fixedDtOverride = -1.0f);

    /// 控制仿真状态
    void SetSimulationRunning(bool running);
    bool IsSimulationRunning() const noexcept { return m_simulationRunning; }

    /// 导出当前场景并重置物理/脚本（进入 Play 前后使用）
    void CapturePlayModeSnapshot();
    void RestorePlayModeSnapshot();

    /// 全局浮点原点偏移：同步平移 ECS、物理、体素、AI、导航、相机、弹道与粒子子系统
    void ShiftWorldOrigin(const Vec3& shiftDelta);

    // ---------------- 子系统访问器 ----------------
    World& GetWorld() noexcept { return m_world; }
    const World& GetWorld() const noexcept { return m_world; }
    AssetManager& GetAssets() noexcept { return m_assets; }
    Window& GetWindow() noexcept { return m_window; }
    VulkanContext& GetVulkan() noexcept { return m_vulkan; }
    SceneRenderer& GetRenderer() noexcept { return m_renderer; }
    PhysicsWorld& GetPhysics() noexcept { return m_physics; }
    AnimationSystem& GetAnimation() noexcept { return m_animation; }
    VoxelWorld& GetVoxels() noexcept { return m_voxels; }
    TerrainSystem& GetTerrain() noexcept { return m_terrain; }
    BallisticsSystem& GetBallistics() noexcept { return m_ballistics; }
    ParticleSystem& GetParticles() noexcept { return m_particles; }
    UiCanvas& GetUiCanvas() noexcept { return m_uiCanvas; }
    NetworkManager& GetNetwork() noexcept { return m_network; }
    AudioEngine& GetAudio() noexcept { return m_audio; }
    ScriptEngine& GetScripts() noexcept { return m_scripts; }
    NavigationSystem& GetNavigation() noexcept { return m_navigation; }
    AiSystem& GetAi() noexcept { return m_ai; }
    WorldStreamer& GetStreamer() noexcept { return m_streamer; }
    CombatSystem& GetCombat() noexcept { return m_combat; }
    InventoryRegistry& GetInventory() noexcept { return m_inventory; }
    CameraSystem& GetCamera() noexcept { return m_camera; }
    QuestSystem& GetQuests() noexcept { return m_quests; }
    LocalizationSystem& GetLocalization() noexcept { return m_localization; }
    Clock& GetClock() noexcept { return m_clock; }
    EventBus& GetEventBus() noexcept { return m_eventBus; }
    const EngineConfig& GetConfig() const noexcept { return m_config; }

    bool IsInitialized() const noexcept { return m_initialized; }
    void RequestQuit() noexcept { m_quitRequested = true; }
    std::string GetActiveScenePath() const noexcept { return m_activeScenePath; }
    void SetActiveScenePath(const std::string& p) { m_activeScenePath = p; }
    void SetVoxelStreamingConfig(const VoxelStreamingConfig& cfg) noexcept { m_voxelStreaming = cfg; }
    const VoxelStreamingConfig& GetVoxelStreamingConfig() const noexcept { return m_voxelStreaming; }

private:
    void ShutdownInternal();

    EngineConfig m_config;
    VoxelStreamingConfig m_voxelStreaming;
    bool m_autoOriginShift = false;
    float m_originShiftThreshold = 1024.0f;
    std::string m_activeScenePath;

    EventBus m_eventBus;
    Clock m_clock;
    World m_world;
    AssetManager m_assets;
    Window m_window;
    VulkanContext m_vulkan;
    SceneRenderer m_renderer;
    PhysicsWorld m_physics;
    AnimationSystem m_animation;
    VoxelWorld m_voxels;
    TerrainSystem m_terrain;
    BallisticsSystem m_ballistics;
    ParticleSystem m_particles;
    UiCanvas m_uiCanvas;
    NetworkManager m_network;
    AudioEngine m_audio;
    NavigationSystem m_navigation;
    AiSystem m_ai;
    WorldStreamer m_streamer;
    CombatSystem m_combat;
    InventoryRegistry m_inventory;
    CameraSystem m_camera;
    QuestSystem m_quests;
    LocalizationSystem m_localization;
    ScriptEngine m_scripts;

    IEngineOverlay* m_overlay = nullptr;
    std::optional<World::WorldSnapshot> m_playSnapshot;

    bool m_initialized = false;
    bool m_simulationRunning = true;
    bool m_quitRequested = false;
    int m_executedFrames = 0;
};

} // namespace vipterra
