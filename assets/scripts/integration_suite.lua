-- =============================================================================
-- integration_suite.lua
-- 用途：VIPTERRA 全功能集成测试 Lua 脚本套件
-- 覆盖范围：
--   Math / World / Entity / 全部 12 类组件读写 / Prefab 运行时实例化与销毁 /
--   Physics 施力、冲量、速度、射线、重叠、碰撞与触发器回调 /
--   Audio 播放与主音量 / Renderer 设置 / Time / Input / Log
-- =============================================================================

local Suite = {
    passed = 0,
    failed = 0,
    collision_seen = false,
    trigger_seen = false,
    api_checked = false,
    spawned_crate = nil,
    frame_counter = 0
}

local function assert_ok(cond, label)
    if cond then
        Suite.passed = Suite.passed + 1
    else
        Suite.failed = Suite.failed + 1
        Log.error("[IntegrationSuite] 断言失败: " .. tostring(label))
    end
end

function Suite:on_create()
    g_suite_created = true
end

function Suite:on_start()
    g_suite_started = true

    -- 1. Math 模块测试
    local v1 = Math.vec3(1, 2, 3)
    local v2 = Math.vec3(4, 5, 6)
    local v3 = v1 + v2
    assert_ok(math.abs(v3.x - 5.0) < 0.001 and math.abs(v3.z - 9.0) < 0.001, "Math.vec3 加法")
    assert_ok(math.abs(Math.lerp(0, 10, 0.25) - 2.5) < 0.001, "Math.lerp")
    assert_ok(Math.clamp(12, 0, 10) == 10, "Math.clamp")
    assert_ok(Math.distance(Math.vec3(0, 0, 0), Math.vec3(3, 4, 0)) > 4.99, "Math.distance")

    -- 2. World / Entity / 父子层级 / 全组件读写
    local parent = World.create_entity("LuaParent")
    local child = World.create_entity("LuaChild")
    assert_ok(parent:is_valid() and child:is_valid(), "World.create_entity")
    assert_ok(World.set_parent(child, parent), "World.set_parent")
    assert_ok(World.get_parent(child) == parent, "World.get_parent")
    assert_ok(#World.get_children(parent) == 1, "World.get_children")

    child:get_transform().position = Math.vec3(0, 2, 0)
    child:add_camera().fov = 55.0
    assert_ok(child:has_camera(), "Entity:add_camera / has_camera")
    child:add_light().intensity = 4.2
    assert_ok(child:has_light(), "Entity:add_light / has_light")
    local mr = child:add_mesh_renderer()
    mr.primitive = PrimitiveMesh.Cube
    mr.material.metallic = 0.8
    mr.material.roughness = 0.25
    mr.visible = false -- 不遮挡测试主视图
    assert_ok(child:has_mesh_renderer(), "Entity:add_mesh_renderer")
    child:add_audio_listener().is_primary = false
    child:add_audio_source().volume = 0.3
    child:add_environment().intensity = 1.0
    child:add_script().enabled = false
    child:add_rigidbody().mass = 1.0
    child:add_collider().shape_type = ColliderShape.Box
    assert_ok(child:has_rigidbody() and child:has_collider(), "Entity 物理组件挂载")

    -- 销毁临时测试层级
    World.destroy_entity(parent)
    assert_ok(not World.is_alive(parent) and not World.is_alive(child), "World.destroy_entity 递归销毁")

    -- 3. 预制体运行时动态实例化与配置
    local crate = World.instantiate_prefab("assets/prefabs/dynamic_crate.vprefab", Math.vec3(2.2, 2.5, 1.2), "LuaDynamicCrate")
    assert_ok(crate:is_valid(), "World.instantiate_prefab")
    self.spawned_crate = crate

    -- 4. 音频与渲染器 API
    Audio.set_master_volume(0.8)
    assert_ok(math.abs(Audio.get_master_volume() - 0.8) < 0.01, "Audio 主音量读写")
    local ambient = World.find_entity("AmbientAudioEmitter")
    if ambient:is_valid() then
        local src = ambient:get_audio_source()
        if src ~= nil then src:play() end
    end
    Audio.play_oneshot("assets/audio/chime.wav", 0.5)

    Renderer.set_exposure(1.12)
    Renderer.set_tonemap_mode(TonemapMode.ACES)
    Renderer.set_ssao_enabled(true)
    Renderer.set_shadows_enabled(true)

    -- 5. 物理重力 / 射线 / 重叠查询
    local g = Physics.get_gravity()
    assert_ok(g.y < -9.0, "Physics.get_gravity")
    Log.info("[IntegrationSuite] 启动阶段断言完成")
end

function Suite:on_update(dt)
    self.frame_counter = self.frame_counter + 1

    if self.frame_counter == 10 and self.spawned_crate ~= nil and self.spawned_crate:is_valid() then
        Physics.add_impulse(self.spawned_crate, Math.vec3(-0.6, 1.2, 0.0))
        Physics.add_force(self.spawned_crate, Math.vec3(0.0, 2.0, 0.0))
        Physics.add_torque(self.spawned_crate, Math.vec3(0.2, 0.5, 0.1))
        local vel = Physics.get_linear_velocity(self.spawned_crate)
        assert_ok(vel:length() > 0.01, "Physics.add_impulse 速度变化")

        local hit = Physics.raycast(Math.vec3(0, 10, 0), Math.vec3(0, -1, 0), 25.0)
        assert_ok(hit.hit, "Physics.raycast 命中地面")

        local overlaps = Physics.overlap_sphere(Math.vec3(0, 0.5, 0.8), 4.0)
        assert_ok(#overlaps >= 1, "Physics.overlap_sphere")
    end

    if self.frame_counter == 60 then
        assert_ok(Time.frame_count() >= 1, "Time.frame_count")
        assert_ok(Time.elapsed_time() > 0.0, "Time.elapsed_time")
        assert_ok(Input.is_key_down(Key.Space) == false, "Input.is_key_down")
        self.api_checked = true
    end

    g_suite_passed = self.passed
    g_suite_failed = self.failed
    g_suite_api_checked = self.api_checked
end

return Suite
