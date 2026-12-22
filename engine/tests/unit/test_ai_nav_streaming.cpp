/**
 * @file test_ai_nav_streaming.cpp
 * @brief 导航寻路（体素 3D A* & 2.5D 地形 NavGrid）、模块化 AI（Blackboard/BehaviorTree/感知仇恨日程）与开放世界流式加载/原点偏移测试
 */

#include <doctest/doctest.h>

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <cmath>

using namespace vipterra;

TEST_CASE("NavigationSystem - 体素 3D A* 爬坡/避岩浆/游泳 与 2.5D 地形 NavGrid 寻路平滑") {
    VoxelWorld voxels;
    voxels.GetOrCreateChunk(0, 0);
    for (int z = 1; z <= 10; ++z) {
        for (int x = 1; x <= 10; ++x) {
            voxels.SetBlock(x, 1, z, 3);
        }
    }
    // 放置 1 格台阶与一滩岩浆 (13) 阻挡直行路线
    voxels.SetBlock(5, 2, 5, 3);
    voxels.SetBlock(4, 2, 5, 13);
    voxels.SetBlock(4, 2, 4, 13);

    VoxelPathParams walkParams;
    walkParams.mode = VoxelMoveMode::Walk;
    const auto path = NavigationSystem::FindVoxelPath(voxels, IVec3(2, 2, 5), IVec3(8, 2, 5), walkParams);
    REQUIRE(!path.empty());
    CHECK(path.front().x == doctest::Approx(2.5f));
    CHECK(path.back().x == doctest::Approx(8.5f));
    for (const Vec3& p : path) {
        const IVec3 ip(static_cast<int>(std::floor(p.x)), static_cast<int>(std::floor(p.y)), static_cast<int>(std::floor(p.z)));
        CHECK(voxels.GetBlock(ip.x, ip.y, ip.z) != 13);
    }

    // 水体 3D 游泳寻路
    for (int y = 10; y <= 14; ++y) {
        for (int x = 1; x <= 6; ++x) {
            voxels.SetBlock(x, y, 2, 8);
        }
    }
    VoxelPathParams swimParams;
    swimParams.mode = VoxelMoveMode::Swim;
    swimParams.agentHeightBlocks = 1;
    const auto swimPath = NavigationSystem::FindVoxelPath(voxels, IVec3(1, 10, 2), IVec3(6, 13, 2), swimParams);
    REQUIRE(!swimPath.empty());
    CHECK(swimPath.back().y == doctest::Approx(13.0f));

    // 2.5D 地形 NavGrid + 障碍物 AABB + 路径平滑
    World world;
    AssetManager assets;
    TerrainSystem terrainSys;
    Entity ter = world.CreateEntity("NavTerrain");
    auto& tc = world.AddComponent<TerrainComponent>(ter);
    tc.sizeX = 40.0f;
    tc.sizeZ = 40.0f;
    tc.maxHeight = 4.0f;
    tc.sampleCount = 16;
    tc.heights.assign(16u * 16u, 0.1f);
    tc.dirty = true;
    terrainSys.Update(world, assets);

    NavGrid grid;
    AABB pillar{Vec3(18.0f, 0.0f, 16.0f), Vec3(22.0f, 6.0f, 24.0f), true};
    REQUIRE(grid.BuildFromTerrain(world, ter, 2.0f, 45.0f, {pillar}));
    const auto gridPath = grid.FindPath(Vec3(10.0f, 0.0f, 20.0f), Vec3(30.0f, 0.0f, 20.0f), true);
    REQUIRE(gridPath.size() >= 2);
    CHECK(glm::distance(Vec2(gridPath.back().x, gridPath.back().z), Vec2(30.0f, 20.0f)) < 2.5f);
}

TEST_CASE("AiSystem - 黑板、行为树、视锥感知、仇恨表、牵引与日程查询") {
    World world;
    AiSystem ai;
    ai.RegisterSchedule("Villager", {
        {0.0f, 0.5f, "Work"},
        {0.5f, 0.8f, "Gather"},
        {0.8f, 1.0f, "Sleep"}
    });
    CHECK(ai.QueryScheduleActivity("Villager", 0.25f) == "Work");
    CHECK(ai.QueryScheduleActivity("Villager", 0.65f) == "Gather");
    CHECK(ai.QueryScheduleActivity("Villager", 0.90f) == "Sleep");

    Entity player = world.CreateEntity("Player");
    world.GetComponent<TagComponent>(player)->tag = "Player";
    world.GetComponent<TransformComponent>(player)->position = Vec3(0.0f, 0.0f, -8.0f);

    Entity guard = world.CreateEntity("Guard");
    world.GetComponent<TransformComponent>(guard)->position = Vec3(0.0f, 0.0f, 0.0f);
    auto& perc = world.AddComponent<AiPerceptionComponent>(guard);
    perc.sightRange = 15.0f;
    perc.sightFovDeg = 120.0f;
    perc.leashDistance = 20.0f;
    perc.activeScheduleRole = "Villager";

    auto root = std::make_shared<BtSelector>(std::vector<std::shared_ptr<BtNode>>{
        std::make_shared<BtSequence>(std::vector<std::shared_ptr<BtNode>>{
            std::make_shared<BtCondition>([](World& w, Entity self, Blackboard&) {
                const auto* p = w.GetComponent<AiPerceptionComponent>(self);
                return p && !p->primaryTarget.IsNull();
            }),
            std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                bb.Set<std::string>("state", "Combat");
                return BtStatus::Success;
            })
        }),
        std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
            bb.Set<std::string>("state", "Patrol");
            return BtStatus::Success;
        })
    });
    ai.AttachBehaviorTree(guard, root);

    ai.Update(world, 0.016f, 0.25f);
    CHECK(perc.currentScheduleActivity == "Work");
    CHECK(perc.primaryTarget == player);
    CHECK(ai.GetBlackboard(guard).Get<std::string>("state") == "Combat");

    // 超过牵引距离 Leash 后应脱战清空仇恨
    world.GetComponent<TransformComponent>(guard)->position = Vec3(0.0f, 0.0f, 35.0f);
    ai.Update(world, 0.016f, 0.25f);
    CHECK(perc.outOfLeash);
    CHECK(perc.primaryTarget.IsNull());
    CHECK(ai.GetBlackboard(guard).Get<std::string>("state") == "Patrol");
}

TEST_CASE("WorldStreamer - 分区流式加载/卸载预算与大世界浮点原点偏移") {
    World world;
    WorldStreamer streamer;
    streamer.Configure(32.0f, 1, 2, 4); // 3x3 = 9 格，每帧最多加载 4 格
    int loadedCount = 0;
    int unloadedCount = 0;
    streamer.SetCellCallbacks(
        [&](int cx, int cz, std::vector<Entity>& spawned) {
            ++loadedCount;
            Entity e = world.CreateEntity("CellMarker_" + std::to_string(cx) + "_" + std::to_string(cz));
            world.GetComponent<TransformComponent>(e)->position = Vec3(cx * 32.0f, 0.0f, cz * 32.0f);
            spawned.push_back(e);
        },
        [&](int, int) { ++unloadedCount; }
    );

    streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
    CHECK(streamer.GetLoadedCellCount() == 4);
    streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
    CHECK(streamer.GetLoadedCellCount() == 8);
    streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
    CHECK(streamer.GetLoadedCellCount() == 9);
    CHECK(loadedCount == 9);

    // 测试浮点原点偏移（Origin Shifting）
    Entity marker = world.FindEntityByName("CellMarker_0_0");
    REQUIRE(world.IsAlive(marker));
    const float prevX = world.GetComponent<TransformComponent>(marker)->position.x;
    streamer.ShiftWorldOrigin(world, Vec3(1000.0f, 0.0f, -500.0f));
    CHECK(world.GetComponent<TransformComponent>(marker)->position.x == doctest::Approx(prevX - 1000.0f));
    CHECK(streamer.GetWorldOriginOffset().x == doctest::Approx(1000.0));
    CHECK(streamer.GetWorldOriginOffset().z == doctest::Approx(-500.0));

    // 远距离移动触发卸载
    streamer.Update(world, Vec3(500.0f, 0.0f, 500.0f));
    CHECK(unloadedCount == 9);
}
