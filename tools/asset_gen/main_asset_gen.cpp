/**
 * @file main_asset_gen.cpp
 * @brief 《镜塔回响》（Echoes of the Mirror Spire）完整原创资产与精美 3D 关卡生成器
 * @details
 *  1. 生成原创 1024x512 晨昏 HDRI（assets/hdri/monument_twilight.hdr）；
 *  2. 生成原创 32s D Lydian 立体声配乐与 9 种物理/魔法音效（assets/audio/*.wav）；
 *  3. 生成 16 套精雕多材质 PBR 模型（assets/models/*.glb）；
 *  4. 生成通关星雨预制体（assets/prefabs/star_petal.vprefab）；
 *  5. 构建《镜塔回响》完整 4 幕神殿关卡场景（assets/scenes/mirror_spire.vscene）与 game.vipproj。
 */

#include "MonumentAssetGen.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/runtime/ProjectConfig.h"

#include <cmath>
#include <string>

int main() {
    using namespace vipterra;

    FileSystem::EnsureDirectory("assets/hdri");
    FileSystem::EnsureDirectory("assets/audio");
    FileSystem::EnsureDirectory("assets/models");
    FileSystem::EnsureDirectory("assets/prefabs");
    FileSystem::EnsureDirectory("assets/scenes");
    FileSystem::EnsureDirectory("assets/scripts");

    // -------------------------------------------------------------------------
    // 1-3. 生成原创 HDRI、立体声音乐/音效与 16 套 PBR 3D 模型
    // -------------------------------------------------------------------------
    if (!monument::GenerateMonumentTwilightHdri("assets/hdri/monument_twilight.hdr")) return 1;
    if (!monument::GenerateMonumentAudioSuite("assets/audio")) return 1;
    if (!monument::GenerateMonumentModels("assets/models")) return 1;

    AssetManager assets;

    // -------------------------------------------------------------------------
    // 4. 生成通关庆典星雨预制体（assets/prefabs/star_petal.vprefab）
    // -------------------------------------------------------------------------
    {
        World pw;
        Entity star = assets.ImportGltfIntoWorld(pw, "assets/models/mv_star_petal.glb", "StarPetal");
        pw.AddComponent<RigidBodyComponent>(star).motionType = BodyMotionType::Kinematic;
        auto& col = pw.AddComponent<ColliderComponent>(star);
        col.shapeType = ColliderShapeType::Sphere;
        col.sphereRadius = 0.25f;
        col.isTrigger = true;
        SceneSerializer::SavePrefab(pw, star, "assets/prefabs/star_petal.vprefab");
    }

    // -------------------------------------------------------------------------
    // 5. 构建《镜塔回响》完整 4 幕精密 3D 神殿关卡场景
    // -------------------------------------------------------------------------
    {
        World world;

        auto spawnModel = [&](const std::string& glb, const std::string& name, Vec3 pos,
                              Vec3 eulerDeg = Vec3(0.0f), Vec3 scale = Vec3(1.0f), Entity parent = Entity::Null()) -> Entity {
            Entity e = assets.ImportGltfIntoWorld(world, glb, name);
            auto* tf = world.GetComponent<TransformComponent>(e);
            tf->position = pos;
            tf->SetEulerDegrees(eulerDeg);
            tf->scale = scale;
            tf->dirty = true;
            if (world.IsAlive(parent)) {
                world.SetParent(e, parent);
            }
            return e;
        };

        auto spawnTile = [&](const std::string& name, Vec3 pos, bool coral = false, Entity parent = Entity::Null(),
                             bool withCollider = true) -> Entity {
            Entity e = spawnModel(coral ? "assets/models/mv_tile_coral.glb" : "assets/models/mv_tile_stone.glb",
                                  name, pos, Vec3(0.0f), Vec3(1.0f), parent);
            if (withCollider) {
                world.AddComponent<RigidBodyComponent>(e).motionType = BodyMotionType::Static;
                auto& col = world.AddComponent<ColliderComponent>(e);
                col.shapeType = ColliderShapeType::Box;
                col.boxHalfExtents = Vec3(0.5f, 0.5f, 0.5f);
            }
            return e;
        };

        // 支撑圆柱辅助：从水底 y=-1 升到目标砖块底面 topY
        auto spawnPillarTo = [&](const std::string& name, float x, float z, float topY, Entity parent = Entity::Null()) {
            const float bottomY = -0.8f;
            const float h = topY - bottomY;
            if (h <= 0.1f) return;
            spawnModel("assets/models/mv_pillar_carved.glb", name, Vec3(x, bottomY + h * 0.5f, z),
                       Vec3(0.0f), Vec3(1.0f, h, 1.0f), parent);
        };

        // -------------------- 5.1 天空环境与正交等距主相机 --------------------
        Entity env = world.CreateEntity("Environment");
        auto& ec = world.AddComponent<EnvironmentComponent>(env);
        ec.hdriPath = "assets/hdri/monument_twilight.hdr";
        ec.intensity = 1.05f;
        ec.skyboxExposure = 0.92f;
        ec.rotationYawDeg = 18.0f;
        ec.drawSkybox = true;

        // 主相机：方位 0 (45°，视线沿 -1,-1,-1)，正交投影确保埃舍尔错觉 100% 精准重合
        Entity cam = world.CreateEntity("MainCamera");
        const Vec3 camTarget(0.0f, 3.0f, 0.0f);
        const Vec3 camDir0 = glm::normalize(Vec3(1.0f, 1.0f, 1.0f));
        auto* camTf = world.GetComponent<TransformComponent>(cam);
        camTf->position = camTarget + camDir0 * 28.0f;
        camTf->rotation = glm::quatLookAt(glm::normalize(camTarget - camTf->position), Vec3(0.0f, 1.0f, 0.0f));
        auto& cc = world.AddComponent<CameraComponent>(cam);
        cc.projectionType = ProjectionType::Orthographic;
        cc.orthoSize = 14.5f;
        cc.nearPlane = 0.5f;
        cc.farPlane = 120.0f;
        cc.isPrimary = true;
        cc.clearColor = Vec4(0.14f, 0.22f, 0.34f, 1.0f);
        world.AddComponent<AudioListenerComponent>(cam).isPrimary = true;

        // 主方向光（暖金斜阳投射建筑精致软阴影）
        Entity sun = world.CreateEntity("SunLight");
        auto* sunTf = world.GetComponent<TransformComponent>(sun);
        sunTf->position = Vec3(8.0f, 14.0f, 10.0f);
        sunTf->rotation = glm::quatLookAt(glm::normalize(Vec3(-0.45f, -0.78f, -0.43f)), Vec3(0.0f, 1.0f, 0.0f));
        auto& sl = world.AddComponent<LightComponent>(sun);
        sl.type = LightType::Directional;
        sl.color = Vec3(1.0f, 0.94f, 0.85f);
        sl.intensity = 3.6f;
        sl.castShadows = true;
        sl.shadowBias = 0.0018f;

        // 广袤镜面水池（y = -0.08，表面处于 y = 0.0）
        Entity water = spawnModel("assets/models/mv_water_basin.glb", "WaterBasin", Vec3(0.0f, -0.08f, 0.0f));
        // 禁用大型水平面的阴影投射，避免产生大平面自阴影瑕疵
        for (Entity child : world.GetChildren(water)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(child)) mr->castShadows = false;
        }

        // -------------------- 5.2 区块 1：南侧水榭起点 (y = 1) --------------------
        spawnTile("Start_0_4", Vec3(0, 1, 4));
        spawnTile("Start_0_3", Vec3(0, 1, 3));
        spawnTile("Start_L_3", Vec3(-1, 1, 3));
        spawnTile("Start_R_3", Vec3(1, 1, 3));
        spawnPillarTo("Pillar_Start_0_4", 0, 4, 0.5f);
        spawnPillarTo("Pillar_Start_L", -1, 3, 0.5f);
        spawnPillarTo("Pillar_Start_R",  1, 3, 0.5f);

        // -------------------- 5.3 机关 A：中央旋转星盘塔 (Pivot = (0,1,0)) --------------------
        Entity rotorHub = world.CreateEntity("RotorHub");
        world.GetComponent<TransformComponent>(rotorHub)->position = Vec3(0.0f, 1.0f, 0.0f);
        spawnTile("Rotor_Center", Vec3(0, 0, 0), false, rotorHub);
        spawnTile("Rotor_S1",     Vec3(0, 0, 1), false, rotorHub);
        spawnTile("Rotor_S2",     Vec3(0, 0, 2), false, rotorHub);
        spawnTile("Rotor_W1",     Vec3(-1, 0, 0), false, rotorHub);
        spawnTile("Rotor_W2",     Vec3(-2, 0, 0), false, rotorHub);
        // 附带悬空上层挑梁：rot=0° 时在 (3,2,3)，转 180° 后精准嵌入中层缺口 (-3,2,-3)！
        spawnTile("Rotor_SkyPiece", Vec3(3, 1, 3), true, rotorHub);
        // 黄铜星盘旋钮（置于枢纽下方水面上方的醒目操作柄）
        Entity rotorWheel = spawnModel("assets/models/mv_rotary_wheel.glb", "RotorWheel",
                                       Vec3(0.0f, -0.58f, 0.0f), Vec3(0.0f), Vec3(1.15f), rotorHub);
        world.AddComponent<RigidBodyComponent>(rotorWheel).motionType = BodyMotionType::Kinematic;
        auto& rwCol = world.AddComponent<ColliderComponent>(rotorWheel);
        rwCol.shapeType = ColliderShapeType::Sphere;
        rwCol.sphereRadius = 0.85f;
        spawnPillarTo("Pillar_RotorCenter", 0, 0, 0.5f);

        // -------------------- 5.4 区块 2：西侧尖拱圣廊 & 符文开关 I --------------------
        spawnTile("West_GateTile", Vec3(-3, 1, 0));
        spawnTile("West_PlateTile", Vec3(-4, 1, 0));
        spawnPillarTo("Pillar_West_1", -3, 0, 0.5f);
        spawnPillarTo("Pillar_West_2", -4, 0, 0.5f);
        spawnModel("assets/models/mv_arch_gate.glb", "ArchGate_West", Vec3(-3.0f, 1.5f, 0.0f), Vec3(0, 90, 0));
        Entity plateAzure = spawnModel("assets/models/mv_pressure_plate.glb", "Plate_Azure", Vec3(-4.0f, 1.5f, 0.0f));
        world.AddComponent<RigidBodyComponent>(plateAzure).motionType = BodyMotionType::Static;
        auto& p1Col = world.AddComponent<ColliderComponent>(plateAzure);
        p1Col.shapeType = ColliderShapeType::Box;
        p1Col.boxHalfExtents = Vec3(0.45f, 0.25f, 0.45f);
        p1Col.isTrigger = true;

        // -------------------- 5.5 区块 2B：北侧升起石阶与中层悬崖 (由符文 I 升起) --------------------
        // 初始隐藏沉潜于水面之下 (offsetY = -2.4)，激活后升至 offsetY = 0
        Entity northBridgeGroup = world.CreateEntity("NorthBridgeGroup");
        world.GetComponent<TransformComponent>(northBridgeGroup)->position = Vec3(0.0f, -2.4f, 0.0f);
        spawnTile("North_0_-3", Vec3(0, 1, -3), false, northBridgeGroup);
        spawnModel("assets/models/mv_stair_flight.glb", "North_Stair", Vec3(0, 2, -4), Vec3(0.0f), Vec3(1.0f), northBridgeGroup);
        spawnTile("North_0_-5",  Vec3(0, 2, -5), false, northBridgeGroup);
        spawnTile("North_-1_-5", Vec3(-1, 2, -5), false, northBridgeGroup);
        spawnTile("North_-2_-5", Vec3(-2, 2, -5), false, northBridgeGroup);
        spawnTile("North_-3_-5", Vec3(-3, 2, -5), false, northBridgeGroup);
        spawnTile("North_-3_-4", Vec3(-3, 2, -4), false, northBridgeGroup);
        // 错觉断桥端点 A = (-4, 2, -3)（方位 0 下与 Terrace_B(-2,4,0) 精准 0 误差错觉对齐）
        spawnTile("Mid_IllusionA", Vec3(-4, 2, -3), true);
        spawnPillarTo("Pillar_MidA", -4, -3, 1.5f);

        // -------------------- 5.6 区块 3：高空珊瑚露台 & 守望渡鸦 & 符文开关 II (y = 4) --------------------
        spawnTile("Terrace_B", Vec3(-2, 4, 0), true);
        spawnTile("Terrace_M1", Vec3(-1, 4, 0), true);
        spawnTile("Terrace_M2", Vec3(0, 4, 0), true);
        spawnTile("Terrace_M3", Vec3(1, 4, 0), true);
        spawnTile("Terrace_E", Vec3(2, 4, 0), true);
        spawnTile("Terrace_PlateWing", Vec3(1, 4, -1), true);
        spawnPillarTo("Pillar_Terrace_L", -2, 0, 3.5f);
        spawnPillarTo("Pillar_Terrace_R",  2, 0, 3.5f);
        spawnModel("assets/models/mv_arch_gate.glb", "ArchGate_Terrace", Vec3(0.0f, 4.5f, 0.0f), Vec3(0, 90, 0));

        Entity plateGold = spawnModel("assets/models/mv_pressure_plate.glb", "Plate_Gold", Vec3(1.0f, 4.5f, -1.0f));
        world.AddComponent<RigidBodyComponent>(plateGold).motionType = BodyMotionType::Static;
        auto& p2Col = world.AddComponent<ColliderComponent>(plateGold);
        p2Col.shapeType = ColliderShapeType::Box;
        p2Col.boxHalfExtents = Vec3(0.45f, 0.25f, 0.45f);
        p2Col.isTrigger = true;

        // 守望渡鸦：巡逻高空珊瑚露台
        Entity crow = spawnModel("assets/models/mv_sentinel_crow.glb", "SentinelCrow", Vec3(0.0f, 4.5f, 0.0f), Vec3(0, 90, 0));
        world.AddComponent<RigidBodyComponent>(crow).motionType = BodyMotionType::Kinematic;
        auto& cCol = world.AddComponent<ColliderComponent>(crow);
        cCol.shapeType = ColliderShapeType::Capsule;
        cCol.capsuleRadius = 0.28f;
        cCol.capsuleHalfHeight = 0.35f;

        // -------------------- 5.7 机关 B：东侧升降棱镜图腾 (3, y_lift, 0) --------------------
        Entity totemLift = spawnModel("assets/models/mv_totem_prism.glb", "TotemLift", Vec3(3.0f, 2.0f, 0.0f));
        world.AddComponent<RigidBodyComponent>(totemLift).motionType = BodyMotionType::Kinematic;
        auto& tCol = world.AddComponent<ColliderComponent>(totemLift);
        tCol.shapeType = ColliderShapeType::Box;
        tCol.boxHalfExtents = Vec3(0.48f, 1.1f, 0.48f);

        // -------------------- 5.8 区块 4：顶层黄金悬臂桥 & 星晷圣坛 (y = 7) --------------------
        // 黄金悬臂桥 D = (1, 7, 1)：未压下符文 II 时沉降在 y=5.2，压住后升至 y=7.0
        Entity summitBridge = spawnTile("Summit_BridgeD", Vec3(1.0f, 5.2f, 1.0f), true);
        spawnTile("Summit_GateTile", Vec3(0, 7, 1), false);
        spawnTile("Summit_AltarTile", Vec3(0, 7, 0), false);
        spawnPillarTo("Pillar_Summit", 0, 0, 6.5f);
        spawnModel("assets/models/mv_arch_gate.glb", "ArchGate_Summit", Vec3(0.0f, 7.5f, 1.0f), Vec3(0, 0, 0));
        Entity altar = spawnModel("assets/models/mv_altar_monument.glb", "SummitAltar", Vec3(0.0f, 7.5f, 0.0f));
        world.AddComponent<RigidBodyComponent>(altar).motionType = BodyMotionType::Static;
        auto& aCol = world.AddComponent<ColliderComponent>(altar);
        aCol.shapeType = ColliderShapeType::Sphere;
        aCol.sphereRadius = 0.55f;
        aCol.isTrigger = true;

        // -------------------- 5.9 角色：主角艾拉 & 回响水晶分身 & 点击指示环 --------------------
        Entity hero = spawnModel("assets/models/mv_hero_ida.glb", "HeroIda", Vec3(0.0f, 1.5f, 4.0f), Vec3(0, 180, 0));
        world.AddComponent<RigidBodyComponent>(hero).motionType = BodyMotionType::Kinematic;
        auto& hCol = world.AddComponent<ColliderComponent>(hero);
        hCol.shapeType = ColliderShapeType::Capsule;
        hCol.capsuleRadius = 0.25f;
        hCol.capsuleHalfHeight = 0.4f;
        hCol.centerOffset = Vec3(0.0f, 0.55f, 0.0f);

        Entity echo = spawnModel("assets/models/mv_echo_avatar.glb", "EchoAvatar", Vec3(0.0f, -10.0f, 0.0f));
        for (Entity c : world.GetChildren(echo)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(c)) mr->visible = false;
        }

        Entity clickRing = spawnModel("assets/models/mv_click_ring.glb", "ClickRing", Vec3(0.0f, -10.0f, 0.0f));
        for (Entity c : world.GetChildren(clickRing)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(c)) mr->visible = false;
        }

        // -------------------- 5.10 四角莲花穹顶灯塔与暖色氛围点光源 --------------------
        struct LanternDef { const char* name; Vec3 pos; float scaleY; Vec3 lightColor; };
        const LanternDef lanterns[4] = {
            {"Lantern_SW", Vec3(-5.5f, -0.4f,  5.0f), 1.0f, Vec3(1.0f, 0.78f, 0.48f)},
            {"Lantern_SE", Vec3( 5.5f, -0.6f,  4.8f), 0.9f, Vec3(1.0f, 0.74f, 0.46f)},
            {"Lantern_NW", Vec3(-5.6f, -0.2f, -5.2f), 1.1f, Vec3(0.55f, 0.88f, 0.95f)},
            {"Lantern_NE", Vec3( 5.6f, -0.3f, -5.0f), 1.05f, Vec3(1.0f, 0.80f, 0.52f)}
        };
        for (const auto& l : lanterns) {
            spawnModel("assets/models/mv_lantern_tower.glb", l.name, l.pos, Vec3(0.0f), Vec3(1.0f, l.scaleY, 1.0f));
            Entity pl = world.CreateEntity(std::string(l.name) + "_Light");
            world.GetComponent<TransformComponent>(pl)->position = l.pos + Vec3(0.0f, 3.4f * l.scaleY, 0.0f);
            auto& lc = world.AddComponent<LightComponent>(pl);
            lc.type = LightType::Point;
            lc.color = l.lightColor;
            lc.intensity = 9.0f;
            lc.range = 13.0f;
        }

        // -------------------- 5.11 全局背景立体声配乐与游戏主控制器脚本 --------------------
        Entity bgm = world.CreateEntity("MonumentBGM");
        auto& bgmSrc = world.AddComponent<AudioSourceComponent>(bgm);
        bgmSrc.clipPath = "assets/audio/bgm_mirror_spire.wav";
        bgmSrc.loop = true;
        bgmSrc.spatial3D = false;
        bgmSrc.volume = 0.55f;
        bgmSrc.playOnStart = true;

        Entity gm = world.CreateEntity("MirrorSpireController");
        auto& sc = world.AddComponent<ScriptComponent>(gm);
        sc.scriptPath = "assets/scripts/mirror_spire_game.lua";
        sc.enabled = true;

        TransformSystem::UpdateAll(world);
        if (!SceneSerializer::SaveScene(world, "assets/scenes/mirror_spire.vscene").ok) {
            VIPTERRA_LOG_ERROR("AssetGen", "保存 mirror_spire.vscene 失败");
            return 1;
        }
    }

    // -------------------------------------------------------------------------
    // 6. 生成项目清单 game.vipproj
    // -------------------------------------------------------------------------
    ProjectConfig proj;
    proj.name = "镜塔回响 - Echoes of the Mirror Spire";
    proj.entryScene = "assets/scenes/mirror_spire.vscene";
    proj.defaultHdri = "assets/hdri/monument_twilight.hdr";
    proj.windowWidth = 1280;
    proj.windowHeight = 720;
    proj.renderDefaults.enableShadows = true;
    proj.renderDefaults.enableSSAO = true;
    proj.renderDefaults.enableIBL = true;
    proj.renderDefaults.exposure = 1.02f;
    proj.renderDefaults.tonemapMode = TonemapMode::ACES;
    ProjectConfig::SaveToFile("game.vipproj", proj);

    VIPTERRA_LOG_INFO("AssetGen", "《镜塔回响》全部原创美术、HDRI、音乐与关卡生成完毕！");
    return 0;
}
