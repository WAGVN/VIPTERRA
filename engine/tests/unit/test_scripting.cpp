/**
 * @file test_scripting.cpp
 * @brief Lua 5.4.8 + sol2 脚本系统全 API 与生命周期单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/script/ScriptEngine.h"

using namespace vipterra;

TEST_CASE("Script - 生命周期回调、实体组件读写、物理控制与预制体实例化") {
    World world;
    PhysicsWorld physics;
    AudioEngine audio;
    Input input;
    Clock clock;
    REQUIRE(physics.Initialize());
    REQUIRE(audio.Initialize(true));

    // 先保存一个测试预制体供 Lua 动态实例化
    const std::string prefabPath = "test_output/lua_test_prefab.vprefab";
    Entity proto = world.CreateEntity("ProtoCube");
    world.AddComponent<MeshRendererComponent>(proto).primitive = PrimitiveMeshType::Cube;
    world.AddComponent<RigidBodyComponent>(proto).mass = 1.5f;
    world.AddComponent<ColliderComponent>(proto).shapeType = ColliderShapeType::Box;
    REQUIRE(SceneSerializer::SavePrefab(world, proto, prefabPath).ok);
    world.DestroyEntity(proto);

    ScriptEngine scripts;
    REQUIRE(scripts.Initialize({ &world, &physics, &audio, &input, &clock, nullptr, nullptr }));

    Entity host = world.CreateEntity("ScriptHost");
    auto& sc = world.AddComponent<ScriptComponent>(host);
    sc.inlineSource = R"(
        local M = { ticks = 0 }
        function M:on_create()
            g_created = true
        end
        function M:on_start()
            g_started = true
            local p = Math.vec3(1, 2, 3)
            self.entity:get_transform().position = p
            local spawned = World.instantiate_prefab("test_output/lua_test_prefab.vprefab", Math.vec3(0, 5, 0), "SpawnedByLua")
            g_spawned_ok = spawned:is_valid()
            g_spawned_id = spawned:get_name()
        end
        function M:on_update(dt)
            self.ticks = self.ticks + 1
            g_ticks = self.ticks
        end
        function M:on_destroy()
            g_destroyed = true
        end
        return M
    )";

    scripts.SyncScripts();
    CHECK(scripts.GetGlobalBool("g_created"));
    CHECK(scripts.GetGlobalBool("g_started"));
    CHECK(scripts.GetGlobalBool("g_spawned_ok"));
    CHECK(scripts.GetGlobalString("g_spawned_id") == "SpawnedByLua");
    CHECK(world.GetComponent<TransformComponent>(host)->position.z == doctest::Approx(3.0f));

    scripts.OnUpdate(1.0f / 60.0f);
    scripts.OnUpdate(1.0f / 60.0f);
    CHECK(scripts.GetGlobalNumber("g_ticks") == doctest::Approx(2.0));

    // Lua 运行时错误安全捕获测试（不应崩溃引擎）
    const Result bad = scripts.ExecuteString("non_existent_fn()");
    CHECK_FALSE(bad.ok);
    CHECK(scripts.GetErrorCount() == 1);

    scripts.NotifyEntityDestroyed(host);
    CHECK(scripts.GetGlobalBool("g_destroyed"));

    scripts.Shutdown();
    audio.Shutdown();
    physics.Shutdown();

    std::error_code ec;
    fs::remove_all("test_output", ec);
}
