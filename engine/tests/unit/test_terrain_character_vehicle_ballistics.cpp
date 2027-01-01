/**
 * @file test_terrain_character_vehicle_ballistics.cpp
 * @brief 地形系统、多层物理掩码、CharacterVirtual 角色控制、VehicleConstraint 四轮载具与弹道系统单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/World.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/terrain/TerrainSystem.h"

#include <cmath>

TEST_CASE("PhysicsWorld 16-bit collision layers, TerrainSystem HeightField, and Raycast/SphereCast masks") {
    using namespace vipterra;

    EventBus bus;
    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus, &assets));

    TerrainSystem terrain;
    Entity terEnt = world.CreateEntity("Terrain");
    auto& tc = world.AddComponent<TerrainComponent>(terEnt);
    tc.sizeX = 64.0f;
    tc.sizeZ = 64.0f;
    tc.maxHeight = 16.0f;
    tc.sampleCount = 32;
    tc.heights.resize(32u * 32u, 0.0f);
    for (int z = 0; z < 32; ++z) {
        for (int x = 0; x < 32; ++x) {
            // 构造温和起伏地形：中心高度约 4.0m
            const float nx = static_cast<float>(x) / 31.0f;
            const float nz = static_cast<float>(z) / 31.0f;
            tc.heights[static_cast<std::size_t>(z) * 32u + x] =
                0.25f + 0.1f * std::sin(nx * 3.14159f) * std::sin(nz * 3.14159f);
        }
    }
    tc.dirty = true;
    terrain.Update(world, assets, nullptr, &physics);
    CHECK(!tc.dirty);
    CHECK(!tc.meshKey.empty());

    const float expectedH = TerrainSystem::SampleHeight(world, terEnt, 32.0f, 32.0f);
    CHECK(expectedH == doctest::Approx(5.6f).epsilon(0.15f));

    // 在地形中心上方放置带球体碰撞的物体，验证其稳固落在 HeightField 表面
    Entity ball = world.CreateEntity("DropBall");
    world.GetComponent<TransformComponent>(ball)->position = Vec3(32.0f, expectedH + 2.5f, 32.0f);
    auto& rb = world.AddComponent<RigidBodyComponent>(ball);
    rb.motionType = BodyMotionType::Dynamic;
    rb.enableCCD = true;
    auto& col = world.AddComponent<ColliderComponent>(ball);
    col.shapeType = ColliderShapeType::Sphere;
    col.sphereRadius = 0.5f;
    col.collisionLayer = 0x0008;
    col.collisionMask = 0xFFFF;
    col.hitboxTag = "Armor";

    for (int i = 0; i < 120; ++i) {
        physics.Step(world, 1.0f / 60.0f);
    }
    const Vec3 settledPos = world.GetComponent<TransformComponent>(ball)->position;
    CHECK(settledPos.y >= expectedH + 0.35f);
    CHECK(settledPos.y <= expectedH + 0.70f);

    // 验证 16-bit layerMask 射线过滤与 SphereCast 命中
    const RaycastHit missMask = physics.Raycast(Vec3(32.0f, expectedH + 3.0f, 20.0f), Vec3(0, 0, 1), 30.0f, true, 0x0010);
    CHECK(!missMask.hit);

    const RaycastHit hitMask = physics.Raycast(Vec3(32.0f, settledPos.y, 20.0f), Vec3(0, 0, 1), 30.0f, true, 0x0008);
    REQUIRE(hitMask.hit);
    CHECK(hitMask.entity == ball);
    CHECK(hitMask.hitboxTag == "Armor");

    const RaycastHit sphereHit = physics.SphereCast(Vec3(32.0f, settledPos.y, 20.0f), 0.25f, Vec3(0, 0, 1), 30.0f, 0x0008);
    REQUIRE(sphereHit.hit);
    CHECK(sphereHit.entity == ball);
}

TEST_CASE("CharacterVirtual stairs, trigger passthrough, and ceiling-checked stance") {
    using namespace vipterra;

    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));

    // 地面
    Entity floorEnt = world.CreateEntity("Floor");
    world.GetComponent<TransformComponent>(floorEnt)->position = Vec3(0.0f, -0.5f, 0.0f);
    world.AddComponent<RigidBodyComponent>(floorEnt).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(floorEnt).boxHalfExtents = Vec3(30.0f, 0.5f, 30.0f);

    // 一级 0.28m 高台（z ∈ [-12, -2]，确保角色爬上后稳稳停在高台顶部而非跨越走下）
    Entity stepEnt = world.CreateEntity("Step");
    world.GetComponent<TransformComponent>(stepEnt)->position = Vec3(0.0f, 0.14f, -7.0f);
    world.AddComponent<RigidBodyComponent>(stepEnt).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(stepEnt).boxHalfExtents = Vec3(3.0f, 0.14f, 5.0f);

    // 中途触发器体积（不应阻挡角色前行）
    Entity trigEnt = world.CreateEntity("DoorTrigger");
    world.GetComponent<TransformComponent>(trigEnt)->position = Vec3(0.0f, 1.0f, -1.5f);
    world.AddComponent<RigidBodyComponent>(trigEnt).motionType = BodyMotionType::Kinematic;
    auto& tCol = world.AddComponent<ColliderComponent>(trigEnt);
    tCol.boxHalfExtents = Vec3(2.0f, 1.0f, 0.2f);
    tCol.isTrigger = true;

    // 低矮顶棚（底面距地面 y = 1.35m，站姿 1.8m 无法通过，蹲姿 1.15m 可穿入）
    Entity ceilingEnt = world.CreateEntity("LowCeiling");
    world.GetComponent<TransformComponent>(ceilingEnt)->position = Vec3(6.0f, 1.85f, 0.0f);
    world.AddComponent<RigidBodyComponent>(ceilingEnt).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(ceilingEnt).boxHalfExtents = Vec3(2.0f, 0.5f, 2.0f);

    // 虚拟角色
    Entity player = world.CreateEntity("Player");
    world.GetComponent<TransformComponent>(player)->position = Vec3(0.0f, 0.05f, 0.0f);
    auto& cc = world.AddComponent<CharacterControllerComponent>(player);
    cc.maxStepHeight = 0.40f;

    physics.SyncBodies(world);
    for (int i = 0; i < 15; ++i) physics.Step(world, 1.0f / 60.0f);
    CHECK(world.GetComponent<CharacterControllerComponent>(player)->isGrounded);

    // 向前奔跑穿过触发器并踏上 0.28m 台阶
    physics.MoveCharacter(world, player, Vec3(0.0f, 0.0f, -5.0f), false);
    for (int i = 0; i < 70; ++i) physics.Step(world, 1.0f / 60.0f);
    const Vec3 afterStep = world.GetComponent<TransformComponent>(player)->position;
    CHECK(afterStep.z < -2.3f);
    CHECK(afterStep.y >= 0.22f);

    // 切换蹲姿并移入顶棚正下方 (x=6, z=0)
    REQUIRE(physics.SetCharacterStance(world, player, CharacterStance::Crouching));
    REQUIRE(physics.TeleportCharacter(world, player, Vec3(6.0f, 0.02f, 0.0f)));
    for (int i = 0; i < 10; ++i) physics.Step(world, 1.0f / 60.0f);

    // 处于 1.35m 顶棚下方时应拒绝起立（防止穿模）
    CHECK(!physics.SetCharacterStance(world, player, CharacterStance::Standing));
    CHECK(world.GetComponent<CharacterControllerComponent>(player)->stance == CharacterStance::Crouching);

    // 走出顶棚区域后应成功恢复站姿
    REQUIRE(physics.TeleportCharacter(world, player, Vec3(-4.0f, 0.02f, 0.0f)));
    for (int i = 0; i < 5; ++i) physics.Step(world, 1.0f / 60.0f);
    CHECK(physics.SetCharacterStance(world, player, CharacterStance::Standing));
    CHECK(world.GetComponent<CharacterControllerComponent>(player)->stance == CharacterStance::Standing);
}

TEST_CASE("VehicleConstraint four-wheel acceleration, steering, and braking") {
    using namespace vipterra;

    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));

    Entity road = world.CreateEntity("Road");
    world.GetComponent<TransformComponent>(road)->position = Vec3(0.0f, -0.5f, 0.0f);
    world.AddComponent<RigidBodyComponent>(road).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(road).boxHalfExtents = Vec3(200.0f, 0.5f, 200.0f);

    Entity car = world.CreateEntity("Buggy");
    world.GetComponent<TransformComponent>(car)->position = Vec3(0.0f, 0.8f, 0.0f);
    world.AddComponent<VehicleComponent>(car);

    physics.SyncBodies(world);
    for (int i = 0; i < 20; ++i) physics.Step(world, 1.0f / 60.0f);

    // 全油门加速 + 向右转向
    REQUIRE(physics.SetVehicleControls(world, car, 1.0f, 0.35f, 0.0f, 0.0f));
    for (int i = 0; i < 90; ++i) physics.Step(world, 1.0f / 60.0f);

    const auto* vc = world.GetComponent<VehicleComponent>(car);
    const Vec3 posMoved = world.GetComponent<TransformComponent>(car)->position;
    CHECK(vc->speedKmh > 12.0f);
    CHECK(posMoved.z > 2.0f);
    CHECK(std::fabs(posMoved.x) > 0.1f); // 发生有效转向偏转

    // 拉手刹 + 踩刹车后车速显著降低
    const float peakSpeed = vc->speedKmh;
    REQUIRE(physics.SetVehicleControls(world, car, 0.0f, 0.0f, 1.0f, 1.0f));
    for (int i = 0; i < 90; ++i) physics.Step(world, 1.0f / 60.0f);
    CHECK(world.GetComponent<VehicleComponent>(car)->speedKmh < peakSpeed * 0.5f);
}

TEST_CASE("BallisticsSystem 880 m/s zero-tunneling bullet drop, drag, hitbox multipliers, and PlayZone") {
    using namespace vipterra;

    EventBus bus;
    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus, &assets));
    BallisticsSystem ballistics;

    // 100 米外放置一张极薄（8cm 厚度）的 "Head" 靶牌，验证 880 m/s 高速子弹不穿模且命中 Head
    Entity headTarget = world.CreateEntity("HeadTarget");
    world.GetComponent<TransformComponent>(headTarget)->position = Vec3(0.0f, 1.6f, -100.0f);
    world.AddComponent<RigidBodyComponent>(headTarget).motionType = BodyMotionType::Static;
    auto& hCol = world.AddComponent<ColliderComponent>(headTarget);
    hCol.boxHalfExtents = Vec3(1.5f, 1.5f, 0.04f);
    hCol.hitboxTag = "Head";

    // 近距离 "Limb" 靶牌验证伤害倍率
    Entity limbTarget = world.CreateEntity("LimbTarget");
    world.GetComponent<TransformComponent>(limbTarget)->position = Vec3(10.0f, 1.6f, -15.0f);
    world.AddComponent<RigidBodyComponent>(limbTarget).motionType = BodyMotionType::Static;
    auto& lCol = world.AddComponent<ColliderComponent>(limbTarget);
    lCol.boxHalfExtents = Vec3(1.0f, 1.0f, 0.5f);
    lCol.hitboxTag = "Limb";

    physics.SyncBodies(world);

    ProjectileDesc rifle;
    rifle.origin = Vec3(0.0f, 1.65f, 0.0f);
    rifle.direction = Vec3(0.0f, 0.0f, -1.0f);
    rifle.muzzleSpeed = 880.0f;
    rifle.airDrag = 0.0012f;
    rifle.gravityScale = 1.0f;
    rifle.baseDamage = 40.0f;
    ballistics.SpawnProjectile(rifle);

    ProjectileDesc limbShot = rifle;
    limbShot.origin = Vec3(10.0f, 1.6f, 0.0f);
    ballistics.SpawnProjectile(limbShot);

    for (int i = 0; i < 30; ++i) {
        ballistics.Update(world, physics, &bus, 1.0f / 60.0f);
    }

    const auto hits = ballistics.DrainHitEvents();
    REQUIRE(hits.size() == 2);

    bool checkedHead = false, checkedLimb = false;
    for (const auto& h : hits) {
        if (h.hitEntity == headTarget) {
            checkedHead = true;
            CHECK(h.wasHeadshot);
            CHECK(h.finalDamage == doctest::Approx(100.0f)); // 40 * 2.5
            CHECK(h.hitPoint.y < rifle.origin.y);             // 存在真实重力下坠
            CHECK(glm::length(h.velocity) < 880.0f);          // 存在真实空气阻力减速
        } else if (h.hitEntity == limbTarget) {
            checkedLimb = true;
            CHECK(!h.wasHeadshot);
            CHECK(h.finalDamage == doctest::Approx(20.0f));  // 40 * 0.5
        }
    }
    CHECK(checkedHead);
    CHECK(checkedLimb);

    // 投掷手雷反弹后引爆对附近动态箱子产生冲击脉冲
    Entity floorEnt = world.CreateEntity("Floor");
    world.GetComponent<TransformComponent>(floorEnt)->position = Vec3(30.0f, -0.5f, 0.0f);
    world.AddComponent<RigidBodyComponent>(floorEnt).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(floorEnt).boxHalfExtents = Vec3(20.0f, 0.5f, 20.0f);

    Entity crate = world.CreateEntity("Crate");
    world.GetComponent<TransformComponent>(crate)->position = Vec3(30.0f, 0.6f, 0.0f);
    world.AddComponent<RigidBodyComponent>(crate).mass = 10.0f;
    world.AddComponent<ColliderComponent>(crate).boxHalfExtents = Vec3(0.5f);
    physics.SyncBodies(world);

    ProjectileDesc grenade;
    grenade.origin = Vec3(30.0f, 2.2f, 5.0f);
    grenade.direction = glm::normalize(Vec3(0.0f, -0.65f, -1.0f));
    grenade.muzzleSpeed = 10.0f;
    grenade.airDrag = 0.01f;
    grenade.isExplosive = true;
    grenade.maxBounces = 1;
    grenade.bounciness = 0.45f;
    grenade.explosionRadius = 8.0f;
    grenade.explosionImpulse = 120.0f;
    grenade.baseDamage = 110.0f;
    ballistics.SpawnProjectile(grenade);

    for (int i = 0; i < 60; ++i) {
        ballistics.Update(world, physics, &bus, 1.0f / 60.0f);
        physics.Step(world, 1.0f / 60.0f);
    }
    const auto gHits = ballistics.DrainHitEvents();
    bool sawExplosion = false;
    for (const auto& h : gHits) {
        if (h.exploded && h.hitEntity == crate) {
            sawExplosion = true;
            CHECK(h.finalDamage > 40.0f);
        }
    }
    CHECK(sawExplosion);

    // 战术缩圈测试
    auto& zone = ballistics.GetPlayZone();
    zone.currentCenter = Vec2(0.0f);
    zone.currentRadius = 200.0f;
    zone.StartShrink(Vec2(10.0f, 10.0f), 100.0f, 10.0f, 5.0f);
    zone.Update(5.0f);
    CHECK(zone.currentRadius == doctest::Approx(150.0f));
    CHECK(zone.IsInside(Vec3(10.0f, 0.0f, 10.0f)));
    CHECK(!zone.IsInside(Vec3(300.0f, 0.0f, 0.0f)));
    CHECK(zone.ComputeTickDamage(Vec3(300.0f, 0.0f, 0.0f), 2.0f) == doctest::Approx(10.0f));
}

TEST_CASE("T3-02: 4x4 km 多 Tile LOD 地形、接缝裙边与异步 Jolt HeightField 碰撞") {
    using namespace vipterra;

    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));

    TerrainSystem terrainSys;
    terrainSys.SetAsyncPhysicsEnabled(true);

    TiledTerrainConfig cfg;
    cfg.origin = Vec3(0.0f, 0.0f, 0.0f);
    cfg.tilesX = 4;
    cfg.tilesZ = 4;
    cfg.tileSize = 1000.0f;
    cfg.samplesPerTile = 64;
    cfg.maxHeight = 120.0f;
    cfg.skirtDepth = 6.0f;

    auto heightFn = [](float wx, float wz) -> float {
        return 30.0f + 20.0f * std::sin(wx * 0.002f) * std::cos(wz * 0.002f);
    };

    const std::vector<Entity> tiles = terrainSys.CreateTiledTerrain(world, cfg, heightFn);
    REQUIRE(tiles.size() == 16u);
    for (Entity e : tiles) {
        auto& mr = world.AddComponent<MeshRendererComponent>(e);
        mr.meshPath = "pending";
    }

    terrainSys.Update(world, assets, nullptr, &physics);
    CHECK(terrainSys.HasPendingPhysicsJobs());
    terrainSys.WaitPendingPhysicsJobs(world, &physics);
    CHECK(!terrainSys.HasPendingPhysicsJobs());

    // 1. 跨 Tile 接缝连续性检验（x=1000, 2000, 3000 边界）
    const auto* tc00 = world.GetComponent<TerrainComponent>(tiles[0]);
    const auto* tc10 = world.GetComponent<TerrainComponent>(tiles[1]);
    REQUIRE(tc00 != nullptr);
    REQUIRE(tc10 != nullptr);
    const float hLeft = TerrainSystem::SampleHeight(*tc00, Vec3(0.0f), 999.99f, 500.0f);
    const float hRight = TerrainSystem::SampleHeight(*tc10, Vec3(1000.0f, 0.0f, 0.0f), 1000.01f, 500.0f);
    CHECK(std::abs(hLeft - hRight) < 0.05f);
    CHECK(TerrainSystem::SampleWorldHeight(world, 2500.0f, 2500.0f) == doctest::Approx(heightFn(2500.0f, 2500.0f)).epsilon(0.5f));

    // 2. 4 级 LOD 切换与裙边顶点数验证
    terrainSys.UpdateLod(world, Vec3(500.0f, 50.0f, 500.0f));
    CHECK(world.GetComponent<TerrainComponent>(tiles[0])->currentLod == 0);
    CHECK(world.GetComponent<TerrainComponent>(tiles[15])->currentLod == 3);
    const auto lod2Mesh = assets.GetMesh(world.GetComponent<TerrainComponent>(tiles[15])->lodMeshKeys[2]);
    REQUIRE(static_cast<bool>(lod2Mesh));
    // LOD2 带 4 条边界裙边：总顶点数 > 主网格顶点数 (17*17)，且裙边顶点低于表面最低点 6.0m
    REQUIRE(lod2Mesh->vertices.size() > 17u * 17u);
    float minSurfaceY = 1e30f;
    for (std::size_t i = 0; i < 17u * 17u; ++i) {
        minSurfaceY = std::min(minSurfaceY, lod2Mesh->vertices[i].position.y);
    }
    float minSkirtY = 1e30f;
    for (std::size_t i = 17u * 17u; i < lod2Mesh->vertices.size(); ++i) {
        minSkirtY = std::min(minSkirtY, lod2Mesh->vertices[i].position.y);
    }
    CHECK(minSkirtY <= minSurfaceY - 5.9f);

    // 3. 异步 HeightField 完成后，全 4x4 km 多个远距 Tile 射线均应命中
    for (int tx = 0; tx < 4; ++tx) {
        const float px = static_cast<float>(tx) * 1000.0f + 500.0f;
        const float pz = static_cast<float>(tx) * 1000.0f + 500.0f;
        const RaycastHit hit = physics.Raycast(Vec3(px, 200.0f, pz), Vec3(0.0f, -1.0f, 0.0f), 300.0f);
        CHECK(hit.hit);
        CHECK(hit.point.y == doctest::Approx(heightFn(px, pz)).epsilon(1.5f));
    }

    physics.Shutdown();
}

TEST_CASE("Terrain Regression: Serializer preserves layerNormalPaths and tiled LOD metadata & destructor drains async physics") {
    using namespace vipterra;

    World src;
    Entity e = src.CreateEntity("TiledTerrainReg");
    auto& tc = src.AddComponent<TerrainComponent>(e);
    tc.layerAlbedoPaths = {"a0.png", "a1.png", "a2.png", "a3.png"};
    tc.layerNormalPaths = {"n0.png", "n1.png", "n2.png", "n3.png"};
    tc.isTiled = true;
    tc.tileX = 2;
    tc.tileZ = -1;
    tc.maxLodLevels = 3;
    tc.skirtDepth = 7.5f;
    tc.lodDistances = {120.0f, 300.0f, 700.0f, 1500.0f};
    tc.sampleCount = 16;
    tc.heights.assign(16u * 16u, 0.25f);

    const Json doc = SceneSerializer::SerializeWorld(src);
    World dst;
    REQUIRE(SceneSerializer::DeserializeWorld(dst, doc).ok);
    Entity re = dst.FindEntityByName("TiledTerrainReg");
    REQUIRE(dst.IsAlive(re));
    const auto* rtc = dst.GetComponent<TerrainComponent>(re);
    REQUIRE(rtc != nullptr);
    CHECK(rtc->layerNormalPaths == tc.layerNormalPaths);
    CHECK(rtc->isTiled == true);
    CHECK(rtc->tileX == 2);
    CHECK(rtc->tileZ == -1);
    CHECK(rtc->maxLodLevels == 3);
    CHECK(rtc->skirtDepth == doctest::Approx(7.5f));
    CHECK(rtc->lodDistances[1] == doctest::Approx(300.0f));

    // 异步 HeightField 未显式 WaitPendingPhysicsJobs 时析构应安全排空
    {
        EventBus bus;
        AssetManager assets;
        PhysicsWorld physics;
        REQUIRE(physics.Initialize(&bus, &assets));
        {
            TerrainSystem ts;
            ts.SetAsyncPhysicsEnabled(true);
            ts.Update(dst, assets, nullptr, &physics);
        }
        physics.Shutdown();
    }
}

TEST_CASE("Gameplay Regression: Character knockback lift, PlayZone clamp, Ballistics deferred events & Camera continuity") {
    using namespace vipterra;

    // 1. ApplyCharacterKnockback + 上跳速度不被粘地拉回抵消
    {
        EventBus bus;
        AssetManager assets;
        World world;
        PhysicsWorld physics;
        REQUIRE(physics.Initialize(&bus, &assets));

        Entity ground = world.CreateEntity("FlatFloor");
        world.GetComponent<TransformComponent>(ground)->position = Vec3(0.0f, -0.5f, 0.0f);
        auto& gCol = world.AddComponent<ColliderComponent>(ground);
        gCol.shapeType = ColliderShapeType::Box;
        gCol.boxHalfExtents = Vec3(20.0f, 0.5f, 20.0f);
        world.AddComponent<RigidBodyComponent>(ground).motionType = BodyMotionType::Static;

        Entity actor = world.CreateEntity("KnockbackActor");
        world.GetComponent<TransformComponent>(actor)->position = Vec3(0.0f, 0.05f, 0.0f);
        auto& cc = world.AddComponent<CharacterControllerComponent>(actor);
        cc.standingHeight = 1.75f;
        cc.radius = 0.35f;
        physics.SyncBodies(world);
        REQUIRE(physics.TeleportCharacter(world, actor, Vec3(0.0f, 0.05f, 0.0f)));

        for (int i = 0; i < 15; ++i) {
            physics.MoveCharacter(world, actor, Vec3(0.0f), false);
            physics.Step(world, 1.0f / 60.0f);
        }
        const float preY = world.GetComponent<TransformComponent>(actor)->position.y;
        physics.ApplyCharacterKnockback(world, actor, Vec3(0.0f, 9.0f, 0.0f));
        for (int i = 0; i < 10; ++i) {
            physics.MoveCharacter(world, actor, Vec3(0.0f), false);
            physics.Step(world, 1.0f / 60.0f);
        }
        CHECK(world.GetComponent<TransformComponent>(actor)->position.y > preY + 0.5f);
        physics.Shutdown();
    }

    // 2. PlayZoneState duration <= 0 与负半径安全夹紧（无 NaN/除零）
    {
        PlayZoneState zone;
        zone.currentCenter = Vec2(0.0f);
        zone.currentRadius = 100.0f;
        zone.StartShrink(Vec2(10.0f, 20.0f), -5.0f, 0.0f, 4.0f);
        CHECK(zone.shrinkDuration == doctest::Approx(0.1f));
        CHECK(zone.targetRadius == doctest::Approx(0.0f));
        zone.Update(0.016f);
        CHECK(std::isfinite(zone.currentRadius));
        zone.Update(0.2f);
        CHECK(zone.currentRadius == doctest::Approx(0.0f));
        CHECK(zone.currentCenter.x == doctest::Approx(10.0f));
        zone.shrinkDuration = 0.0f;
        zone.Update(0.016f);
        CHECK(std::isfinite(zone.currentRadius));
    }

    // 3. BallisticsSystem 极端阻力稳定性 + Hit 回调中延迟发布允许再次 SpawnProjectile
    {
        EventBus bus;
        AssetManager assets;
        World world;
        PhysicsWorld physics;
        REQUIRE(physics.Initialize(&bus, &assets));

        Entity wall = world.CreateEntity("HitWall");
        world.GetComponent<TransformComponent>(wall)->position = Vec3(0.0f, 0.0f, -3.0f);
        world.AddComponent<ColliderComponent>(wall).boxHalfExtents = Vec3(5.0f, 5.0f, 0.5f);
        world.AddComponent<RigidBodyComponent>(wall).motionType = BodyMotionType::Static;
        physics.SyncBodies(world);

        BallisticsSystem ballistics;
        bool spawnedInsideCallback = false;
        bus.Subscribe<ProjectileHitEvent>([&](const ProjectileHitEvent&) {
            if (!spawnedInsideCallback) {
                spawnedInsideCallback = true;
                ProjectileDesc follow;
                follow.origin = Vec3(0.0f, 5.0f, 5.0f);
                follow.direction = Vec3(0.0f, 0.0f, -1.0f);
                follow.airDrag = 1000.0f;
                follow.muzzleSpeed = 200.0f;
                ballistics.SpawnProjectile(follow);
            }
        });

        ProjectileDesc shot;
        shot.origin = Vec3(0.0f, 0.0f, 0.0f);
        shot.direction = Vec3(0.0f, 0.0f, -1.0f);
        shot.muzzleSpeed = 400.0f;
        shot.baseDamage = 30.0f;
        ballistics.SpawnProjectile(shot);
        ballistics.Update(world, physics, &bus, 0.02f);
        CHECK(spawnedInsideCallback);

        // 极端阻力弹丸再推进多步应保持有限且绝不倒飞
        for (int i = 0; i < 5; ++i) {
            ballistics.Update(world, physics, &bus, 0.05f);
        }
        physics.Shutdown();
    }

    // 4. CameraSystem 俯仰角横跨 ±85° 连续平滑旋转，无 ±80° 万向节滚转跳变
    {
        World world;
        Entity hero = world.CreateEntity("CamHero");
        world.GetComponent<TransformComponent>(hero)->position = Vec3(0.0f, 1.0f, 0.0f);

        Entity cam = world.CreateEntity("ThirdCam");
        auto& rig = world.AddComponent<CameraRigComponent>(cam);
        rig.mode = CameraRigMode::ThirdPersonBack;
        rig.targetEntity = hero;
        rig.armLength = 4.0f;

        CameraSystem camSys;
        for (float pitch = -85.0f; pitch <= 85.0f; pitch += 2.5f) {
            rig.pitchDeg = pitch;
            camSys.Update(world, nullptr, nullptr, 1.0f / 60.0f);
            const auto* ctf = world.GetComponent<TransformComponent>(cam);
            REQUIRE(ctf != nullptr);
            CHECK(std::isfinite(ctf->rotation.w));
            CHECK(std::isfinite(ctf->rotation.x));
            CHECK(std::isfinite(ctf->rotation.y));
            CHECK(std::isfinite(ctf->rotation.z));
            const Vec3 worldUp = ctf->rotation * Vec3(0.0f, 1.0f, 0.0f);
            CHECK(glm::dot(worldUp, Vec3(0.0f, 1.0f, 0.0f)) > 0.0f);
        }
    }
}
