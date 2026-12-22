/**
 * @file EngineApp.cpp
 * @brief VIPTERRA 核心运行时宿主生命周期与主循环实现
 */

#include "vipterra/runtime/EngineApp.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/rhi/ShaderCompiler.h"

#include <algorithm>

namespace vipterra {

EngineApp::~EngineApp() {
    Shutdown();
}

bool EngineApp::Initialize(const EngineConfig& config) {
    if (m_initialized) return true;
    m_config = config;
    m_simulationRunning = config.startPlaying;
    m_quitRequested = false;
    m_executedFrames = 0;

    // 1. 平台窗口（或 Headless 无窗口模式）
    WindowConfig winCfg;
    winCfg.title = config.project.name;
    winCfg.width = config.project.windowWidth;
    winCfg.height = config.project.windowHeight;
    winCfg.headless = config.headless;
    winCfg.vsync = config.project.vsync;
    if (!m_window.Initialize(winCfg)) {
        VIPTERRA_LOG_ERROR("EngineApp", "Window initialization failed");
        return false;
    }

    // 2. NVRHI + Vulkan 上下文
    VulkanContextConfig vkCfg;
    vkCfg.headless = config.headless;
    vkCfg.enableValidation = config.enableValidation;
    vkCfg.vsync = config.project.vsync;
    vkCfg.appName = config.project.name;
    if (!m_vulkan.Initialize(&m_window, vkCfg)) {
        VIPTERRA_LOG_ERROR("EngineApp", "Vulkan RHI initialization failed");
        Shutdown();
        return false;
    }

    // 3. 3D PBR 渲染器
    const std::uint32_t rw = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
    const std::uint32_t rh = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
    if (!m_renderer.Initialize(&m_vulkan, &m_assets, rw, rh)) {
        VIPTERRA_LOG_ERROR("EngineApp", "SceneRenderer initialization failed");
        Shutdown();
        return false;
    }
    m_renderer.GetSettings() = config.project.renderDefaults;

    // 4. 3D 物理引擎
    if (!m_physics.Initialize(&m_eventBus, &m_assets)) {
        VIPTERRA_LOG_ERROR("EngineApp", "PhysicsWorld initialization failed");
        Shutdown();
        return false;
    }

    // 5. 3D 音频系统
    if (!m_audio.Initialize(config.enableAudioNullFallback)) {
        VIPTERRA_LOG_WARN("EngineApp", "AudioEngine initialization failed, continuing without audio");
    }

    // 6. Lua 脚本系统
    ScriptContext sctx;
    sctx.world = &m_world;
    sctx.physics = &m_physics;
    sctx.audio = &m_audio;
    sctx.input = &m_window.GetInput();
    sctx.clock = &m_clock;
    sctx.assets = &m_assets;
    sctx.renderer = &m_renderer;
    sctx.window = &m_window;
    sctx.voxels = &m_voxels;
    sctx.terrain = &m_terrain;
    sctx.ballistics = &m_ballistics;
    sctx.particles = &m_particles;
    sctx.ui = &m_uiCanvas;
    sctx.net = &m_network;
    sctx.eventBus = &m_eventBus;
    sctx.navigation = &m_navigation;
    sctx.ai = &m_ai;
    sctx.streamer = &m_streamer;
    sctx.combat = &m_combat;
    sctx.inventory = &m_inventory;
    sctx.camera = &m_camera;
    sctx.quests = &m_quests;
    if (!m_scripts.Initialize(sctx)) {
        VIPTERRA_LOG_ERROR("EngineApp", "ScriptEngine initialization failed");
        Shutdown();
        return false;
    }

    // 7. 设置当前游戏项目根目录并加载初始场景
    if (!config.projectPath.empty()) {
        const std::string resolvedProj = FileSystem::ResolveAssetPath(config.projectPath);
        const fs::path projParent = fs::u8path(resolvedProj).parent_path();
        if (!projParent.empty() && FileSystem::Exists(projParent.u8string())) {
            FileSystem::SetProjectRoot(projParent.u8string());
        }
    }
    const std::string sceneToLoad = !config.sceneOverride.empty() ? config.sceneOverride : config.project.entryScene;
    if (!sceneToLoad.empty() && FileSystem::Exists(FileSystem::ResolveAssetPath(sceneToLoad))) {
        const Result lr = SceneSerializer::LoadScene(m_world, sceneToLoad);
        if (lr.ok) {
            m_activeScenePath = FileSystem::NormalizePath(sceneToLoad);
            VIPTERRA_LOG_INFO("EngineApp", "Loaded initial scene: ", m_activeScenePath);
        } else {
            VIPTERRA_LOG_WARN("EngineApp", "Failed to load initial scene: ", lr.message);
        }
    }

    // 8. 挂载可选编辑器覆盖层
    if (m_overlay && !m_overlay->OnAttach(*this)) {
        VIPTERRA_LOG_ERROR("EngineApp", "Editor overlay attachment failed");
        Shutdown();
        return false;
    }

    m_clock.Reset();
    m_initialized = true;
    VIPTERRA_LOG_INFO("EngineApp", "VIPTERRA engine started (", config.project.name, ")");
    return true;
}

void EngineApp::SetOverlay(IEngineOverlay* overlay) {
    m_overlay = overlay;
}

void EngineApp::SetSimulationRunning(bool running) {
    m_simulationRunning = running;
}

void EngineApp::CapturePlayModeSnapshot() {
    m_playSnapshotJson = SceneSerializer::SerializeWorld(m_world).dump();
    m_physics.ResetBodies();
    m_scripts.ResetInstances();
    m_scripts.SyncScripts();
}

void EngineApp::RestorePlayModeSnapshot() {
    m_audio.StopAll();
    m_physics.ResetBodies();
    m_scripts.ResetInstances();
    if (!m_playSnapshotJson.empty()) {
        try {
            const Json doc = Json::parse(m_playSnapshotJson);
            SceneSerializer::DeserializeWorld(m_world, doc);
        } catch (const std::exception& ex) {
            VIPTERRA_LOG_ERROR("EngineApp", "Failed to restore play-mode snapshot: ", ex.what());
        }
        m_playSnapshotJson.clear();
    }
}

bool EngineApp::TickFrame(float fixedDtOverride) {
    if (!m_initialized || m_quitRequested) return false;

    m_window.PollEvents();
    if (m_window.ShouldClose()) {
        m_quitRequested = true;
        return false;
    }

    // 窗口最小化时跳过渲染与交换链操作，避免零尺寸表面错误
    if (!m_vulkan.IsHeadless() && m_window.IsMinimized()) {
        return true;
    }

    auto recreateSwapChain = [&](std::uint32_t w, std::uint32_t h) {
        if (w == 0 || h == 0) return;
        if (m_overlay) m_overlay->OnBeforeSwapChainResize();
        m_renderer.ClearBackBufferCache();
        m_vulkan.ResizeSwapChain(w, h);
        if (!m_overlay) {
            m_renderer.Resize(w, h);
        }
    };

    // 处理窗口 Resize（重建交换链与渲染目标）
    if (m_window.WasResized() && !m_vulkan.IsHeadless()) {
        m_window.ClearResizedFlag();
        const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
        const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
        recreateSwapChain(w, h);
    }

    float dt = 0.0f;
    if (fixedDtOverride > 0.0f) {
        m_clock.StepManual(fixedDtOverride);
        dt = m_clock.DeltaTime();
    } else {
        dt = m_clock.Tick(0.1f);
    }

    m_renderer.SetElapsedTime(m_clock.ElapsedTime());
    m_network.Poll(dt);
    m_uiCanvas.BeginFrame(
        static_cast<float>(std::max(1u, m_renderer.GetStats().viewportWidth > 0 ? m_renderer.GetStats().viewportWidth : static_cast<std::uint32_t>(std::max(1, m_window.GetWidth())))),
        static_cast<float>(std::max(1u, m_renderer.GetStats().viewportHeight > 0 ? m_renderer.GetStats().viewportHeight : static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()))))
    );

    if (m_overlay) {
        m_overlay->OnUpdate(dt);
    }

    const bool doSim = m_overlay ? m_overlay->ShouldSimulateGame() : m_simulationRunning;
    if (doSim) {
        if (m_streamer.IsEnabled()) {
            Vec3 viewerPos(0.0f);
            const Entity camEnt = m_world.GetPrimaryCamera();
            if (m_world.IsAlive(camEnt)) {
                if (const auto* ctf = m_world.GetComponent<TransformComponent>(camEnt)) viewerPos = ctf->GetWorldPosition();
            }
            m_streamer.Update(m_world, viewerPos);
        }
        m_terrain.Update(m_world, m_assets, &m_renderer, &m_physics);
        // 物理固定步长推进 + 弹道求解 + 按实际固定步数派发脚本回调
        const int fixedSteps = m_physics.Step(m_world, dt);
        m_ballistics.Update(m_world, m_physics, &m_eventBus, dt);
        m_navigation.Update(m_world, &m_physics, dt);
        m_ai.Update(m_world, dt, m_renderer.GetSettings().skyTimeOfDay);
        m_combat.Update(m_world, dt, &m_eventBus);
        const auto events = m_physics.DrainEvents();
        for (int s = 0; s < fixedSteps; ++s) {
            m_scripts.OnFixedUpdate(m_physics.GetFixedTimeStep());
        }
        m_scripts.DispatchPhysicsEvents(events);
        m_scripts.OnUpdate(dt);
        m_particles.Update(m_world, dt);
        m_animation.Update(m_world, m_assets, dt);
        m_camera.Update(m_world, &m_physics, &m_voxels, dt);
        m_audio.UpdateMusicFade(dt);
        m_audio.Update(m_world);
    } else {
        m_terrain.Update(m_world, m_assets, &m_renderer, nullptr);
        TransformSystem::UpdateAll(m_world);
    }

    std::uint32_t imageIndex = 0;
    const bool frameReady = m_vulkan.BeginFrame(imageIndex);
    if (!frameReady) {
        if (!m_vulkan.IsHeadless()) {
            const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
            const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
            recreateSwapChain(w, h);
        }
        return true;
    }

    CameraViewOverride camOverride;
    DebugDraw debugDraw;
    if (m_overlay) {
        m_overlay->OnBeforeSceneRender(camOverride, debugDraw);
    }

    m_renderer.RenderScene(
        m_world,
        camOverride.enabled ? &camOverride : nullptr,
        &debugDraw,
        &m_particles,
        &m_uiCanvas
    );

    if (!m_vulkan.IsHeadless()) {
        nvrhi::TextureHandle backBuffer = m_vulkan.GetCurrentBackBuffer();
        if (m_overlay && !m_overlay->ShouldRenderDirectlyToBackBuffer()) {
            m_overlay->OnRenderUI(backBuffer);
        } else {
            m_renderer.CopyToBackBuffer(backBuffer);
        }
    }

    if (!m_vulkan.EndFrame() && !m_vulkan.IsHeadless()) {
        const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
        const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
        recreateSwapChain(w, h);
    }
    ++m_executedFrames;

    if (m_config.maxFrames > 0 && m_executedFrames >= m_config.maxFrames) {
        m_quitRequested = true;
    }
    return true;
}

int EngineApp::Run() {
    if (!m_initialized) return 1;
    while (!m_quitRequested) {
        if (!TickFrame()) break;
    }
    return 0;
}

void EngineApp::Shutdown() {
    if (!m_initialized) return;

    if (m_overlay) {
        m_overlay->OnDetach();
        m_overlay = nullptr;
    }

    // 严格按初始化逆序释放全部子系统
    m_scripts.Shutdown();
    m_quests.Clear();
    m_inventory.Clear();
    m_combat.ClearReactions();
    m_ai.Clear();
    m_streamer.Clear(&m_world);
    m_network.Disconnect();
    m_particles.Clear();
    m_ballistics.Clear();
    m_voxels.ClearAllDimensions(&m_world);
    m_audio.Shutdown();
    m_physics.Shutdown();
    m_renderer.ClearBackBufferCache();
    m_renderer.Shutdown();
    m_assets.Clear();
    m_world.Clear();
    m_vulkan.Shutdown();
    m_window.Shutdown();

    m_initialized = false;
    VIPTERRA_LOG_INFO("EngineApp", "VIPTERRA engine shut down safely");
}

} // namespace vipterra
