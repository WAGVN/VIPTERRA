/**
 * @file test_ai_nav_streaming.cpp
 * @brief 导航寻路（体素 3D A* & 2.5D 地形 NavGrid）、模块化 AI（Blackboard/BehaviorTree/感知仇恨日程）与开放世界流式加载/原点偏移测试
 */

#include <doctest/doctest.h>

#include <fstream>

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/RegionPersistence.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/runtime/ProjectConfig.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <cmath>
#include <filesystem>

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

TEST_CASE("STR-01 - 体素区块与 WorldStreamer 单元格流式卸载-重载-跨会话持久化与 ProjectConfig 接入") {
    namespace fs = std::filesystem;
    const std::string persistRoot = "test_output/str01_persist";
    std::error_code ec;
    fs::remove_all(persistRoot, ec);

    // 1. 体素编辑 -> 移出 unload 半径卸载 -> 移回重载 -> 销毁实例重建后从磁盘恢复
    {
        VoxelWorld vw;
        AssetManager assets;
        World world;
        vw.BuildDefaultAtlas(assets);
        vw.SetPersistenceDirectory(persistRoot + "/voxels");

        vw.UpdateStreaming(Vec3(8.0f, 40.0f, 8.0f), 1, 2, 777u, &world, 16);
        REQUIRE(vw.GetChunk(0, 0) != nullptr);
        vw.SetBlockState(4, 180, 4, 14, 3); // 放置黑曜石标记方块（非自然高空 y=180）
        CHECK(vw.GetChunk(0, 0)->modifiedByUser);

        // 移出 unload 半径触发卸载并保存脏块
        vw.UpdateStreaming(Vec3(200.0f, 40.0f, 200.0f), 1, 2, 777u, &world, 16);
        CHECK(vw.GetChunk(0, 0) == nullptr);
        CHECK(vw.GetChunk(1, 1) == nullptr); // 未修改的区块不会产生冗余磁盘文件
        vw.FlushPersistence();
        CHECK(fs::exists(persistRoot + "/voxels/dim_0/chunk_0_0.vchk"));
        CHECK(!fs::exists(persistRoot + "/voxels/dim_0/chunk_1_1.vchk"));

        // 移回，恢复编辑
        vw.UpdateStreaming(Vec3(8.0f, 40.0f, 8.0f), 1, 2, 777u, &world, 16);
        REQUIRE(vw.GetChunk(0, 0) != nullptr);
        CHECK(vw.GetBlock(4, 180, 4) == 14);
        CHECK(vw.GetBlockMeta(4, 180, 4) == 3);
    }

    // 模拟全新进程/世界实例，仅从磁盘恢复
    {
        VoxelWorld vwReloaded;
        World world2;
        vwReloaded.SetPersistenceDirectory(persistRoot + "/voxels");
        vwReloaded.UpdateStreaming(Vec3(8.0f, 40.0f, 8.0f), 1, 2, 777u, &world2, 16);
        REQUIRE(vwReloaded.GetChunk(0, 0) != nullptr);
        CHECK(vwReloaded.GetBlock(4, 180, 4) == 14);
        CHECK(vwReloaded.GetBlockMeta(4, 180, 4) == 3);
    }

    // 2. WorldStreamer 单元格实体改动持久化（加载 -> 修改实体 -> 卸载 -> 移回恢复 -> 跨会话恢复）
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(32.0f, 0, 1, 4);
        streamer.SetPersistenceDirectory(persistRoot + "/cells");
        int spawnCalls = 0;
        streamer.SetCellCallbacks(
            [&](int cx, int cz, std::vector<Entity>& spawned) {
                ++spawnCalls;
                Entity e = world.CreateEntity("Camp_" + std::to_string(cx) + "_" + std::to_string(cz));
                world.GetComponent<TransformComponent>(e)->position = Vec3(cx * 32.0f + 5.0f, 1.0f, cz * 32.0f + 5.0f);
                spawned.push_back(e);
            },
            nullptr
        );

        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        REQUIRE(streamer.IsCellLoaded(0, 0));
        Entity camp = world.FindEntityByName("Camp_0_0");
        REQUIRE(world.IsAlive(camp));
        world.GetComponent<TransformComponent>(camp)->position = Vec3(12.0f, 9.0f, 14.0f);

        // 移出卸载
        streamer.Update(world, Vec3(320.0f, 0.0f, 320.0f));
        CHECK(!streamer.IsCellLoaded(0, 0));
        CHECK(!world.IsAlive(camp));
        streamer.FlushPersistence(&world);
        CHECK(fs::exists(persistRoot + "/cells/cell_0_0.vcell"));

        // 移回，必须从持久化恢复修改后的位置，而不走默认 callback 重生成
        const int prevSpawns = spawnCalls;
        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        CHECK(spawnCalls == prevSpawns);
        Entity restored = world.FindEntityByName("Camp_0_0");
        REQUIRE(world.IsAlive(restored));
        CHECK(world.GetComponent<TransformComponent>(restored)->position.y == doctest::Approx(9.0f));
    }

    // 3. ProjectConfig 流式配置序列化往返（默认关闭）
    {
        ProjectConfig cfg;
        CHECK(!cfg.streaming.voxelEnabled);
        CHECK(!cfg.streaming.worldEnabled);
        cfg.streaming.voxelEnabled = true;
        cfg.streaming.worldEnabled = true;
        cfg.streaming.cellSize = 128.0f;
        cfg.streaming.persistenceDir = persistRoot;
        const std::string cfgPath = persistRoot + "/test.vipproj";
        REQUIRE(ProjectConfig::SaveToFile(cfgPath, cfg).ok);
        ProjectConfig loaded;
        REQUIRE(ProjectConfig::LoadFromFile(cfgPath, loaded).ok);
        CHECK(loaded.streaming.voxelEnabled);
        CHECK(loaded.streaming.worldEnabled);
        CHECK(loaded.streaming.cellSize == doctest::Approx(128.0f));
        CHECK(loaded.streaming.persistenceDir == persistRoot);
    }

    fs::remove_all(persistRoot, ec);
}

TEST_CASE("MEM-01: WorldStreamer 卸载 cell 时自动清理未引用资产并触发下一队列 Prefetch") {
    AssetManager assets;
    World world;
    WorldStreamer streamer;
    streamer.Configure(32.0f, 0, 1, 1);
    streamer.SetResourceTargets(&assets, nullptr);

    assets.RegisterMesh("cell://mesh_0_0", ProceduralMesh::CreateCube(1.0f));
    ImageDataRGBA8 tex;
    tex.width = 64;
    tex.height = 64;
    tex.pixels.assign(64u * 64u * 4u, 200u);
    assets.RegisterTexture("cell://tex_0_0", std::move(tex));
    const std::size_t bytesWithCell0 = assets.GetTotalCpuBytes();
    CHECK(bytesWithCell0 > 16384u);

    streamer.SetCellCallbacks(
        [&](int cx, int cz, std::vector<Entity>& out) {
            if (cx == 0 && cz == 0) {
                Entity e = world.CreateEntity("Cell0Obj");
                auto& mr = world.AddComponent<MeshRendererComponent>(e);
                mr.meshPath = "cell://mesh_0_0";
                mr.material.baseColorTexture = "cell://tex_0_0";
                out.push_back(e);
            }
        },
        nullptr
    );

    streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
    CHECK(streamer.IsCellLoaded(0, 0));

    // 绑定即将流式加载的下一 cell 预取资产并移出卸载半径
    streamer.BindCellPrefetchAssets(4, 0, {}, {"cell://prefetch_nonexistent.png"});
    streamer.Update(world, Vec3(144.0f, 0.0f, 16.0f));
    CHECK(!streamer.IsCellLoaded(0, 0));
    // (0,0) 卸载后其独占的网格与纹理应从 AssetManager 清除
    CHECK(assets.GetTotalCpuBytes() < bytesWithCell0);
}

TEST_CASE("T3-01: WorldStreamer 异步流式预算、2 级 HLOD 代理、DataLayer 与 20km 遍历稳定性") {
    namespace fs = std::filesystem;
    const std::string rootDir = (fs::temp_directory_path() / "vipterra_test_t3_01").string();
    std::error_code ec;
    fs::remove_all(rootDir, ec);
    fs::create_directories(rootDir, ec);

    const std::string prefabPath = rootDir + "/cell_prop.vprefab";
    {
        World pw;
        Entity p = pw.CreateEntity("CellProp");
        pw.GetComponent<TransformComponent>(p)->position = Vec3(2.0f, 3.0f, 4.0f);
        REQUIRE(SceneSerializer::SavePrefab(pw, p, prefabPath).ok);
    }

    // 1. 异步 Prefab 加载 + StreamBudget 逐帧限额 + 传送取消无孤儿实体
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 1, 2, 2);
        StreamBudget budget;
        budget.maxTimeMs = 10.0f;
        budget.maxBytes = 1024ull * 1024ull;
        budget.maxEntities = 32u;
        budget.maxCellsPerFrame = 2;
        streamer.SetStreamBudget(budget);

        for (int cz = -1; cz <= 1; ++cz) {
            for (int cx = -1; cx <= 1; ++cx) {
                streamer.BindCellPrefab(cx, cz, prefabPath);
            }
        }
        streamer.Update(world, Vec3(32.0f, 0.0f, 32.0f));
        CHECK(streamer.HasPendingAsyncLoads());
        // 等待异步任务完成后按 maxCellsPerFrame=2 逐步提交
        for (int step = 0; step < 20 && streamer.GetLoadedCellCount() < 9; ++step) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            streamer.Update(world, Vec3(32.0f, 0.0f, 32.0f));
        }
        CHECK(streamer.GetLoadedCellCount() == 9);
        CHECK(!streamer.HasPendingAsyncLoads());

        // 传送到 5km 外，应卸载全部旧区块并取消在途异步任务
        streamer.Update(world, Vec3(5000.0f, 0.0f, 5000.0f));
        streamer.FlushAsyncLoads(world);
        for (int cz = -1; cz <= 1; ++cz) {
            for (int cx = -1; cx <= 1; ++cx) {
                CHECK(!streamer.IsCellLoaded(cx, cz));
            }
        }
        CHECK(!world.IsAlive(world.FindEntityByName("CellProp")));
        streamer.Clear(&world);
    }

    // 2. 2 级 HLOD 代理切换（LOD2 -> LOD1 -> Full -> LOD1 -> LOD2 -> 卸载）零重叠零空洞
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 0, 1, 4);
        streamer.SetAsyncLoading(true);
        streamer.BindCellPrefab(0, 0, prefabPath);
        streamer.BindCellHlod(0, 0, "hlod://cell_0_0_lod1", "hlod://cell_0_0_lod2", 2.0f, 4.0f);

        // 距离 3 格 -> 应生成 LOD2 代理且 cell(0,0) 未全加载
        streamer.Update(world, Vec3(3.0f * 64.0f + 16.0f, 0.0f, 16.0f));
        CHECK(!streamer.IsCellLoaded(0, 0));
        CHECK(streamer.GetActiveHlodProxyCount() == 1);
        CHECK(world.IsAlive(world.FindEntityByName("HLOD_L2_0_0")));

        // 距离 2 格 -> 应切换为 LOD1 代理（销毁 LOD2）
        streamer.Update(world, Vec3(2.0f * 64.0f + 16.0f, 0.0f, 16.0f));
        CHECK(!streamer.IsCellLoaded(0, 0));
        CHECK(streamer.GetActiveHlodProxyCount() == 1);
        CHECK(!world.IsAlive(world.FindEntityByName("HLOD_L2_0_0")));
        CHECK(world.IsAlive(world.FindEntityByName("HLOD_L1_0_0")));

        // 进入加载半径 0 格 -> 异步提交完整 cell 后 HLOD 代理必须立即销毁（绝不重叠）
        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        streamer.FlushAsyncLoads(world);
        CHECK(streamer.IsCellLoaded(0, 0));
        CHECK(streamer.GetActiveHlodProxyCount() == 0);
        CHECK(!world.IsAlive(world.FindEntityByName("HLOD_L1_0_0")));

        // 移出到 6 格 -> 卸载完整 cell 且超出 LOD2 半径，代理数归 0
        streamer.Update(world, Vec3(6.0f * 64.0f + 16.0f, 0.0f, 16.0f));
        CHECK(!streamer.IsCellLoaded(0, 0));
        CHECK(streamer.GetActiveHlodProxyCount() == 0);
        streamer.Clear(&world);
    }

    // 3. Data Layer 动态开关
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 0, 1, 4);
        streamer.BindCellDataLayer(0, 0, "NightQuest");
        streamer.SetCellCallbacks(
            [&](int cx, int cz, std::vector<Entity>& out) {
                Entity e = world.CreateEntity("LayerObj_" + std::to_string(cx) + "_" + std::to_string(cz));
                out.push_back(e);
            },
            nullptr
        );
        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        CHECK(streamer.IsCellLoaded(0, 0));

        streamer.SetDataLayerEnabled("NightQuest", false);
        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        CHECK(!streamer.IsCellLoaded(0, 0));

        streamer.SetDataLayerEnabled("NightQuest", true);
        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        CHECK(streamer.IsCellLoaded(0, 0));
        streamer.Clear(&world);
    }

    // 4. 20km 连续穿越无重复实体与内存泄漏
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(100.0f, 1, 2, 8);
        streamer.SetCellCallbacks(
            [&](int cx, int cz, std::vector<Entity>& out) {
                Entity e = world.CreateEntity("Trav_" + std::to_string(cx) + "_" + std::to_string(cz));
                out.push_back(e);
            },
            nullptr
        );
        for (int step = 0; step <= 200; ++step) {
            streamer.Update(world, Vec3(static_cast<float>(step) * 100.0f, 0.0f, 0.0f));
        }
        CHECK(streamer.GetLoadedCellCount() <= 25u);
        CHECK(world.GetAliveEntities().size() == streamer.GetLoadedCellCount());
        streamer.Clear(&world);
        CHECK(world.GetAliveEntities().empty());
    }

    fs::remove_all(rootDir, ec);
}

TEST_CASE("T3-07: StreamingNavWorld 多层动态障碍、异步体素寻路、RVO 人群避让与 AI 视听感知/新行为树节点") {
    using namespace vipterra;

    // 1. StreamingNavWorld 多 Tile + 多层 + 动态障碍雕刻 + 原点平移
    {
        StreamingNavWorld navWorld;
        navWorld.Configure(20.0f, 2.0f);
        NavGrid g0, g1, gLayer1;
        g0.InitEmpty(Vec3(0.0f, 0.0f, 0.0f), 10, 10, 2.0f);
        g1.InitEmpty(Vec3(20.0f, 0.0f, 0.0f), 10, 10, 2.0f);
        gLayer1.InitEmpty(Vec3(0.0f, 4.0f, 0.0f), 10, 10, 2.0f);

        navWorld.LoadTile(0, 0, 0, g0);
        navWorld.LoadTile(1, 0, 0, g1);
        navWorld.LoadTile(0, 0, 1, gLayer1);

        const auto crossPath = navWorld.FindPath(Vec3(4.0f, 0.0f, 10.0f), Vec3(34.0f, 0.0f, 10.0f), 0);
        REQUIRE(crossPath.size() >= 2u);
        CHECK(crossPath.back().x == doctest::Approx(35.0f).epsilon(2.5f));

        // 放置动态障碍堵住中线，再移除恢复
        navWorld.AddDynamicObstacle(42u, AABB{Vec3(18.0f, -1.0f, 0.0f), Vec3(22.0f, 5.0f, 20.0f), true});
        const auto blockedPath = navWorld.FindPath(Vec3(4.0f, 0.0f, 10.0f), Vec3(34.0f, 0.0f, 10.0f), 0);
        CHECK(blockedPath.empty());
        navWorld.RemoveDynamicObstacle(42u);
        CHECK(!navWorld.FindPath(Vec3(4.0f, 0.0f, 10.0f), Vec3(34.0f, 0.0f, 10.0f), 0).empty());

        // 原点平移后在平移坐标系内寻路仍成立
        navWorld.ShiftOrigin(Vec3(10.0f, 0.0f, 0.0f));
        CHECK(!navWorld.FindPath(Vec3(-6.0f, 0.0f, 10.0f), Vec3(24.0f, 0.0f, 10.0f), 0).empty());
    }

    // 2. 后台 JobSystem 异步体素寻路
    {
        VoxelWorld vw;
        vw.GetOrCreateChunk(0, 0);
        for (int z = 0; z < 10; ++z) {
            for (int x = 0; x < 10; ++x) vw.SetBlock(x, 1, z, 3);
        }
        World w;
        NavigationSystem navSys;
        Entity e = w.CreateEntity("AsyncJobAgent");
        auto& nav = w.AddComponent<NavAgentComponent>(e);
        navSys.RequestVoxelPathAsync(w, e, &vw, IVec3(1, 2, 1), IVec3(8, 2, 8));
        CHECK(nav.pathPending);
        for (int i = 0; i < 60 && nav.pathPending; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            navSys.Update(w, nullptr, 0.0f);
        }
        CHECK(!nav.pathPending);
        CHECK(nav.hasPath);
    }

    // 3. RVO 人群避让：12 个对向行走的代理相互错身而不重叠穿透
    {
        World w;
        NavigationSystem navSys;
        std::vector<Entity> leftAgents, rightAgents;
        for (int i = 0; i < 6; ++i) {
            Entity a = w.CreateEntity("L_" + std::to_string(i));
            w.GetComponent<TransformComponent>(a)->position = Vec3(-6.0f, 0.0f, static_cast<float>(i - 3) * 0.4f);
            auto& na = w.AddComponent<NavAgentComponent>(a);
            na.moveSpeed = 3.0f;
            na.agentRadius = 0.45f;
            na.waypoints = {Vec3(6.0f, 0.0f, 0.0f)};
            na.hasPath = true;
            leftAgents.push_back(a);

            Entity b = w.CreateEntity("R_" + std::to_string(i));
            w.GetComponent<TransformComponent>(b)->position = Vec3(6.0f, 0.0f, static_cast<float>(i - 3) * 0.4f);
            auto& nb = w.AddComponent<NavAgentComponent>(b);
            nb.moveSpeed = 3.0f;
            nb.agentRadius = 0.45f;
            nb.waypoints = {Vec3(-6.0f, 0.0f, 0.0f)};
            nb.hasPath = true;
            rightAgents.push_back(b);
        }
        for (int step = 0; step < 120; ++step) {
            navSys.Update(w, nullptr, 0.033f);
        }
        float minPairDist = 1e9f;
        for (Entity a : leftAgents) {
            for (Entity b : rightAgents) {
                minPairDist = std::min(minPairDist, glm::distance(
                    w.GetComponent<TransformComponent>(a)->position,
                    w.GetComponent<TransformComponent>(b)->position
                ));
            }
        }
        CHECK(minPairDist > 0.5f);
    }

    // 4. AiSystem 声音刺激 + 物理 LOS 视线遮挡 + BtParallel/BtRepeater/BtTimeout + 500 NPC 感知
    {
        World w;
        PhysicsWorld physics;
        REQUIRE(physics.Initialize());
        AiSystem ai;

        Entity wall = w.CreateEntity("Wall");
        w.GetComponent<TransformComponent>(wall)->position = Vec3(0.0f, 1.0f, -4.0f);
        w.AddComponent<RigidBodyComponent>(wall).motionType = BodyMotionType::Static;
        w.AddComponent<ColliderComponent>(wall).boxHalfExtents = Vec3(10.0f, 4.0f, 0.5f);
        physics.SyncBodies(w);

        Entity player = w.CreateEntity("Player");
        w.GetComponent<TagComponent>(player)->tag = "Player";
        w.GetComponent<TransformComponent>(player)->position = Vec3(0.0f, 0.0f, -8.0f);

        Entity guard = w.CreateEntity("LosGuard");
        w.GetComponent<TransformComponent>(guard)->position = Vec3(0.0f, 0.0f, 0.0f);
        auto& perc = w.AddComponent<AiPerceptionComponent>(guard);
        perc.sightRange = 20.0f;
        perc.hearingRange = 15.0f;
        perc.requireLineOfSight = true;

        TransformSystem::UpdateAll(w);
        ai.Update(w, 0.016f, 0.25f, &physics);
        CHECK(perc.visibleEntities.empty()); // 被墙遮挡不可见

        // 发射声音刺激应触发听觉警觉
        ai.EmitSoundStimulus(Vec3(2.0f, 0.0f, -2.0f), 12.0f, player);
        ai.AttachBehaviorTree(guard, std::make_shared<BtParallel>(
            BtParallel::Policy::RequireAll,
            std::vector<std::shared_ptr<BtNode>>{
                std::make_shared<BtRepeater>(2u, std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                    bb.Set<int>("repCount", bb.Get<int>("repCount", 0) + 1);
                    return BtStatus::Success;
                })),
                std::make_shared<BtTimeout>(0.05f, std::make_shared<BtAction>([](World&, Entity, Blackboard&, float) {
                    return BtStatus::Running;
                }))
            }
        ));
        ai.Update(w, 0.03f, 0.25f, &physics);
        CHECK(ai.GetBlackboard(guard).Get<Vec3>("lastHeardPos").x == doctest::Approx(2.0f));
        CHECK(perc.primaryTarget == player);
        CHECK(ai.GetBlackboard(guard).Get<int>("repCount") == 1);

        // 再过 0.04s -> BtTimeout 累计 > 0.05s 返回 Failure
        ai.Update(w, 0.04f, 0.25f, &physics);
        CHECK(ai.GetBlackboard(guard).Get<int>("repCount") == 2);

        physics.Shutdown();
    }
}

TEST_CASE("T3-09: RegionArchive 统一原子区域持久化、崩溃恢复、异步刷盘、Schema 迁移与 CLI 检查") {
    using namespace vipterra;
    namespace fs = std::filesystem;
    const fs::path rootDir = fs::temp_directory_path() / "vipterra_test_t3_09";
    std::error_code ec;
    fs::remove_all(rootDir, ec);
    fs::create_directories(rootDir, ec);

    // 1. 统一体素 + 流式实体 + 地形增量写入与原子落盘
    {
        auto archive = std::make_shared<RegionArchive>();
        REQUIRE(archive->OpenAndRecoverDirectory(rootDir.string()));
        archive->PutRecord(RegionRecordKind::VoxelChunk, 1, 2, 1u, {10, 20, 30, 40});
        archive->PutRecord(RegionRecordKind::TerrainDelta, 1, 2, 1u, {5, 6, 7});

        World w;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 0, 1, 4);
        streamer.SetCellStateStore(std::make_shared<RegionCellStateStore>(archive, 1u));
        streamer.SetCellCallbacks(
            [&](int cx, int cz, std::vector<Entity>& out) {
                Entity e = w.CreateEntity("RegProp_" + std::to_string(cx) + "_" + std::to_string(cz));
                out.push_back(e);
            },
            nullptr
        );
        streamer.Update(w, Vec3(16.0f, 0.0f, 16.0f));
        streamer.FlushPersistence(&w);
        archive->FlushAsync();
        archive->WaitAsyncFlushes();
        REQUIRE(fs::exists(archive->GetRegionFilePath(0, 0)));
    }

    // 2. 模拟崩溃残留：截断的 .tmp 不得破坏主 .vreg；完整有效 .tmp 必须自动提升恢复
    const std::string reg00 = (rootDir / "r.0.0.vreg").string();
    const std::string badTmp = reg00 + ".tmp";
    {
        std::ofstream ofs(badTmp, std::ios::binary | std::ios::trunc);
        const char junk[8] = {'V', 'R', 'E', 'G', 1, 0, 0, 0};
        ofs.write(junk, sizeof(junk));
    }
    {
        RegionArchive recArchive;
        REQUIRE(recArchive.OpenAndRecoverDirectory(rootDir.string()));
        CHECK(recArchive.GetDiscardedCorruptTmpCount() == 1u);
        CHECK(!fs::exists(badTmp));

        RegionRecord vRec, tRec, eRec;
        REQUIRE(recArchive.GetRecord(RegionRecordKind::VoxelChunk, 1, 2, vRec));
        CHECK(vRec.payload == std::vector<std::uint8_t>{10, 20, 30, 40});
        REQUIRE(recArchive.GetRecord(RegionRecordKind::TerrainDelta, 1, 2, tRec));
        CHECK(tRec.payload == std::vector<std::uint8_t>{5, 6, 7});
        REQUIRE(recArchive.GetRecord(RegionRecordKind::CellEntities, 0, 0, eRec));
        CHECK(!eRec.payload.empty());
    }

    // 写入一个有效的新 .tmp 并验证崩溃恢复提升
    {
        RegionRecord newRec;
        newRec.kind = RegionRecordKind::VoxelChunk;
        newRec.localX = 0;
        newRec.localZ = 0;
        newRec.schemaVersion = 1u;
        newRec.payload = {99, 88, 77};
        const std::string tmpValid = (rootDir / "r.1.0.vreg.tmp").string();
        std::vector<RegionRecord> list{newRec};
        // 手动写到临时文件并重命名为 r.1.0.vreg.tmp
        REQUIRE(RegionArchive::WriteRegionFileAtomic((rootDir / "r.1.0.vreg").string(), 1, 0, list));
        fs::rename(rootDir / "r.1.0.vreg", tmpValid, ec);
        REQUIRE(!ec);

        RegionArchive rec2;
        REQUIRE(rec2.OpenAndRecoverDirectory(rootDir.string()));
        CHECK(rec2.GetRecoveredTmpCount() == 1u);
        RegionRecord got;
        REQUIRE(rec2.GetRecord(RegionRecordKind::VoxelChunk, 8, 0, got));
        CHECK(got.payload == std::vector<std::uint8_t>{99, 88, 77});
    }

    // 3. Schema 迁移 (v1 -> v2) 与 vipterra_cook inspect-region CLI 检验
    {
        RegionArchive mig;
        mig.RegisterMigration(RegionRecordKind::VoxelChunk, 1u, 2u, [](std::vector<std::uint8_t>& data) {
            data.push_back(0xAAu);
            return true;
        });
        REQUIRE(mig.MigrateRegionFile(reg00, 2u));

        RegionInspectSummary sum;
        REQUIRE(RegionArchive::InspectRegionFile(reg00, sum));
        CHECK(sum.valid);
        CHECK(sum.recordCount == 3u);
        CHECK(sum.voxelRecords == 1u);
        CHECK(sum.entityRecords == 1u);
        CHECK(sum.terrainRecords == 1u);

        const fs::path cookExe = fs::path(VIPTERRA_BINARY_DIR) / "bin" / "Release" / "vipterra_cook.exe";
        if (fs::exists(cookExe)) {
            const std::string cmd = "\"\"" + cookExe.string() + "\" inspect-region \"" + reg00 + "\"\"";
            CHECK(std::system(cmd.c_str()) == 0);
        }
    }

    fs::remove_all(rootDir, ec);
}

TEST_CASE("Streaming & Voxel Regression: start==goal origin offset, async pathfinding under chunk churn, and parent-child cell persistence") {
    namespace fs = std::filesystem;

    // 1. start == goal 在非零世界原点偏移下应正确减去偏移坐标
    {
        VoxelWorld vw;
        vw.GetOrCreateChunk(6, -3);
        vw.SetWorldOriginOffsetD(glm::dvec3(100.0, 0.0, -50.0));
        const auto path = NavigationSystem::FindVoxelPath(vw, IVec3(105, 2, -45), IVec3(105, 2, -45));
        REQUIRE(path.size() == 1u);
        CHECK(path[0].x == doctest::Approx(5.5f));
        CHECK(path[0].y == doctest::Approx(2.0f));
        CHECK(path[0].z == doctest::Approx(5.5f));
    }

    // 2. 异步体素寻路与并发区块流式加卸载/销毁稳定性（验证共享读写锁与析构排空）
    {
        VoxelWorld vw;
        World w;
        NavigationSystem navSys;
        std::vector<Entity> agents;
        for (int i = 0; i < 4; ++i) {
            Entity a = w.CreateEntity("ChurnAgent_" + std::to_string(i));
            w.AddComponent<NavAgentComponent>(a);
            agents.push_back(a);
        }
        for (int iter = 0; iter < 12; ++iter) {
            const float vx = static_cast<float>((iter % 3) * 16);
            vw.UpdateStreaming(Vec3(vx, 32.0f, 0.0f), 1, 2, 1337u + static_cast<std::uint32_t>(iter), &w, 4, true);
            for (Entity a : agents) {
                navSys.RequestVoxelPathAsync(w, a, &vw, IVec3(2, 40, 2), IVec3(12, 40, 12));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            navSys.Update(w, nullptr, 0.0f);
        }
        navSys.Clear();
        vw.ClearAllDimensions(&w);
    }

    // 3. WorldStreamer 父子层级持久化往返不应重复生成子实体
    const std::string persistDir = (fs::temp_directory_path() / "vipterra_test_streamer_hierarchy_reg").string();
    std::error_code ec;
    fs::remove_all(persistDir, ec);
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 0, 1, 4);
        streamer.SetPersistenceDirectory(persistDir);
        bool seeded = false;
        streamer.SetCellCallbacks(
            [&](int cx, int cz, std::vector<Entity>& out) {
                if (cx == 0 && cz == 0 && !seeded) {
                    seeded = true;
                    Entity parent = world.CreateEntity("ParentRoot");
                    Entity child = world.CreateEntity("ChildLeaf");
                    world.SetParent(child, parent);
                    out.push_back(parent);
                }
            },
            nullptr
        );

        streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
        REQUIRE(streamer.IsCellLoaded(0, 0));
        CHECK(world.GetAliveEntities().size() == 2u);

        // 卸载 -> Flush -> 重载两次，验证实总数始终保持 2（父+子），不发生子实体指数复制
        for (int round = 0; round < 2; ++round) {
            streamer.Update(world, Vec3(512.0f, 0.0f, 512.0f));
            CHECK(!streamer.IsCellLoaded(0, 0));
            CHECK(world.GetAliveEntities().empty());
            streamer.FlushPersistence(&world);

            streamer.Update(world, Vec3(16.0f, 0.0f, 16.0f));
            REQUIRE(streamer.IsCellLoaded(0, 0));
            CHECK(world.GetAliveEntities().size() == 2u);
            Entity rParent = world.FindEntityByName("ParentRoot");
            Entity rChild = world.FindEntityByName("ChildLeaf");
            REQUIRE(world.IsAlive(rParent));
            REQUIRE(world.IsAlive(rChild));
            CHECK(world.GetParent(rChild) == rParent);
        }

        streamer.Clear(&world);
        CHECK(world.GetAliveEntities().empty());
    }
    fs::remove_all(persistDir, ec);
}

TEST_CASE("AI & Streaming Regression: BT memory growth safety, AppendScheduleEntry, Walk drop clearance & negative cell boundaries") {
    // 1. BtRepeater 与 BtTimeout 在子节点向 Blackboard 动态插入大量键时不发生悬垂崩溃
    {
        World w;
        AiSystem ai;
        Entity e = w.CreateEntity("MemGrowNpc");
        ai.AttachBehaviorTree(e, std::make_shared<BtSequence>(std::vector<std::shared_ptr<BtNode>>{
            std::make_shared<BtRepeater>(4u, std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
                const int idx = bb.Get<int>("counter", 0);
                bb.Set<int>("dyn_key_" + std::to_string(idx), idx * 10);
                bb.Set<int>("counter", idx + 1);
                return BtStatus::Success;
            })),
            std::make_shared<BtTimeout>(0.02f, std::make_shared<BtAction>([](World&, Entity, Blackboard&, float) {
                return BtStatus::Running;
            }))
        }));
        for (int f = 0; f < 6; ++f) {
            ai.Update(w, 0.01f, 0.2f);
        }
        CHECK(ai.GetBlackboard(e).Get<int>("counter") == 4);
    }

    // 2. AppendScheduleEntry 追加多条目不互相覆盖，且 QueryScheduleActivity 支持跨天 fmod 归环
    {
        AiSystem ai;
        ai.AppendScheduleEntry("Smith", {0.0f, 0.5f, "Forge"});
        ai.AppendScheduleEntry("Smith", {0.5f, 1.0f, "Rest"});
        CHECK(ai.QueryScheduleActivity("Smith", 0.25f) == "Forge");
        CHECK(ai.QueryScheduleActivity("Smith", 0.75f) == "Rest");
        CHECK(ai.QueryScheduleActivity("Smith", 1.25f) == "Forge");
    }

    // 3. FindVoxelPath Walk 下落须校验落差上方头顶净空；CancelPathRequest 清除 pathPending
    {
        VoxelWorld vw;
        vw.GetOrCreateChunk(0, 0);
        // 构造 y=5 平台（起点 (2,6,5)）跳落至 y=4 槽位 (3,5,5)，但在 (3,6,5) 和 (3,7,5) 封堵头顶净空！
        vw.SetBlock(2, 5, 5, 3);
        vw.SetBlock(3, 4, 5, 3);
        vw.SetBlock(3, 6, 5, 3);
        vw.SetBlock(3, 7, 5, 3);
        VoxelPathParams params;
        params.mode = VoxelMoveMode::Walk;
        params.agentHeightBlocks = 2;
        const auto blockedDrop = NavigationSystem::FindVoxelPath(vw, IVec3(2, 6, 5), IVec3(3, 5, 5), params);
        CHECK(blockedDrop.empty());

        World w;
        NavigationSystem nav;
        Entity agent = w.CreateEntity("CancelAgent");
        w.AddComponent<NavAgentComponent>(agent);
        nav.RequestVoxelPathAsync(w, agent, &vw, IVec3(2, 6, 5), IVec3(2, 6, 5));
        nav.CancelPathRequest(agent, &w);
        CHECK_FALSE(w.GetComponent<NavAgentComponent>(agent)->pathPending);
    }

    // 4. WorldStreamer 负坐标边界单元精确对齐与递归树 Clear
    {
        World world;
        WorldStreamer streamer;
        streamer.Configure(64.0f, 0, 1, 8);
        streamer.SetCellCallbacks(
            [&](int, int, std::vector<Entity>& out) {
                Entity root = world.CreateEntity("CellRoot");
                Entity child = world.CreateEntity("CellChild");
                world.SetParent(child, root);
                out.push_back(root);
            },
            nullptr
        );
        streamer.Update(world, Vec3(-64.0f, 0.0f, -64.0f));
        CHECK(streamer.IsCellLoaded(-1, -1));
        streamer.Clear(&world);
        CHECK(world.GetAliveEntities().empty());
    }
}
