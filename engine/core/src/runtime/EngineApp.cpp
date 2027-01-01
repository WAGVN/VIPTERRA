/**
 * @file EngineApp.cpp
 * @brief VIPTERRA 核心运行时宿主生命周期与主循环实现
 */

#include "vipterra/runtime/EngineApp.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/rhi/ShaderCompiler.h"

#include <algorithm>
#include <chrono>
#include <thread>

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
        ShutdownInternal();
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
        ShutdownInternal();
        return false;
    }

    // 3. 3D PBR 渲染器
    const std::uint32_t rw = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
    const std::uint32_t rh = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
    if (!m_renderer.Initialize(&m_vulkan, &m_assets, rw, rh)) {
        VIPTERRA_LOG_ERROR("EngineApp", "SceneRenderer initialization failed");
        ShutdownInternal();
        return false;
    }
    m_renderer.GetSettings() = config.project.renderDefaults;

    // 4. 3D 物理引擎
    if (!m_physics.Initialize(&m_eventBus, &m_assets)) {
        VIPTERRA_LOG_ERROR("EngineApp", "PhysicsWorld initialization failed");
        ShutdownInternal();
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
    sctx.localization = &m_localization;
    if (!m_scripts.Initialize(sctx)) {
        VIPTERRA_LOG_ERROR("EngineApp", "ScriptEngine initialization failed");
        ShutdownInternal();
        return false;
    }

    // 6b. 应用项目流式加载与持久化配置（默认全部关闭，可在 .vipproj 中显式启用）
    m_voxels.SetCleanupTargets(&m_assets, &m_renderer);
    m_streamer.SetResourceTargets(&m_assets, &m_renderer);
    {
        const auto& st = config.project.streaming;
        m_voxelStreaming.enabled = st.voxelEnabled;
        m_voxelStreaming.loadRadiusChunks = st.voxelLoadRadiusChunks;
        m_voxelStreaming.unloadRadiusChunks = st.voxelUnloadRadiusChunks;
        m_voxelStreaming.seed = st.voxelSeed;
        m_voxelStreaming.maxNewChunksPerFrame = st.voxelMaxNewChunksPerFrame;
        m_voxelStreaming.maxSyncChunksPerFrame = st.voxelMaxSyncChunksPerFrame;
        m_voxelStreaming.strictCircle = st.voxelStrictCircle;

        if (!st.persistenceDir.empty()) {
            m_voxels.SetPersistenceDirectory(st.persistenceDir + "/voxels");
            m_streamer.SetPersistenceDirectory(st.persistenceDir + "/cells");
        }
        if (st.worldEnabled) {
            m_streamer.Configure(st.cellSize, st.worldLoadRadius, st.worldUnloadRadius, st.worldMaxLoadsPerFrame);
            m_streamer.SetStreamShape(st.worldCircleShape ? StreamShape::Circle : StreamShape::Square);
        }
        m_autoOriginShift = st.autoOriginShift;
        m_originShiftThreshold = std::max(64.0f, st.originShiftThreshold);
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
        ShutdownInternal();
        return false;
    }

    m_clock.Reset();
    FrameProfiler::Instance().Reset();
    if (m_config.maxFps <= 0 && config.project.maxFps > 0) {
        m_config.maxFps = config.project.maxFps;
    }
    m_initialized = true;
    VIPTERRA_LOG_INFO(
        "EngineApp",
        "VIPTERRA v", VIPTERRA_VERSION_STRING,
        " (", VIPTERRA_BUILD_CONFIG, ", ", VIPTERRA_GIT_HASH, ") started (", config.project.name, ")"
    );
    return true;
}

void EngineApp::SetOverlay(IEngineOverlay* overlay) {
    m_overlay = overlay;
}

void EngineApp::SetSimulationRunning(bool running) {
    m_simulationRunning = running;
}

void EngineApp::CapturePlayModeSnapshot() {
    m_playSnapshot = m_world.CreateSnapshot();
    m_physics.ResetBodies();
    m_scripts.ResetInstances();
    m_scripts.SyncScripts();
}

void EngineApp::RestorePlayModeSnapshot() {
    m_audio.StopAll();
    m_physics.ResetBodies();
    m_scripts.ResetInstances();
    m_particles.Clear();
    m_ballistics.Clear();
    m_navigation.Clear();
    m_ai.Clear();
    if (m_playSnapshot.has_value()) {
        m_world.RestoreSnapshotMove(std::move(*m_playSnapshot));
        m_playSnapshot.reset();
    }
    TransformSystem::UpdateAll(m_world);
    m_physics.SyncBodies(m_world);
    m_renderer.InvalidateShadowCascades();
}

void EngineApp::ShiftWorldOrigin(const Vec3& shiftDelta) {
    WorldShiftTargets targets;
    targets.voxels = &m_voxels;
    targets.ai = &m_ai;
    targets.navigation = &m_navigation;
    targets.ballistics = &m_ballistics;
    targets.particles = &m_particles;
    targets.renderer = &m_renderer;
    m_streamer.ShiftWorldOrigin(m_world, shiftDelta, &m_physics, &targets);
    m_audio.ShiftOrigin(shiftDelta);
}

bool EngineApp::TickFrame(float fixedDtOverride) {
    if (!m_initialized || m_quitRequested) return false;
    const auto frameWallStart = std::chrono::steady_clock::now();
    FrameProfiler::Instance().BeginFrame();

    m_window.PollEvents();
    if (m_window.ShouldClose()) {
        m_quitRequested = true;
        FrameProfiler::Instance().EndFrame();
        return false;
    }

    // 窗口最小化时跳过渲染与交换链操作，避免零尺寸表面错误，并轻度休眠避免 CPU 100% 空转
    if (!m_vulkan.IsHeadless() && m_window.IsMinimized()) {
        FrameProfiler::Instance().EndFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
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
    {
        VIPTERRA_PROFILE_SCOPE(ProfileBucket::Network);
        m_network.Poll(dt);
    }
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
            const auto streamT0 = std::chrono::steady_clock::now();
            {
                VIPTERRA_PROFILE_SCOPE(ProfileBucket::Streamer);
                Vec3 viewerPos(0.0f);
                const Entity camEnt = m_world.GetPrimaryCamera();
                if (m_world.IsAlive(camEnt)) {
                    if (const auto* ctf = m_world.GetComponent<TransformComponent>(camEnt)) viewerPos = ctf->GetWorldPosition();
                }
                m_streamer.Update(m_world, viewerPos);
            }
            const float streamMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - streamT0).count();
            FrameProfiler::Instance().SetStreamingBudgetStats(
                streamMs,
                m_streamer.HasPendingAsyncLoads() ? 1u : 0u,
                static_cast<std::uint32_t>(m_streamer.GetLoadedCellCount())
            );
        }
        if (m_voxelStreaming.enabled) {
            Vec3 viewerPos(0.0f);
            const Entity camEnt = m_world.GetPrimaryCamera();
            if (m_world.IsAlive(camEnt)) {
                if (const auto* ctf = m_world.GetComponent<TransformComponent>(camEnt)) viewerPos = ctf->GetWorldPosition();
            }
            m_voxels.UpdateStreaming(
                viewerPos,
                m_voxelStreaming.loadRadiusChunks,
                m_voxelStreaming.unloadRadiusChunks,
                m_voxelStreaming.seed,
                &m_world,
                m_voxelStreaming.maxNewChunksPerFrame,
                m_voxelStreaming.strictCircle
            );
            m_voxels.SyncToWorld(m_world, m_assets, &m_renderer, &m_physics, m_voxelStreaming.maxSyncChunksPerFrame, &viewerPos);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Terrain);
            m_terrain.Update(m_world, m_assets, &m_renderer, &m_physics);
            Vec3 terrainCamPos(0.0f);
            const Entity camEnt = m_world.GetPrimaryCamera();
            if (m_world.IsAlive(camEnt)) {
                if (const auto* ctf = m_world.GetComponent<TransformComponent>(camEnt)) {
                    terrainCamPos = ctf->GetWorldPosition();
                }
            }
            m_terrain.UpdateLod(m_world, terrainCamPos, &m_renderer);
        }
        // 物理固定步长推进 + 弹道求解 + 按实际固定步数派发脚本回调
        int fixedSteps = 0;
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Physics);
            fixedSteps = m_physics.Step(m_world, dt);
        }
        if (fixedSteps > 0) {
            // 物理回写仅标记脏变换，统一做一次增量矩阵刷新供弹道/导航/AI 读取
            TransformSystem::UpdateAll(m_world);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Ballistics);
            m_ballistics.Update(m_world, m_physics, &m_eventBus, dt);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Navigation);
            m_navigation.Update(m_world, &m_physics, dt);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Ai);
            m_ai.Update(m_world, dt, m_renderer.GetSettings().skyTimeOfDay);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Combat);
            m_combat.Update(m_world, dt, &m_eventBus);
        }
        const auto events = m_physics.DrainEvents();
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Scripts);
            for (int s = 0; s < fixedSteps; ++s) {
                m_scripts.OnFixedUpdate(m_physics.GetFixedTimeStep());
            }
            m_scripts.DispatchPhysicsEvents(events);
            m_scripts.OnUpdate(dt);
        }
        TransformSystem::UpdateAll(m_world);
        if (m_autoOriginShift && m_originShiftThreshold > 0.0f) {
            Vec3 viewerPos(0.0f);
            bool foundCam = false;
            m_world.ForEach<TransformComponent, CameraComponent>([&](Entity, const TransformComponent& ctf, const CameraComponent& cam) {
                if (!foundCam || cam.isPrimary) {
                    viewerPos = ctf.GetWorldPosition();
                    foundCam = true;
                }
            });
            if (foundCam && std::hypot(viewerPos.x, viewerPos.z) >= m_originShiftThreshold) {
                ShiftWorldOrigin(Vec3(std::floor(viewerPos.x), 0.0f, std::floor(viewerPos.z)));
            }
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Particles);
            m_particles.Update(m_world, dt);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Animation);
            m_animation.Update(m_world, m_assets, dt);
        }
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Camera);
            m_camera.Update(m_world, &m_physics, &m_voxels, dt);
        }
        // 同步动画骨骼挂点、CameraRig 与 AudioListener 世界矩阵，消除音频与渲染滞后 1 帧问题
        TransformSystem::UpdateAll(m_world);
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::Audio);
            m_audio.UpdateMusicFade(dt);
            m_audio.Update(m_world);
        }
    } else {
        m_terrain.Update(m_world, m_assets, &m_renderer, nullptr);
        TransformSystem::UpdateAll(m_world);
        Vec3 terrainCamPos(0.0f);
        const Entity camEnt = m_world.GetPrimaryCamera();
        if (m_world.IsAlive(camEnt)) {
            if (const auto* ctf = m_world.GetComponent<TransformComponent>(camEnt)) {
                terrainCamPos = ctf->GetWorldPosition();
            }
        }
        m_terrain.UpdateLod(m_world, terrainCamPos, &m_renderer);
    }

    std::uint32_t imageIndex = 0;
    const bool frameReady = m_vulkan.BeginFrame(imageIndex);
    if (!frameReady) {
        if (!m_vulkan.IsHeadless()) {
            const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
            const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
            recreateSwapChain(w, h);
        }
        FrameProfiler::Instance().EndFrame();
        return true;
    }

    CameraViewOverride camOverride;
    DebugDraw debugDraw;
    if (m_overlay) {
        m_overlay->OnBeforeSceneRender(camOverride, debugDraw);
    }

    const bool directRenderToBb = !m_vulkan.IsHeadless() && (!m_overlay || m_overlay->ShouldRenderDirectlyToBackBuffer());
    nvrhi::TextureHandle backBuffer = directRenderToBb ? m_vulkan.GetCurrentBackBuffer() : nullptr;

    m_renderer.RenderScene(
        m_world,
        camOverride.enabled ? &camOverride : nullptr,
        &debugDraw,
        &m_particles,
        &m_uiCanvas,
        false,
        directRenderToBb ? backBuffer.Get() : nullptr
    );

    {
        VIPTERRA_PROFILE_SCOPE(ProfileBucket::Present);
        const bool presentedDirect = directRenderToBb && m_renderer.WasDirectBackBufferPresented();
        if (!m_vulkan.IsHeadless() && !presentedDirect) {
            nvrhi::TextureHandle overlayBb = m_vulkan.GetCurrentBackBuffer();
            if (m_overlay) {
                m_overlay->OnRenderUI(overlayBb);
            } else {
                m_renderer.CopyToBackBuffer(overlayBb);
            }
        }

        bool endOk = false;
        {
            VIPTERRA_PROFILE_SCOPE(ProfileBucket::GpuWait);
            endOk = m_vulkan.EndFrame(presentedDirect);
        }
        if (!endOk && !m_vulkan.IsHeadless()) {
            const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_window.GetWidth()));
            const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_window.GetHeight()));
            recreateSwapChain(w, h);
        }
    }
    ++m_executedFrames;
    if ((m_executedFrames % 60u) == 0u && m_assets.GetTotalCpuBytes() > (256ull * 1024ull * 1024ull)) {
        m_assets.EvictUnused(192ull * 1024ull * 1024ull);
    }
    const float wallMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - frameWallStart).count();
    m_renderer.NotifyFrameTimeMs(wallMs);
    FrameProfiler::Instance().SetGpuMemoryBytes(
        static_cast<std::uint64_t>(m_renderer.GetTotalTextureBytes() + m_renderer.GetTotalMeshBytes())
    );
    FrameProfiler::Instance().EndFrame();

    if (m_config.maxFrames > 0 && m_executedFrames >= m_config.maxFrames) {
        m_quitRequested = true;
    }
    return true;
}

int EngineApp::Run() {
    if (!m_initialized) return 1;
    using ClockType = std::chrono::steady_clock;
    auto nextDeadline = ClockType::now();

    while (!m_quitRequested) {
        const int targetFps = (!m_config.headless && m_config.maxFps > 0) ? m_config.maxFps : 0;
        const auto frameStart = ClockType::now();
        if (!TickFrame()) break;

        if (targetFps > 0) {
            const auto framePeriod = std::chrono::duration_cast<ClockType::duration>(
                std::chrono::duration<double>(1.0 / static_cast<double>(targetFps))
            );
            nextDeadline += framePeriod;
            const auto now = ClockType::now();
            if (nextDeadline <= frameStart) {
                nextDeadline = now + framePeriod;
            }
            if (now < nextDeadline) {
                // 混合限帧：提前 2ms 结束 OS 休眠以吸收调度抖动，最后微秒级使用 yield 精确对齐
                const auto coarseTarget = nextDeadline - std::chrono::milliseconds(2);
                if (now < coarseTarget) {
                    std::this_thread::sleep_until(coarseTarget);
                }
                while (ClockType::now() < nextDeadline) {
                    std::this_thread::yield();
                }
            }
        }
    }
    return 0;
}

void EngineApp::Shutdown() {
    if (!m_initialized) return;
    ShutdownInternal();
    VIPTERRA_LOG_INFO("EngineApp", "VIPTERRA engine shut down safely");
}

void EngineApp::ShutdownInternal() {
    if (m_overlay) {
        m_overlay->OnDetach();
        m_overlay = nullptr;
    }

    // 严格按初始化逆序释放全部子系统（先刷盘流式持久化状态，并在销毁物理前排空地形异步碰撞作业）
    m_streamer.FlushPersistence(&m_world);
    m_voxels.FlushPersistence();
    m_scripts.Shutdown();
    m_localization.Clear();
    m_quests.Clear();
    m_inventory.Clear();
    m_combat.ClearReactions();
    m_ai.Clear();
    m_streamer.Clear(&m_world);
    m_navigation.Clear();
    m_network.Disconnect();
    m_particles.Clear();
    m_ballistics.Clear();
    m_voxels.ClearAllDimensions(&m_world);
    m_terrain.CancelAndDrainPhysicsJobs();
    m_audio.Shutdown();
    m_physics.Shutdown();
    m_renderer.ClearBackBufferCache();
    m_renderer.Shutdown();
    m_assets.Clear();
    m_uiCanvas.BeginFrame(1.0f, 1.0f);
    m_eventBus.Clear();
    m_playSnapshot.reset();
    m_world.Clear();
    m_vulkan.Shutdown();
    m_window.Shutdown();

    m_initialized = false;
}

} // namespace vipterra
