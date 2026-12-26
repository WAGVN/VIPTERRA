/**
 * @file test_serialization_prefab.cpp
 * @brief 场景序列化（.vscene）与预制体（.vprefab）往返一致性单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/runtime/ProjectConfig.h"

using namespace vipterra;

TEST_CASE("Serialization - 全组件场景往返与父子 UUID 还原") {
    World src;
    Entity root = src.CreateEntity("RootObj");
    src.GetComponent<TransformComponent>(root)->position = Vec3(1.0f, 2.0f, 3.0f);
    auto& mr = src.AddComponent<MeshRendererComponent>(root);
    mr.primitive = PrimitiveMeshType::Cube;
    mr.material.baseColorFactor = Vec4(0.2f, 0.7f, 0.9f, 1.0f);
    mr.material.metallicFactor = 0.85f;
    mr.material.roughnessFactor = 0.25f;

    Entity child = src.CreateEntity("ChildLight");
    src.SetParent(child, root);
    auto& lt = src.AddComponent<LightComponent>(child);
    lt.type = LightType::Spot;
    lt.intensity = 7.5f;
    lt.castShadows = true;

    auto& rb = src.AddComponent<RigidBodyComponent>(root);
    rb.mass = 4.2f;
    rb.restitution = 0.6f;

    auto& col = src.AddComponent<ColliderComponent>(root);
    col.shapeType = ColliderShapeType::Box;
    col.boxHalfExtents = Vec3(0.5f, 1.0f, 0.5f);

    auto& audio = src.AddComponent<AudioSourceComponent>(child);
    audio.clipPath = "assets/audio/test_sfx.wav";
    audio.loop = true;

    const std::string scenePath = "test_output/roundtrip_test.vscene";
    REQUIRE(SceneSerializer::SaveScene(src, scenePath).ok);

    World dst;
    REQUIRE(SceneSerializer::LoadScene(dst, scenePath).ok);

    const Entity dRoot = dst.FindEntityByName("RootObj");
    const Entity dChild = dst.FindEntityByName("ChildLight");
    REQUIRE(dst.IsAlive(dRoot));
    REQUIRE(dst.IsAlive(dChild));
    CHECK(dst.GetParent(dChild) == dRoot);

    CHECK(dst.GetComponent<TransformComponent>(dRoot)->position.y == doctest::Approx(2.0f));
    CHECK(dst.GetComponent<MeshRendererComponent>(dRoot)->material.metallicFactor == doctest::Approx(0.85f));
    CHECK(dst.GetComponent<LightComponent>(dChild)->intensity == doctest::Approx(7.5f));
    CHECK(dst.GetComponent<RigidBodyComponent>(dRoot)->mass == doctest::Approx(4.2f));
    CHECK(dst.GetComponent<AudioSourceComponent>(dChild)->loop == true);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Serialization - 预制体模板缓存重保存失效与 ProjectConfig v2 往返") {
    SceneSerializer::ClearPrefabCache();
    const std::string prefabPath = "test_output/cached_prefab.vprefab";
    {
        World w;
        Entity e = w.CreateEntity("V1Prefab");
        w.AddComponent<LightComponent>(e).intensity = 2.5f;
        REQUIRE(SceneSerializer::SavePrefab(w, e, prefabPath).ok);
    }

    World dst;
    const Entity i1 = SceneSerializer::InstantiatePrefab(dst, prefabPath);
    REQUIRE(dst.IsAlive(i1));
    CHECK(dst.GetComponent<LightComponent>(i1)->intensity == doctest::Approx(2.5f));

    // 修改并重保存预制体，必须立即失效原型缓存
    {
        World w2;
        Entity e2 = w2.CreateEntity("V2Prefab");
        w2.AddComponent<LightComponent>(e2).intensity = 9.0f;
        REQUIRE(SceneSerializer::SavePrefab(w2, e2, prefabPath).ok);
    }
    const Entity i2 = SceneSerializer::InstantiatePrefab(dst, prefabPath);
    REQUIRE(dst.IsAlive(i2));
    CHECK(dst.GetComponent<TagComponent>(i2)->name == "V2Prefab");
    CHECK(dst.GetComponent<LightComponent>(i2)->intensity == doctest::Approx(9.0f));

    // ProjectConfig v2 渲染参数完整往返
    ProjectConfig cfg;
    cfg.name = "PresetGame";
    cfg.maxFps = 120;
    ApplyQualityPreset(cfg.renderDefaults, RenderQualityPreset::Medium);
    cfg.renderDefaults.sharpenStrength = 0.4f;
    cfg.renderDefaults.enableDynamicResolution = true;
    const std::string projPath = "test_output/v2_check.vipproj";
    REQUIRE(ProjectConfig::SaveToFile(projPath, cfg).ok);

    ProjectConfig loaded;
    REQUIRE(ProjectConfig::LoadFromFile(projPath, loaded).ok);
    CHECK(loaded.configVersion == 2);
    CHECK(loaded.maxFps == 120);
    CHECK(loaded.renderDefaults.qualityPreset == RenderQualityPreset::Medium);
    CHECK(loaded.renderDefaults.csmCascadeCount == 3);
    CHECK(loaded.renderDefaults.renderScale == doctest::Approx(0.85f));
    CHECK(loaded.renderDefaults.sharpenStrength == doctest::Approx(0.4f));
    CHECK(loaded.renderDefaults.enableDynamicResolution == true);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Serialization - 预制体保存与多次实例化 UUID 独立性") {
    World world;
    Entity proto = world.CreateEntity("CratePrefab");
    world.AddComponent<MeshRendererComponent>(proto).primitive = PrimitiveMeshType::Cube;
    world.AddComponent<RigidBodyComponent>(proto).mass = 2.0f;
    Entity sub = world.CreateEntity("Beacon");
    world.SetParent(sub, proto);
    world.AddComponent<LightComponent>(sub).type = LightType::Point;

    const std::string prefabPath = "test_output/crate_test.vprefab";
    REQUIRE(SceneSerializer::SavePrefab(world, proto, prefabPath).ok);

    const Entity instA = SceneSerializer::InstantiatePrefab(world, prefabPath, Vec3(-2.0f, 3.0f, 0.0f));
    const Entity instB = SceneSerializer::InstantiatePrefab(world, prefabPath, Vec3(2.0f, 3.0f, 0.0f));
    REQUIRE(world.IsAlive(instA));
    REQUIRE(world.IsAlive(instB));
    CHECK(instA != instB);
    CHECK(world.GetComponent<TagComponent>(instA)->uuid != world.GetComponent<TagComponent>(instB)->uuid);
    CHECK(world.GetChildren(instA).size() == 1);
    CHECK(world.GetChildren(instB).size() == 1);
    CHECK(world.GetComponent<TransformComponent>(instA)->position.x == doctest::Approx(-2.0f));
    CHECK(world.GetComponent<TransformComponent>(instB)->position.x == doctest::Approx(2.0f));

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Serialization - 预制体模板缓存重保存失效与 ProjectConfig v2 往返") {
    SceneSerializer::ClearPrefabCache();
    const std::string prefabPath = "test_output/cached_prefab.vprefab";
    {
        World w;
        Entity e = w.CreateEntity("V1Prefab");
        w.AddComponent<LightComponent>(e).intensity = 2.5f;
        REQUIRE(SceneSerializer::SavePrefab(w, e, prefabPath).ok);
    }

    World dst;
    const Entity i1 = SceneSerializer::InstantiatePrefab(dst, prefabPath);
    REQUIRE(dst.IsAlive(i1));
    CHECK(dst.GetComponent<LightComponent>(i1)->intensity == doctest::Approx(2.5f));

    // 修改并重保存预制体，必须立即失效原型缓存
    {
        World w2;
        Entity e2 = w2.CreateEntity("V2Prefab");
        w2.AddComponent<LightComponent>(e2).intensity = 9.0f;
        REQUIRE(SceneSerializer::SavePrefab(w2, e2, prefabPath).ok);
    }
    const Entity i2 = SceneSerializer::InstantiatePrefab(dst, prefabPath);
    REQUIRE(dst.IsAlive(i2));
    CHECK(dst.GetComponent<TagComponent>(i2)->name == "V2Prefab");
    CHECK(dst.GetComponent<LightComponent>(i2)->intensity == doctest::Approx(9.0f));

    // ProjectConfig v2 渲染参数完整往返
    ProjectConfig cfg;
    cfg.name = "PresetGame";
    cfg.maxFps = 120;
    ApplyQualityPreset(cfg.renderDefaults, RenderQualityPreset::Medium);
    cfg.renderDefaults.sharpenStrength = 0.4f;
    cfg.renderDefaults.enableDynamicResolution = true;
    const std::string projPath = "test_output/v2_check.vipproj";
    REQUIRE(ProjectConfig::SaveToFile(projPath, cfg).ok);

    ProjectConfig loaded;
    REQUIRE(ProjectConfig::LoadFromFile(projPath, loaded).ok);
    CHECK(loaded.configVersion == 2);
    CHECK(loaded.maxFps == 120);
    CHECK(loaded.renderDefaults.qualityPreset == RenderQualityPreset::Medium);
    CHECK(loaded.renderDefaults.csmCascadeCount == 3);
    CHECK(loaded.renderDefaults.renderScale == doctest::Approx(0.85f));
    CHECK(loaded.renderDefaults.sharpenStrength == doctest::Approx(0.4f));
    CHECK(loaded.renderDefaults.enableDynamicResolution == true);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}
