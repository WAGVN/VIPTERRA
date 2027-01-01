/**
 * @file test_scripting.cpp
 * @brief Lua 5.4.8 + sol2 脚本系统全 API 与生命周期单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/ai/AiSystem.h"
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

    AiSystem ai;
    ScriptContext ctx;
    ctx.world = &world;
    ctx.physics = &physics;
    ctx.audio = &audio;
    ctx.input = &input;
    ctx.clock = &clock;
    ctx.ai = &ai;

    ScriptEngine scripts;
    REQUIRE(scripts.Initialize(ctx));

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

TEST_CASE("Script - Vec2/Vec3/Vec4/Quat 算术元方法与安全除法") {
    World world;
    PhysicsWorld physics;
    AudioEngine audio;
    Input input;
    Clock clock;
    REQUIRE(physics.Initialize());
    REQUIRE(audio.Initialize(true));

    AiSystem ai;
    ScriptContext ctx;
    ctx.world = &world;
    ctx.physics = &physics;
    ctx.audio = &audio;
    ctx.input = &input;
    ctx.clock = &clock;
    ctx.ai = &ai;

    ScriptEngine scripts;
    REQUIRE(scripts.Initialize(ctx));

    const Result res = scripts.ExecuteString(R"(
        -- 同时验证 Vec3.new 与 Math.vec2/3/4 构造方式
        local v3a = Vec3.new(4, 6, 8)
        local Vec2, Vec3, Vec4 = Math.vec2, Math.vec3, Math.vec4

        -- 复现 MiniCraft trySwordAttack 表达式：Vec3 / float 与点乘
        local toPig = Vec3(3, 0, 4)
        local dist = toPig:length()
        local dir = toPig / dist
        g_dir_dot = dir:dot(Vec3(0.6, 0.0, 0.8))

        -- Vec3 完整运算符（+ - 一元- 标量* 分量* 标量/ 分量/ 除零保护 ==）
        local v3b = Vec3(2, 3, 4)
        local v3divScalar = v3a / 2.0
        local v3divVec = v3a / v3b
        local v3mulVec = v3b * Vec3(2, 2, 2)
        local v3neg = -v3b
        local v3zero = v3a / 0.0
        g_v3_ops_ok = (v3divScalar == Vec3(2, 3, 4))
            and (v3divVec == Vec3(2, 2, 2))
            and (v3mulVec == Vec3(4, 6, 8))
            and (v3neg == Vec3(-2, -3, -4))
            and (v3zero == Vec3(0, 0, 0))
            and (2.0 * v3b == Vec3(4, 6, 8))
            and (Vec3(0, 0, 0):normalize() == Vec3(0, 0, 0))

        -- Vec2 完整运算符
        local v2a = Vec2(6, 8)
        local v2b = (v2a / 2.0) + Vec2(1, -1)
        g_v2_ops_ok = (v2b == Vec2(4, 3))
            and (v2a:length() == 10.0)
            and ((-Vec2(1, 2)) == Vec2(-1, -2))
            and ((Vec2(4, 9) / Vec2(2, 3)) == Vec2(2, 3))
            and ((Vec2(1, 2) / 0.0) == Vec2(0, 0))
            and (Vec2(3, 4):dot(Vec2(1, 2)) == 11.0)

        -- Vec4 完整运算符
        local v4a = Vec4(2, 4, 6, 8)
        local v4b = v4a / 2.0
        g_v4_ops_ok = (v4b == Vec4(1, 2, 3, 4))
            and ((v4b * 2.0 - v4a) == Vec4(0, 0, 0, 0))
            and ((v4a / Vec4(2, 2, 3, 4)) == Vec4(1, 2, 2, 2))
            and ((v4a / 0.0) == Vec4(0, 0, 0, 0))

        -- Quat 旋转与乘法
        local q = Quat.from_euler_deg(0, 90, 0):normalize()
        local rotated = q * Vec3(0, 0, -1)
        g_quat_x = rotated.x
        g_quat_z = rotated.z
    )");
    CHECK(res.ok);
    CHECK(scripts.GetErrorCount() == 0);
    CHECK(scripts.GetGlobalNumber("g_dir_dot") == doctest::Approx(1.0));
    CHECK(scripts.GetGlobalBool("g_v3_ops_ok"));
    CHECK(scripts.GetGlobalBool("g_v2_ops_ok"));
    CHECK(scripts.GetGlobalBool("g_v4_ops_ok"));
    CHECK(scripts.GetGlobalNumber("g_quat_x") == doctest::Approx(-1.0).epsilon(0.001));
    CHECK(scripts.GetGlobalNumber("g_quat_z") == doctest::Approx(0.0).epsilon(0.001));

    scripts.Shutdown();
    audio.Shutdown();
    physics.Shutdown();
}

TEST_CASE("Script Regression: re-entrant destroy during on_create and on_destroy") {
    World world;
    PhysicsWorld physics;
    AudioEngine audio;
    Input input;
    Clock clock;
    REQUIRE(physics.Initialize());
    REQUIRE(audio.Initialize(true));

    AiSystem ai;
    ScriptContext ctx;
    ctx.world = &world;
    ctx.physics = &physics;
    ctx.audio = &audio;
    ctx.input = &input;
    ctx.clock = &clock;
    ctx.ai = &ai;

    ScriptEngine scripts;
    REQUIRE(scripts.Initialize(ctx));

    Entity target = world.CreateEntity("TargetVictim");
    world.AddComponent<ScriptComponent>(target).inlineSource = R"(
        local M = {}
        g_destroy_calls = g_destroy_calls or 0
        function M:on_destroy()
            g_destroy_calls = g_destroy_calls + 1
            World.destroy_entity(self.entity)
        end
        return M
    )";

    scripts.OnUpdate(0.016f);

    Entity killer = world.CreateEntity("KillerOnCreate");
    world.AddComponent<ScriptComponent>(killer).inlineSource = R"(
        local M = {}
        function M:on_create()
            local t = World.find_entity("TargetVictim")
            if t then
                World.destroy_entity(t)
            end
        end
        return M
    )";

    scripts.OnUpdate(0.016f);
    CHECK_FALSE(world.IsAlive(target));
    CHECK(scripts.GetGlobalNumber("g_destroy_calls") == doctest::Approx(1.0));
    CHECK(scripts.GetErrorCount() == 0);

    scripts.Shutdown();
    audio.Shutdown();
    physics.Shutdown();
}

TEST_CASE("Script Regression: Lua sandbox security, destroyed entity safety & documented API aliases") {
    World world;
    PhysicsWorld physics;
    AudioEngine audio;
    Input input;
    Clock clock;
    REQUIRE(physics.Initialize());
    REQUIRE(audio.Initialize(true));

    AiSystem ai;
    ScriptContext ctx;
    ctx.world = &world;
    ctx.physics = &physics;
    ctx.audio = &audio;
    ctx.input = &input;
    ctx.clock = &clock;
    ctx.ai = &ai;

    ScriptEngine scripts;
    REQUIRE(scripts.Initialize(ctx));

    const auto res = scripts.ExecuteString(R"(
        -- 1. 危险 OS / 文件 IO 与二进制字节码加载均被禁用，同时保留 os.getenv / os.clock / os.time
        g_sandbox_ok = (os.execute == nil)
            and (os.remove == nil)
            and (os.rename == nil)
            and (os.exit == nil)
            and (dofile == nil)
            and (loadfile == nil)
            and (type(os.getenv) == "function")
            and (type(os.clock()) == "number")
            and (type(os.time()) == "number")

        local dumped = string.dump(function() return 1 end)
        local badChunk = load(dumped)
        g_binary_load_blocked = (badChunk == nil)

        -- 2. 已销毁实体的组件访问必须安全返回 nil / false
        local dead = World.create_entity("TempDead")
        World.destroy_entity(dead)
        g_dead_safe = (not dead:is_valid())
            and (dead:get_transform() == nil)
            and (dead:has_rigidbody() == false)
            and (dead:get_rigidbody() == nil)

        -- 3. 文档公布的 Lua API 别名均可用
        local ally = World.create_entity("LuaAliasNpc")
        AI.set_bb_number(ally, "hp", 88.5)
        g_bb_val = AI.get_bb_number(ally, "hp", 0.0)
        g_aliases_ok = (type(Navigation.set_nav_target) == "function")
            and (type(Navigation.stop_agent) == "function")
            and (type(Save.save_json) == "function")
            and (type(Save.load_json) == "function")
            and (type(Streamer.loaded_count) == "function")
            and (MovementMode ~= nil)
            and (MovementMode.Walking ~= nil)
    )");
    CHECK(res.ok);
    CHECK(scripts.GetErrorCount() == 0);
    CHECK(scripts.GetGlobalBool("g_sandbox_ok"));
    CHECK(scripts.GetGlobalBool("g_binary_load_blocked"));
    CHECK(scripts.GetGlobalBool("g_dead_safe"));
    CHECK(scripts.GetGlobalNumber("g_bb_val") == doctest::Approx(88.5));
    CHECK(scripts.GetGlobalBool("g_aliases_ok"));

    scripts.Shutdown();
    audio.Shutdown();
    physics.Shutdown();
}
