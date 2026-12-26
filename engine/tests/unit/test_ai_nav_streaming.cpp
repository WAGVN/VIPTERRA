/**
 * @file test_ai_nav_streaming.cpp
 * @brief 导航寻路（体素 3D A* & 2.5D 地形 NavGrid）、模块化 AI（Blackboard/BehaviorTree/感知仇恨日程）与开放世界流式加载/原点偏移测试
 */

#include <doctest/doctest.h>

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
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

    // 回归校验（W-14）：多实体共享同一棵行为树（Sequence Running 游标与 Cooldown 互不干扰）
    {
        Entity gA = world.CreateEntity("SharedGuardA");
        Entity gB = world.CreateEntity("SharedGuardB");
        auto sharedTree = std::make_shared<BtSelector>(std::vector<std::shared_ptr<BtNode>>{
            std::make_shared<BtCooldown>(1.0f, std::make_shared<BtSequence>(std::vector<std::shared_ptr<BtNode>>{
                std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                    const int step = bb.Get<int>("step", 0);
                    bb.Set<int>("step", step + 1);
                    return (step == 0) ? BtStatus::Running : BtStatus::Success;
                }),
                std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                    bb.Set<int>("completed", bb.Get<int>("completed", 0) + 1);
                    return BtStatus::Success;
                })
            })),
            std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                bb.Set<int>("fallbackHits", bb.Get<int>("fallbackHits", 0) + 1);
                return BtStatus::Success;
            })
        });
        ai.AttachBehaviorTree(gA, sharedTree);
        ai.AttachBehaviorTree(gB, sharedTree);

        // 第 1 帧：gA 返回 Running 并停留在子节点 0；gB 首次运行也必须从子节点 0 开始（而非被 gA 跳过或推进）
        ai.Update(world, 0.1f, 0.25f);
        CHECK(ai.GetBlackboard(gA).Get<int>("step") == 1);
        CHECK(ai.GetBlackboard(gA).Get<int>("completed") == 0);
        CHECK(ai.GetBlackboard(gB).Get<int>("step") == 1);
        CHECK(ai.GetBlackboard(gB).Get<int>("completed") == 0);

        // 第 2 帧：两者各自独立完成 Sequence 并各自进入 1.0s Cooldown
        ai.Update(world, 0.1f, 0.25f);
        CHECK(ai.GetBlackboard(gA).Get<int>("completed") == 1);
        CHECK(ai.GetBlackboard(gB).Get<int>("completed") == 1);

        // 第 3 帧（间隔仅 0.2s < 1.0s）：双方都应受各自冷却限制走 fallback
        ai.Update(world, 0.2f, 0.25f);
        CHECK(ai.GetBlackboard(gA).Get<int>("fallbackHits") == 1);
        CHECK(ai.GetBlackboard(gB).Get<int>("fallbackHits") == 1);
    }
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

    // 回归校验（W-19/W-22/W-25）：Circle 流式、异步/预算体素寻路、全子系统 Origin Shift
    {
        WorldStreamer circleStreamer;
        circleStreamer.Configure(32.0f, 2, 3, 64);
        circleStreamer.SetStreamShape(StreamShape::Circle);
        int circleLoads = 0;
        circleStreamer.SetCellCallbacks([&](int, int, std::vector<Entity>&) { ++circleLoads; }, nullptr);
        circleStreamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        // 半径 2 圆内整点共 13 格（5x5=25 剔除角部 12 格）
        CHECK(circleLoads == 13);

        VoxelWorld vw;
        vw.GetOrCreateChunk(0, 0);
        for (int z = 0; z < 8; ++z) {
            for (int x = 0; x < 8; ++x) vw.SetBlock(x, 1, z, 3);
        }
        NavigationSystem navSys;
        Entity agent = world.CreateEntity("AsyncNavAgent");
        auto& navComp = world.AddComponent<NavAgentComponent>(agent);
        navSys.RequestVoxelPath(world, agent, &vw, IVec3(1, 2, 1), IVec3(6, 2, 6));
        CHECK(navComp.pathPending);
        navSys.Update(world, nullptr, 0.016f, 2048);
        CHECK(!navComp.pathPending);
        CHECK(navComp.hasPath);
        REQUIRE(!navComp.waypoints.empty());

        const float prevWpX = navComp.waypoints.front().x;
        AiSystem aiShift;
        Entity aiEnt = world.CreateEntity("ShiftAi");
        auto& aiPerc = world.AddComponent<AiPerceptionComponent>(aiEnt);
        aiPerc.homePosition = Vec3(200.0f, 0.0f, 0.0f);
        aiPerc.hasHome = true;

        Entity camEnt = world.CreateEntity("ShiftCam");
        auto& camRig = world.AddComponent<CameraRigComponent>(camEnt);
        camRig.smoothedPivot = Vec3(250.0f, 1.5f, 0.0f);
        camRig.hasSmoothedPivot = true;

        BallisticsSystem balShift;
        ProjectileDesc pd;
        pd.origin = Vec3(300.0f, 2.0f, 0.0f);
        balShift.SpawnProjectile(pd);

        WorldShiftTargets shiftTargets;
        shiftTargets.ai = &aiShift;
        shiftTargets.navigation = &navSys;
        shiftTargets.ballistics = &balShift;
        circleStreamer.ShiftWorldOrigin(world, Vec3(100.0f, 0.0f, 0.0f), nullptr, &shiftTargets);

        CHECK(aiPerc.homePosition.x == doctest::Approx(100.0f));
        CHECK(camRig.smoothedPivot.x == doctest::Approx(150.0f));
        CHECK(navComp.waypoints.front().x == doctest::Approx(prevWpX - 100.0f));
    }
}
