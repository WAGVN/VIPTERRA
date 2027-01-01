/**
 * @file test_full_integration.cpp
 * @brief VIPTERRA 全能力栈端到端集成测试（Minecraft 体素 + PUBG 战术战场 + Blender 骨骼蒙皮 + VFX/Bloom/HUD + 联机 + 独立导出 + 中文编辑器）
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/runtime/EngineApp.h"

#ifdef VIPTERRA_HAS_EDITOR_TESTS
#include "vipterra/editor/EditorCommandRegistry.h"
#include "vipterra/editor/EditorLayer.h"
#include "vipterra/editor/GameExporter.h"
#endif

#include <cmath>
#include <cstdlib>
#include <filesystem>

using namespace vipterra;
namespace fs = std::filesystem;

namespace {

ImageDataRGBA8 MakeCheckerTexture(int size, Vec4 colA, Vec4 colB) {
    ImageDataRGBA8 img;
    img.width = size;
    img.height = size;
    img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const bool a = (((x / 8) + (y / 8)) % 2) == 0;
            const Vec4 c = a ? colA : colB;
            const std::size_t i = (static_cast<std::size_t>(y) * size + x) * 4;
            img.pixels[i + 0] = static_cast<std::uint8_t>(c.r * 255.0f);
            img.pixels[i + 1] = static_cast<std::uint8_t>(c.g * 255.0f);
            img.pixels[i + 2] = static_cast<std::uint8_t>(c.b * 255.0f);
            img.pixels[i + 3] = static_cast<std::uint8_t>(c.a * 255.0f);
        }
    }
    return img;
}

ImageDataRGBA8 MakeRadialSplatMap(int size) {
    ImageDataRGBA8 img;
    img.width = size;
    img.height = size;
    img.srgb = false;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(size - 1) - 0.5f;
            const float v = static_cast<float>(y) / static_cast<float>(size - 1) - 0.5f;
            const float d = std::sqrt(u * u + v * v);
            const float road = (std::abs(u) < 0.08f) ? 1.0f : 0.0f;
            const float rock = std::clamp((d - 0.25f) * 3.0f, 0.0f, 1.0f);
            const float grass = std::max(0.0f, 1.0f - road - rock);
            const std::size_t i = (static_cast<std::size_t>(y) * size + x) * 4;
            img.pixels[i + 0] = static_cast<std::uint8_t>(grass * 255.0f);
            img.pixels[i + 1] = static_cast<std::uint8_t>(rock * 255.0f);
            img.pixels[i + 2] = static_cast<std::uint8_t>(road * 255.0f);
            img.pixels[i + 3] = 0;
        }
    }
    return img;
}

} // namespace

TEST_CASE("Integration - 全引擎能力闭环验证与三幅视觉截图生成") {
    std::error_code ec;
    fs::create_directories("test_output", ec);

    // =========================================================================
    // 场景一：Terrain 4层Splat + Voxel 体素塔 + Blender 蒙皮角色 + 载具 + 截帧 1
    // =========================================================================
    EngineConfig cfg;
    cfg.project.name = "VIPTERRA Full Capabilities Test";
    cfg.project.entryScene.clear();
    cfg.project.windowWidth = 960;
    cfg.project.windowHeight = 540;
    cfg.headless = true;
    cfg.enableValidation = true;
    cfg.enableAudioNullFallback = true;
    cfg.startPlaying = true;

    EngineApp app;
    VIPTERRA_REQUIRE_VULKAN(app.Initialize(cfg));
    auto& world = app.GetWorld();

    // 1. 太阳光与 IBL 天空
    Entity sun = world.CreateEntity("SunLight");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-48.0f, 35.0f, 0.0f));
    auto& sunL = world.AddComponent<LightComponent>(sun);
    sunL.type = LightType::Directional;
    sunL.intensity = 3.2f;
    sunL.castShadows = true;

    Entity env = world.CreateEntity("WorldEnv");
    world.AddComponent<EnvironmentComponent>(env).drawSkybox = true;

    // 2. 4 层 Splatmap 地形
    app.GetAssets().RegisterTexture("ter://splat", MakeRadialSplatMap(64));
    app.GetAssets().RegisterTexture("ter://grass", MakeCheckerTexture(32, {0.26f, 0.48f, 0.18f, 1.0f}, {0.32f, 0.56f, 0.22f, 1.0f}));
    app.GetAssets().RegisterTexture("ter://rock",  MakeCheckerTexture(32, {0.42f, 0.43f, 0.45f, 1.0f}, {0.50f, 0.50f, 0.53f, 1.0f}));
    app.GetAssets().RegisterTexture("ter://dirt",  MakeCheckerTexture(32, {0.46f, 0.34f, 0.22f, 1.0f}, {0.38f, 0.28f, 0.18f, 1.0f}));
    app.GetAssets().RegisterTexture("ter://sand",  MakeCheckerTexture(32, {0.78f, 0.71f, 0.52f, 1.0f}, {0.72f, 0.65f, 0.47f, 1.0f}));

    Entity terrainEnt = world.CreateEntity("BattlefieldTerrain");
    world.GetComponent<TransformComponent>(terrainEnt)->position = Vec3(-32.0f, 0.0f, -32.0f);
    auto& tc = world.AddComponent<TerrainComponent>(terrainEnt);
    tc.sizeX = 64.0f;
    tc.sizeZ = 64.0f;
    tc.maxHeight = 6.0f;
    tc.sampleCount = 32;
    tc.splatmapPath = "ter://splat";
    tc.layerAlbedoPaths = { "ter://grass", "ter://rock", "ter://dirt", "ter://sand" };
    tc.layerUvScales = Vec4(16.0f, 16.0f, 16.0f, 16.0f);
    tc.heights.resize(32u * 32u, 0.05f);
    for (int z = 0; z < 32; ++z) {
        for (int x = 0; x < 32; ++x) {
            const float dx = static_cast<float>(x - 16) / 16.0f;
            const float dz = static_cast<float>(z - 16) / 16.0f;
            const float r2 = dx * dx + dz * dz;
            // 平缓道路中央凹谷 + 四周丘陵
            tc.heights[static_cast<std::size_t>(z) * 32u + x] = std::clamp(0.05f + 0.45f * std::max(0.0f, r2 - 0.18f), 0.0f, 1.0f);
        }
    }
    tc.dirty = true;
    app.GetTerrain().Update(world, app.GetAssets(), &app.GetRenderer(), &app.GetPhysics());

    // 3. Minecraft 体素城堡哨塔（带火把荧光块 + 平滑 AO + Jolt Mesh 碰撞）
    app.GetVoxels().BuildDefaultAtlas(app.GetAssets(), &app.GetRenderer());
    app.GetVoxels().GetOrCreateChunk(0, 0);
    for (int x = 3; x <= 7; ++x) {
        for (int z = 3; z <= 7; ++z) {
            app.GetVoxels().SetBlock(x, 1, z, 4); // 圆石地基
            if (x == 3 || x == 7 || z == 3 || z == 7) {
                for (int y = 2; y <= 5; ++y) {
                    app.GetVoxels().SetBlock(x, y, z, (y == 3 && x == 5) ? 9 : 4); // 窗户嵌玻璃
                }
            }
        }
    }
    app.GetVoxels().SetBlock(5, 2, 5, 12); // 塔内放置 15 级荧光块
    app.GetVoxels().SetBlock(4, 2, 2, 12); // 门口火把照亮台阶 AO
    app.GetVoxels().RecomputeAllLighting();
    app.GetVoxels().SyncToWorld(world, app.GetAssets(), &app.GetRenderer(), &app.GetPhysics());

    // 4. Blender 骨骼蒙皮角色 + CrossFade + BoneAttachment 步枪挂点
    const std::string actorPath = "test_output/skinned_soldier.glb";
    REQUIRE(GltfLoader::WriteProceduralSkinnedGlb(actorPath));
    const Entity soldier = app.GetAssets().ImportGltfIntoWorld(world, actorPath, "SkinnedSoldier");
    REQUIRE(world.IsAlive(soldier));
    world.GetComponent<TransformComponent>(soldier)->position = Vec3(-1.8f, 0.4f, 4.5f);
    const Entity soldierAnimEnt = AnimationSystem::FindFirstAnimator(world, soldier);
    REQUIRE(world.IsAlive(soldierAnimEnt));
    auto* soldierAnim = world.GetComponent<AnimatorComponent>(soldierAnimEnt);
    REQUIRE(soldierAnim != nullptr);
    soldierAnim->CrossFade("Action", 0.25f, true);

    Entity rifle = world.CreateEntity("BoneAttachedRifle");
    auto& rifleMr = world.AddComponent<MeshRendererComponent>(rifle);
    rifleMr.primitive = PrimitiveMeshType::Cube;
    rifleMr.material.baseColorFactor = Vec4(0.18f, 0.20f, 0.22f, 1.0f);
    rifleMr.material.metallicFactor = 0.85f;
    auto& ba = world.AddComponent<BoneAttachmentComponent>(rifle);
    ba.targetEntity = soldierAnimEnt;
    ba.targetUuid = world.GetComponent<TagComponent>(soldierAnimEnt)->uuid;
    ba.boneName = "Arm";
    ba.localPosition = Vec3(0.45f, 0.1f, 0.0f);
    world.GetComponent<TransformComponent>(rifle)->scale = Vec3(0.85f, 0.14f, 0.18f);

    // 5. 四轮载具 Buggy + CharacterVirtual 士兵 + 粒子篝火
    Entity buggy = world.CreateEntity("CombatBuggy");
    world.GetComponent<TransformComponent>(buggy)->position = Vec3(-4.5f, 1.6f, 3.0f);
    auto& buggyMr = world.AddComponent<MeshRendererComponent>(buggy);
    buggyMr.primitive = PrimitiveMeshType::Cube;
    buggyMr.material.baseColorFactor = Vec4(0.72f, 0.54f, 0.22f, 1.0f);
    world.GetComponent<TransformComponent>(buggy)->scale = Vec3(1.8f, 0.7f, 3.6f);
    world.AddComponent<VehicleComponent>(buggy);

    Entity campfire = world.CreateEntity("CampfireVFX");
    world.GetComponent<TransformComponent>(campfire)->position = Vec3(1.5f, 0.8f, 3.5f);
    auto& pe = world.AddComponent<ParticleEmitterComponent>(campfire);
    pe.additive = true;
    pe.spawnRate = 60.0f;
    pe.startSize = 0.45f;
    pe.endSize = 0.05f;
    pe.startColor = Vec4(1.5f, 0.75f, 0.2f, 1.0f);
    pe.endColor = Vec4(0.9f, 0.2f, 0.05f, 0.0f);
    app.GetParticles().EmitBurst(world, campfire, 35);

    // 6. Head 靶牌 + 摄像机 + Lua 全能力脚本测试
    Entity enemyHead = world.CreateEntity("TargetHead");
    world.GetComponent<TransformComponent>(enemyHead)->position = Vec3(0.0f, 1.8f, -15.0f);
    auto& hMr = world.AddComponent<MeshRendererComponent>(enemyHead);
    hMr.primitive = PrimitiveMeshType::Sphere;
    hMr.material.baseColorFactor = Vec4(0.9f, 0.25f, 0.2f, 1.0f);
    world.AddComponent<RigidBodyComponent>(enemyHead).motionType = BodyMotionType::Static;
    auto& hCol = world.AddComponent<ColliderComponent>(enemyHead);
    hCol.shapeType = ColliderShapeType::Sphere;
    hCol.sphereRadius = 0.6f;
    hCol.hitboxTag = "Head";

    Entity cam = world.CreateEntity("MainCam");
    world.GetComponent<TransformComponent>(cam)->position = Vec3(-6.0f, 4.5f, 12.5f);
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees(Vec3(-14.0f, -32.0f, 0.0f));
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity luaDriver = world.CreateEntity("LuaSystemVerifier");
    auto& sc = world.AddComponent<ScriptComponent>(luaDriver);
    sc.inlineSource = R"lua(
        g_lua_ticks = 0
        g_noise_val = Noise.fbm3d(1.2, 2.3, 3.4)
        local M = {}
        function M:on_start()
            Renderer.set_bloom(true, 0.95, 0.30)
            Audio.set_bus_volume(AudioBus.SFX, 0.8)
            Ballistics.start_zone_shrink(Math.vec2(0, 0), 150.0, 20.0, 2.0)
        end
        function M:on_update(dt)
            g_lua_ticks = g_lua_ticks + 1
            UI.draw_progress_bar(Math.vec2(24, 24), Math.vec2(220, 18), 0.82, Math.vec4(0.88, 0.16, 0.18, 1.0), Math.vec4(0.1, 0.1, 0.12, 0.85))
            UI.draw_progress_bar(Math.vec2(24, 48), Math.vec2(160, 10), 0.60, Math.vec4(0.22, 0.68, 0.96, 1.0), Math.vec4(0.1, 0.1, 0.12, 0.85))
            UI.draw_crosshair(Math.vec2(480, 270), 4.0, 9.0, 2.0, Math.vec4(0.2, 1.0, 0.3, 0.95))
            UI.draw_rect(Math.vec2(780, 20), Math.vec2(156, 110), Math.vec4(0.06, 0.08, 0.10, 0.78))
            UI.draw_rect_outline(Math.vec2(780, 20), Math.vec2(156, 110), 2.0, Math.vec4(0.45, 0.78, 0.95, 0.9))
            UI.draw_text("HP 82 | 7.62MM", Math.vec2(28, 66), 14.0, Math.vec4(1, 1, 1, 1))
            UI.draw_text("ZONE", Math.vec2(792, 30), 12.0, Math.vec4(0.95, 0.85, 0.3, 1))
        end
        return M
    )lua";

    app.GetPhysics().SetVehicleControls(world, buggy, 0.8f, 0.15f, 0.0f, 0.0f);
    for (int i = 0; i < 20; ++i) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }
    CHECK(world.GetComponent<AnimatorComponent>(soldierAnimEnt)->currentClip == "Action");
    Mat4 armWorld{1.0f};
    REQUIRE(AnimationSystem::GetBoneWorldMatrix(world, soldierAnimEnt, "Arm", armWorld));
    const Vec3 expectedRiflePos = Vec3(armWorld * Vec4(0.45f, 0.1f, 0.0f, 1.0f));
    CHECK(glm::distance(world.GetComponent<TransformComponent>(rifle)->GetWorldPosition(), expectedRiflePos) < 0.05f);
    CHECK(app.GetRenderer().GetStats().skinnedMeshCount >= 1u);
    CHECK(app.GetRenderer().GetStats().skinnedDrawCalls >= 1u);
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/engine_world_skinned_terrain_voxel.png"));

    // 开启雾效 + 强 Bloom + 发射 880m/s 子弹爆头 + 截帧 2
    app.GetRenderer().GetSettings().enableFog = true;
    app.GetRenderer().GetSettings().fogDensity = 0.012f;
    app.GetRenderer().GetSettings().fogStart = 6.0f;
    app.GetRenderer().GetSettings().bloomIntensity = 0.45f;

    ProjectileDesc shot;
    shot.origin = Vec3(0.0f, 1.85f, 2.0f);
    shot.direction = Vec3(0.0f, 0.0f, -1.0f);
    shot.muzzleSpeed = 880.0f;
    shot.baseDamage = 44.0f;
    app.GetBallistics().SpawnProjectile(shot);

    for (int i = 0; i < 15; ++i) {
        REQUIRE(app.TickFrame(1.0f / 60.0f));
    }
    const auto balHits = app.GetBallistics().DrainHitEvents();
    bool gotHeadshot = false;
    for (const auto& h : balHits) {
        if (h.hitEntity == enemyHead && h.wasHeadshot) gotHeadshot = true;
    }
    CHECK(gotHeadshot);
    REQUIRE(app.GetRenderer().CaptureViewportToPng("test_output/engine_vfx_bloom_hud.png"));

    // 验证全量组件场景序列化与反序列化往返
    const std::string vscenePath = "test_output/full_engine_scene.vscene";
    REQUIRE(SceneSerializer::SaveScene(world, vscenePath).ok);
    World restored;
    REQUIRE(SceneSerializer::LoadScene(restored, vscenePath).ok);
    CHECK(restored.ComponentCount<TerrainComponent>() == 1);
    CHECK(restored.ComponentCount<VehicleComponent>() == 1);
    CHECK(restored.ComponentCount<AnimatorComponent>() >= 1);
    CHECK(restored.ComponentCount<BoneAttachmentComponent>() == 1);
    CHECK(restored.ComponentCount<ParticleEmitterComponent>() == 1);

    // 验证 UDP 网络回环握手与包收发
    NetworkManager netSrv, netCli;
    REQUIRE(netSrv.StartServer(0, 8));
    REQUIRE(netCli.Connect("127.0.0.1", netSrv.GetBoundPort()));
    for (int i = 0; i < 20; ++i) {
        netSrv.Poll(0.016f);
        netCli.Poll(0.016f);
        if (netSrv.GetConnectedPeerCount() == 1 && netCli.GetConnectedPeerCount() == 1) break;
    }
    CHECK(netSrv.GetConnectedPeerCount() == 1);
    CHECK(netCli.GetConnectedPeerCount() == 1);

    CHECK(app.GetScripts().GetErrorCount() == 0);
    CHECK(app.GetScripts().GetGlobalNumber("g_lua_ticks", 0.0) >= 34.0);
    CHECK(app.GetVulkan().GetValidationErrorCount() == 0);

    app.Shutdown();

    // =========================================================================
    // 场景二 B：二次元开放世界综合视觉验证（Toon 角色 + 背面描边 + 程序化天空 + CSM + 实例化草地 + 刀光拖尾 + 环形 HUD）
    // =========================================================================
    {
        EngineApp owApp;
        EngineConfig owCfg = cfg;
        owCfg.project.windowWidth = 960;
        owCfg.project.windowHeight = 540;
        REQUIRE(owApp.Initialize(owCfg));
        auto& owWorld = owApp.GetWorld();

        owApp.GetRenderer().GetSettings().skyMode = SkyMode::ProceduralAtmosphere;
        owApp.GetRenderer().GetSettings().sunDirection = Vec3(0.42f, 0.72f, 0.55f);
        owApp.GetRenderer().GetSettings().skyZenithColor = Vec3(0.16f, 0.48f, 0.92f);
        owApp.GetRenderer().GetSettings().skyHorizonColor = Vec3(0.72f, 0.86f, 0.98f);
        owApp.GetRenderer().GetSettings().enableBloom = true;
        owApp.GetRenderer().GetSettings().bloomIntensity = 0.35f;

        Entity sunOw = owWorld.CreateEntity("OwSun");
        owWorld.GetComponent<TransformComponent>(sunOw)->SetEulerDegrees(Vec3(-48.0f, 35.0f, 0.0f));
        auto& sunOwL = owWorld.AddComponent<LightComponent>(sunOw);
        sunOwL.type = LightType::Directional;
        sunOwL.intensity = 3.2f;
        sunOwL.castShadows = true;

        Entity envOw = owWorld.CreateEntity("OwEnv");
        owWorld.AddComponent<EnvironmentComponent>(envOw).drawSkybox = true;

        Entity groundOw = owWorld.CreateEntity("OwGround");
        owWorld.GetComponent<TransformComponent>(groundOw)->scale = Vec3(3.0f, 1.0f, 3.0f);
        auto& gMr = owWorld.AddComponent<MeshRendererComponent>(groundOw);
        gMr.primitive = PrimitiveMeshType::Plane;
        gMr.material.shadingModel = ShadingModel::Toon;
        gMr.material.baseColorFactor = Vec4(0.32f, 0.66f, 0.28f, 1.0f);
        gMr.material.toonShadowColor = Vec3(0.24f, 0.48f, 0.36f);

        Entity waterOw = owWorld.CreateEntity("OwLake");
        owWorld.GetComponent<TransformComponent>(waterOw)->position = Vec3(3.8f, 0.08f, -1.5f);
        owWorld.GetComponent<TransformComponent>(waterOw)->scale = Vec3(0.7f, 1.0f, 0.7f);
        auto& wMr = owWorld.AddComponent<MeshRendererComponent>(waterOw);
        wMr.primitive = PrimitiveMeshType::Plane;
        wMr.material.shadingModel = ShadingModel::Water;
        wMr.material.baseColorFactor = Vec4(0.14f, 0.56f, 0.78f, 0.85f);
        wMr.material.alphaMode = AlphaMode::Blend;

        Entity heroOw = owWorld.CreateEntity("AnimeCharacter");
        owWorld.GetComponent<TransformComponent>(heroOw)->position = Vec3(-0.8f, 1.1f, 0.0f);
        owWorld.GetComponent<TransformComponent>(heroOw)->scale = Vec3(0.95f, 1.15f, 0.95f);
        auto& heroMr = owWorld.AddComponent<MeshRendererComponent>(heroOw);
        heroMr.primitive = PrimitiveMeshType::Capsule;
        heroMr.material.shadingModel = ShadingModel::Toon;
        heroMr.material.baseColorFactor = Vec4(0.96f, 0.76f, 0.66f, 1.0f);
        heroMr.material.rimColor = Vec3(1.0f, 0.95f, 0.82f);
        heroMr.material.rimIntensity = 0.65f;
        heroMr.material.outlineWidth = 0.035f;

        Entity grassOw = owWorld.CreateEntity("InstancedMeadow");
        auto& gim = owWorld.AddComponent<InstancedMeshComponent>(grassOw);
        gim.primitive = PrimitiveMeshType::Cube;
        gim.material.shadingModel = ShadingModel::Toon;
        gim.material.windStrength = 0.14f;
        for (int gz = -8; gz <= 8; ++gz) {
            for (int gx = -10; gx <= 10; ++gx) {
                if (gx > 1 && gz < 2) continue; // 让开水面区域
                Mat4 m = glm::translate(Mat4(1.0f), Vec3(static_cast<float>(gx) * 0.65f, 0.25f, static_cast<float>(gz) * 0.65f))
                       * glm::scale(Mat4(1.0f), Vec3(0.08f, 0.52f, 0.08f));
                gim.transforms.push_back(m);
                gim.colors.emplace_back(0.28f, 0.76f, 0.26f, 1.0f);
            }
        }

        Entity trailOw = owWorld.CreateEntity("SwordSlashTrail");
        owWorld.GetComponent<TransformComponent>(trailOw)->position = Vec3(-1.8f, 1.2f, 0.8f);
        auto& trOw = owWorld.AddComponent<TrailRendererComponent>(trailOw);
        trOw.width = 0.42f;
        trOw.lifetime = 0.65f;
        trOw.startColor = Vec4(0.35f, 0.92f, 1.0f, 1.0f);
        trOw.endColor = Vec4(0.10f, 0.45f, 1.0f, 0.0f);

        Entity camOw = owWorld.CreateEntity("OwCam");
        owWorld.GetComponent<TransformComponent>(camOw)->position = Vec3(0.0f, 2.8f, 7.2f);
        owWorld.GetComponent<TransformComponent>(camOw)->SetEulerDegrees(Vec3(-16.0f, 0.0f, 0.0f));
        owWorld.AddComponent<CameraComponent>(camOw).isPrimary = true;

        Entity hudDriver = owWorld.CreateEntity("OwHud");
        owWorld.AddComponent<ScriptComponent>(hudDriver).inlineSource = R"lua(
            local M = {}
            function M:on_update(dt)
                UI.draw_radial_fill(Math.vec2(540, 260), 16.0, 24.0, 0.72, -1.57, Math.vec4(0.98, 0.86, 0.22, 0.95))
                UI.draw_circle_outline(Math.vec2(540, 260), 25.0, 2.0, Math.vec4(1.0, 1.0, 1.0, 0.9))
                UI.draw_progress_bar(Math.vec2(320, 488), Math.vec2(320, 14), 0.86, Math.vec4(0.32, 0.88, 0.36, 1.0), Math.vec4(0.08, 0.08, 0.1, 0.85))
                UI.draw_text("LV.90 HP 18420", Math.vec2(380, 468), 14.0, Math.vec4(1, 1, 1, 1))
            end
            return M
        )lua";

        for (int f = 0; f < 16; ++f) {
            const float a = static_cast<float>(f) * 0.22f;
            owWorld.GetComponent<TransformComponent>(trailOw)->position = Vec3(-0.8f + std::cos(a) * 1.4f, 1.25f + std::sin(a) * 0.5f, std::sin(a) * 1.2f);
            REQUIRE(owApp.TickFrame(1.0f / 60.0f));
        }
        ImageDataRGBA8 owImg;
        REQUIRE(owApp.GetRenderer().ReadbackOutputRGBA8(owImg));
        REQUIRE(owApp.GetRenderer().CaptureViewportToPng("test_output/engine_genshin_toon_openworld.png"));
        CHECK(owApp.GetVulkan().GetValidationErrorCount() == 0);
        owApp.Shutdown();
    }

    // =========================================================================
    // 场景二 C：MC 1.14.4 丰富体素方块视觉验证（半砖/楼梯/十字草/栅栏/火把夜光）
    // =========================================================================
    {
        EngineApp mcApp;
        EngineConfig mcCfg = cfg;
        mcCfg.project.windowWidth = 960;
        mcCfg.project.windowHeight = 540;
        REQUIRE(mcApp.Initialize(mcCfg));
        auto& mcWorld = mcApp.GetWorld();

        mcApp.GetRenderer().GetSettings().skyMode = SkyMode::ProceduralAtmosphere;
        mcApp.GetRenderer().GetSettings().sunDirection = Vec3(0.45f, 0.78f, 0.42f);
        mcApp.GetVoxels().BuildDefaultAtlas(mcApp.GetAssets(), &mcApp.GetRenderer());
        mcApp.GetVoxels().GetOrCreateChunk(0, 0);

        for (int z = 1; z <= 9; ++z) {
            for (int x = 1; x <= 9; ++x) {
                mcApp.GetVoxels().SetBlockState(x, 1, z, 1, 0); // Grass floor
            }
        }
        for (int x = 2; x <= 8; ++x) {
            mcApp.GetVoxels().SetBlockState(x, 2, 2, 16, 0); // 半砖台阶
            mcApp.GetVoxels().SetBlockState(x, 2, 3, 17, 2); // 楼梯
        }
        mcApp.GetVoxels().SetBlockState(3, 2, 6, 20, 0); // 栅栏
        mcApp.GetVoxels().SetBlockState(4, 2, 6, 20, 0); // 连通栅栏
        mcApp.GetVoxels().SetBlockState(6, 2, 6, 18, 0); // 火把
        mcApp.GetVoxels().SetBlockState(7, 2, 7, 19, 0); // 十字草
        mcApp.GetVoxels().SetBlockState(2, 2, 7, 24, 2); // 积雪层
        mcApp.GetVoxels().SetBlockState(5, 2, 5, 12, 0); // 荧光石
        mcApp.GetVoxels().RecomputeAllLighting();
        mcApp.GetVoxels().SyncToWorld(mcWorld, mcApp.GetAssets(), &mcApp.GetRenderer(), &mcApp.GetPhysics());

        Entity mcSun = mcWorld.CreateEntity("McSun");
        mcWorld.GetComponent<TransformComponent>(mcSun)->SetEulerDegrees(Vec3(-52.0f, 28.0f, 0.0f));
        auto& mcSunL = mcWorld.AddComponent<LightComponent>(mcSun);
        mcSunL.type = LightType::Directional;
        mcSunL.intensity = 2.8f;
        mcSunL.castShadows = true;

        Entity mcEnv = mcWorld.CreateEntity("McEnv");
        mcWorld.AddComponent<EnvironmentComponent>(mcEnv).drawSkybox = true;

        Entity mcCam = mcWorld.CreateEntity("McCam");
        mcWorld.GetComponent<TransformComponent>(mcCam)->position = Vec3(5.0f, 6.2f, 13.5f);
        mcWorld.GetComponent<TransformComponent>(mcCam)->SetEulerDegrees(Vec3(-24.0f, 0.0f, 0.0f));
        mcWorld.AddComponent<CameraComponent>(mcCam).isPrimary = true;

        for (int f = 0; f < 5; ++f) {
            REQUIRE(mcApp.TickFrame(1.0f / 60.0f));
        }
        REQUIRE(mcApp.GetRenderer().CaptureViewportToPng("test_output/engine_mc1144_shapes_voxel.png"));
        CHECK(mcApp.GetVulkan().GetValidationErrorCount() == 0);
        mcApp.Shutdown();
    }

    // =========================================================================
    // 场景三：中文编辑器 UI + AI JSON-RPC + project.create_game + GameExporter 导出校验
    // =========================================================================
#ifdef VIPTERRA_HAS_EDITOR_TESTS
    {
        EngineApp edApp;
        EngineConfig edCfg = cfg;
        edCfg.project.windowWidth = 1280;
        edCfg.project.windowHeight = 720;
        edCfg.startPlaying = false;
        REQUIRE(edApp.Initialize(edCfg));

        editor::EditorLayer editor;
        REQUIRE(editor.OnAttach(edApp));

        // 构造体素 + 光照实体选中并执行 JSON-RPC
        const Json createRes = editor.GetCommandRegistry().Execute("project.create_game", {
            {"name", "MyScaffoldGame"},
            {"baseDir", "test_output/scaffold_games"}
        });
        CHECK(createRes.value("ok", false));
        CHECK(createRes.contains("result"));
        CHECK(createRes["result"].value("created", false));
        CHECK(fs::exists("test_output/scaffold_games/MyScaffoldGame/project.vipproj"));
        CHECK(fs::exists("test_output/scaffold_games/MyScaffoldGame/assets/models"));

        editor.GetCommandRegistry().Execute("entity.create", {
            {"name", "PreviewSun"},
            {"components", { {"Light", { {"type", 0}, {"castShadows", true} }} }}
        });
        const Json heroRes = editor.GetCommandRegistry().Execute("entity.create", {
            {"name", "HeroActor"},
            {"components", {
                {"MeshRenderer", { {"primitive", 1}, {"albedo", {0.25, 0.58, 0.88}} }},
                {"Animator", Json::object()},
                {"CharacterController", Json::object()},
                {"ParticleEmitter", Json::object()}
            }}
        });
        if (heroRes.value("ok", false) && heroRes["result"].contains("id")) {
            editor.GetCommandRegistry().Execute("gizmo.select_entity", { {"id", heroRes["result"]["id"]} });
        }

        editor.GetCommandRegistry().Execute("voxel.generate_chunk", { {"cx", 0}, {"cz", 0}, {"seed", 42} });
        const Json netRes = editor.GetCommandRegistry().Execute("net.status", Json::object());
        CHECK(netRes.value("ok", false));
        CHECK(netRes["result"].contains("role"));

        CameraViewOverride camOv;
        DebugDraw dbg;
        editor.OnUpdate(1.0f / 60.0f);
        editor.OnBeforeSceneRender(camOv, dbg);
        edApp.GetRenderer().RenderScene(edApp.GetWorld(), &camOv, &dbg);

        // 在离线 RGBA8 纹理上渲染完整中文 ImGui Dockspace UI 并导出截帧 3
        {
            nvrhi::TextureDesc edTexDesc;
            edTexDesc.width = 1280;
            edTexDesc.height = 720;
            edTexDesc.format = nvrhi::Format::RGBA8_UNORM;
            edTexDesc.isRenderTarget = true;
            edTexDesc.isShaderResource = true;
            edTexDesc.initialState = nvrhi::ResourceStates::RenderTarget;
            edTexDesc.keepInitialState = true;
            edTexDesc.debugName = "EditorTestOut";
            nvrhi::TextureHandle edTarget = edApp.GetVulkan().GetDevice()->createTexture(edTexDesc);
            nvrhi::CommandListHandle clearCmd = edApp.GetVulkan().GetDevice()->createCommandList();
            clearCmd->open();
            clearCmd->clearTextureFloat(edTarget, nvrhi::AllSubresources, nvrhi::Color(0.1f, 0.11f, 0.13f, 1.0f));
            clearCmd->close();
            edApp.GetVulkan().GetDevice()->executeCommandList(clearCmd);

            for (int f = 0; f < 3; ++f) {
                editor.OnRenderUI(edTarget.Get());
            }
            REQUIRE(edApp.GetVulkan().SaveTextureToPng(edTarget, "test_output/engine_editor_chinese_ui.png"));
        }
        CHECK(edApp.GetVulkan().GetValidationErrorCount() == 0);

        editor.OnDetach();
        edApp.Shutdown();

        // 验证纯发布态 GameExporter 脱离编辑器独立启动运行
        fs::create_directories("test_output/export_src/scenes", ec);
        EngineApp expWorldApp;
        EngineConfig ewCfg = cfg;
        REQUIRE(expWorldApp.Initialize(ewCfg));
        Entity expCam = expWorldApp.GetWorld().CreateEntity("ExpCam");
        expWorldApp.GetWorld().AddComponent<CameraComponent>(expCam).isPrimary = true;
        REQUIRE(SceneSerializer::SaveScene(expWorldApp.GetWorld(), "test_output/export_src/scenes/main.vscene").ok);
        expWorldApp.Shutdown();

        editor::ExportOptions opt;
        opt.gameName = "PureShippingTest";
        opt.entryScene = "scenes/main.vscene";
        opt.projectSourceDir = "test_output/export_src";
        opt.outputDir = "test_output/export_pkg";
        opt.runSmokeTest = true;
        opt.smokeTestFrames = 3;
        const editor::ExportReport rep = editor::GameExporter::Export(opt);
        CHECK(rep.ok);
        CHECK(rep.smokeTestPassed);
    }
#endif

    bool keepTestOutput = false;
#ifdef _WIN32
    char* envBuf = nullptr;
    std::size_t envLen = 0;
    if (_dupenv_s(&envBuf, &envLen, "VIPTERRA_KEEP_TEST_OUTPUT") == 0 && envBuf) {
        keepTestOutput = (std::string(envBuf) == "1");
        std::free(envBuf);
    }
#else
    if (const char* keepEnv = std::getenv("VIPTERRA_KEEP_TEST_OUTPUT")) {
        keepTestOutput = (std::string(keepEnv) == "1");
    }
#endif
    if (!keepTestOutput) {
        fs::remove_all("test_output", ec);
    }
}
