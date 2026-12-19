/**
 * @file main_asset_gen.cpp
 * @brief VIPTERRA 标准演示与集成测试资产生成器
 * @details 一键生成标准 PBR glTF 模型（.glb）、测试音频（.wav）、预制体（.vprefab）与全功能集成场景（.vscene）
 */

#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/World.h"
#include "vipterra/runtime/ProjectConfig.h"

int main() {
    using namespace vipterra;

    FileSystem::EnsureDirectory("assets/models");
    FileSystem::EnsureDirectory("assets/audio");
    FileSystem::EnsureDirectory("assets/prefabs");
    FileSystem::EnsureDirectory("assets/scenes");

    // 1. 生成含完整 PBR 贴图的 glTF 2.0 模型 (.glb)
    GltfLoader::WriteProceduralShowcaseGlb("assets/models/pbr_showcase_orb.glb", false);
    GltfLoader::WriteProceduralShowcaseGlb("assets/models/pbr_crate.glb", true);

    // 2. 生成标准 PCM 16-bit WAV 音效
    ProceduralAudio::WriteChimeWav("assets/audio/chime.wav", 0.8f);
    ProceduralAudio::WriteImpactWav("assets/audio/impact.wav", 0.25f);
    ProceduralAudio::WriteAmbientPadWav("assets/audio/ambient_pad.wav", 2.0f);

    // 3. 生成动态刚体预制体（assets/prefabs/dynamic_crate.vprefab）
    {
        World prefabWorld;
        Entity crate = prefabWorld.CreateEntity("DynamicCrate");
        auto& mr = prefabWorld.AddComponent<MeshRendererComponent>(crate);
        mr.primitive = PrimitiveMeshType::Cube;
        mr.material.baseColorFactor = Vec4(0.86f, 0.56f, 0.22f, 1.0f);
        mr.material.metallicFactor = 0.65f;
        mr.material.roughnessFactor = 0.32f;
        auto& rb = prefabWorld.AddComponent<RigidBodyComponent>(crate);
        rb.motionType = BodyMotionType::Dynamic;
        rb.mass = 2.0f;
        rb.restitution = 0.35f;
        auto& col = prefabWorld.AddComponent<ColliderComponent>(crate);
        col.shapeType = ColliderShapeType::Box;
        col.boxHalfExtents = Vec3(0.5f);
        SceneSerializer::SavePrefab(prefabWorld, crate, "assets/prefabs/dynamic_crate.vprefab");
    }

    // 4. 构建全功能集成测试场景（assets/scenes/integration_showcase.vscene）
    {
        World world;

        // 环境与 Poly Haven IBL
        Entity env = world.CreateEntity("Environment");
        auto& ec = world.AddComponent<EnvironmentComponent>(env);
        ec.hdriPath = "assets/hdri/studio_small_08_1k.hdr";
        ec.intensity = 0.85f;
        ec.skyboxExposure = 0.55f;
        ec.drawSkybox = true;

        // 主相机 + 3D 音频听者
        Entity cam = world.CreateEntity("MainCamera");
        auto* camTf = world.GetComponent<TransformComponent>(cam);
        camTf->position = Vec3(0.0f, 2.8f, 7.6f);
        camTf->rotation = glm::quatLookAt(glm::normalize(Vec3(0.0f, 0.9f, 0.0f) - camTf->position), Vec3(0, 1, 0));
        auto& cc = world.AddComponent<CameraComponent>(cam);
        cc.isPrimary = true;
        cc.fovDegrees = 52.0f;
        world.AddComponent<AudioListenerComponent>(cam).isPrimary = true;

        // 主方向光（开启 2048² 软阴影）
        Entity sun = world.CreateEntity("SunLight");
        world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-46.0f, 38.0f, 0.0f));
        auto& sl = world.AddComponent<LightComponent>(sun);
        sl.type = LightType::Directional;
        sl.color = Vec3(1.0f, 0.96f, 0.90f);
        sl.intensity = 3.2f;
        sl.castShadows = true;

        // 辅点光源（暖色补光体现高光层次）
        Entity fillLight = world.CreateEntity("WarmPointLight");
        world.GetComponent<TransformComponent>(fillLight)->position = Vec3(-3.2f, 2.8f, 2.4f);
        auto& pl = world.AddComponent<LightComponent>(fillLight);
        pl.type = LightType::Point;
        pl.color = Vec3(1.0f, 0.72f, 0.45f);
        pl.intensity = 6.0f;
        pl.range = 14.0f;

        // 静态地面
        Entity floor = world.CreateEntity("Ground");
        world.GetComponent<TransformComponent>(floor)->position = Vec3(0.0f, 0.0f, 0.0f);
        world.GetComponent<TransformComponent>(floor)->scale = Vec3(1.8f, 1.0f, 1.8f);
        auto& fm = world.AddComponent<MeshRendererComponent>(floor);
        fm.primitive = PrimitiveMeshType::Plane;
        fm.castShadows = false;
        fm.receiveShadows = true;
        fm.material.baseColorFactor = Vec4(0.38f, 0.40f, 0.44f, 1.0f);
        fm.material.metallicFactor = 0.05f;
        fm.material.roughnessFactor = 0.72f;
        world.AddComponent<RigidBodyComponent>(floor).motionType = BodyMotionType::Static;
        auto& fcol = world.AddComponent<ColliderComponent>(floor);
        fcol.shapeType = ColliderShapeType::Box;
        fcol.boxHalfExtents = Vec3(9.0f, 0.1f, 9.0f);
        fcol.centerOffset = Vec3(0.0f, -0.1f, 0.0f);

        // 金属/粗糙度渐变展示球阵
        for (int i = 0; i < 4; ++i) {
            Entity orb = world.CreateEntity("PbrSphere_" + std::to_string(i));
            world.GetComponent<TransformComponent>(orb)->position = Vec3(-2.6f + i * 1.73f, 0.65f, -1.6f);
            auto& om = world.AddComponent<MeshRendererComponent>(orb);
            om.primitive = PrimitiveMeshType::Sphere;
            om.material.baseColorFactor = (i % 2 == 0) ? Vec4(0.95f, 0.75f, 0.30f, 1.0f) : Vec4(0.18f, 0.56f, 0.90f, 1.0f);
            om.material.metallicFactor = (i % 2 == 0) ? 1.0f : 0.1f;
            om.material.roughnessFactor = 0.12f + i * 0.24f;
        }

        // 动态物理球（会自由落体穿过触发器并碰撞地面）
        Entity dynBall = world.CreateEntity("FallingPhysicsBall");
        world.GetComponent<TransformComponent>(dynBall)->position = Vec3(0.0f, 3.8f, 0.8f);
        auto& bm = world.AddComponent<MeshRendererComponent>(dynBall);
        bm.primitive = PrimitiveMeshType::Sphere;
        bm.material.baseColorFactor = Vec4(0.92f, 0.26f, 0.24f, 1.0f);
        bm.material.metallicFactor = 0.25f;
        bm.material.roughnessFactor = 0.28f;
        auto& brb = world.AddComponent<RigidBodyComponent>(dynBall);
        brb.motionType = BodyMotionType::Dynamic;
        brb.mass = 2.0f;
        brb.restitution = 0.45f;
        auto& bcol = world.AddComponent<ColliderComponent>(dynBall);
        bcol.shapeType = ColliderShapeType::Sphere;
        bcol.sphereRadius = 0.5f;

        // 触发器区域
        Entity trigger = world.CreateEntity("GoalTrigger");
        world.GetComponent<TransformComponent>(trigger)->position = Vec3(0.0f, 1.0f, 0.8f);
        world.AddComponent<RigidBodyComponent>(trigger).motionType = BodyMotionType::Static;
        auto& tcol = world.AddComponent<ColliderComponent>(trigger);
        tcol.shapeType = ColliderShapeType::Box;
        tcol.boxHalfExtents = Vec3(1.5f, 1.0f, 1.5f);
        tcol.isTrigger = true;

        // 3D 空间音频源
        Entity audioEnt = world.CreateEntity("AmbientAudioEmitter");
        world.GetComponent<TransformComponent>(audioEnt)->position = Vec3(2.0f, 1.2f, 0.5f);
        auto& as = world.AddComponent<AudioSourceComponent>(audioEnt);
        as.clipPath = "assets/audio/ambient_pad.wav";
        as.loop = true;
        as.volume = 0.4f;
        as.playOnStart = true;

        // Lua 集成验证控制器
        Entity scriptCtrl = world.CreateEntity("IntegrationController");
        auto& sc = world.AddComponent<ScriptComponent>(scriptCtrl);
        sc.scriptPath = "assets/scripts/integration_suite.lua";
        sc.enabled = true;

        SceneSerializer::SaveScene(world, "assets/scenes/integration_showcase.vscene");
    }

    // 5. 生成默认项目清单 game.vipproj
    ProjectConfig proj;
    proj.name = "VIPTERRA Showcase";
    proj.entryScene = "assets/scenes/integration_showcase.vscene";
    ProjectConfig::SaveToFile("game.vipproj", proj);

    VIPTERRA_LOG_INFO("AssetGen", "全部标准演示资产生成完成！");
    return 0;
}
