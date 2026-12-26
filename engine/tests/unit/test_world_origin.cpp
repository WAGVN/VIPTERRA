/**
 * @file test_world_origin.cpp
 * @brief FLO-01 回归测试：大世界浮点原点重定位（根/子 CharacterController、刚体速度、连续平移无漂移）
 */

#include <doctest/doctest.h>

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/gameplay/BallisticsSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <cmath>

using namespace vipterra;

TEST_CASE("FLO-01 - ShiftWorldOrigin 对根/子 CharacterController 仅单次平移且无漂移") {
    World world;
    AssetManager assets;
    EventBus bus;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus, &assets));

    Entity ground = world.CreateEntity("Ground");
    world.GetComponent<TransformComponent>(ground)->position = Vec3(0.0f, -0.5f, 0.0f);
    auto& gCol = world.AddComponent<ColliderComponent>(ground);
    gCol.boxHalfExtents = Vec3(200.0f, 0.5f, 200.0f);
    world.AddComponent<RigidBodyComponent>(ground).motionType = BodyMotionType::Static;

    // 根角色
    Entity player = world.CreateEntity("RootPlayer");
    world.GetComponent<TransformComponent>(player)->position = Vec3(5.0f, 2.0f, 5.0f);
    {
        auto& pCc = world.AddComponent<CharacterControllerComponent>(player);
        pCc.radius = 0.35f;
        pCc.standingHeight = 1.8f;
    }

    // 子实体角色（挂在父节点下）
    Entity rigParent = world.CreateEntity("CharParent");
    world.GetComponent<TransformComponent>(rigParent)->position = Vec3(2.0f, 0.0f, 2.0f);
    Entity childChar = world.CreateEntity("ChildPlayer");
    world.GetComponent<TransformComponent>(childChar)->position = Vec3(1.0f, 2.0f, 1.0f);
    world.SetParent(childChar, rigParent);
    {
        auto& cCc = world.AddComponent<CharacterControllerComponent>(childChar);
        cCc.radius = 0.35f;
        cCc.standingHeight = 1.8f;
    }

    // 带速度的动态刚体（ShiftWorldOrigin 不应销毁刚体丢失速度）
    Entity dynBall = world.CreateEntity("MovingBall");
    world.GetComponent<TransformComponent>(dynBall)->position = Vec3(-3.0f, 3.0f, 0.0f);
    auto& bRb = world.AddComponent<RigidBodyComponent>(dynBall);
    bRb.motionType = BodyMotionType::Dynamic;
    bRb.useGravity = false;
    bRb.initialLinearVelocity = Vec3(4.0f, 0.0f, 0.0f);
    world.AddComponent<ColliderComponent>(dynBall).shapeType = ColliderShapeType::Sphere;

    // 相机与导航代理
    Entity cam = world.CreateEntity("Cam");
    auto& camRig = world.AddComponent<CameraRigComponent>(cam);
    camRig.smoothedPivot = Vec3(5.0f, 1.5f, 5.0f);
    camRig.hasSmoothedPivot = true;

    Entity navEnt = world.CreateEntity("NavAgent");
    auto& navComp = world.AddComponent<NavAgentComponent>(navEnt);
    navComp.waypoints = { Vec3(10.0f, 0.0f, 10.0f) };
    navComp.hasPath = true;

    physics.SyncBodies(world);
    for (int i = 0; i < 90; ++i) {
        physics.Step(world, 1.0f / 60.0f);
    }

    const Vec3 beforeRoot = world.GetComponent<TransformComponent>(player)->position;
    const Vec3 beforeChildWorld = TransformSystem::ComputeWorldMatrix(world, childChar)[3];
    const Vec3 beforeBallVel = physics.GetLinearVelocity(dynBall);
    CHECK(beforeBallVel.x == doctest::Approx(4.0f).epsilon(0.1f));

    const Vec3 delta(1000.0f, 0.0f, 0.0f);
    WorldStreamer streamer;
    NavigationSystem navSys;
    WorldShiftTargets targets;
    targets.navigation = &navSys;
    streamer.ShiftWorldOrigin(world, delta, &physics, &targets);

    const Vec3 expectedRoot = beforeRoot - delta;
    const Vec3 expectedChildWorld = beforeChildWorld - delta;
    const Vec3 doubleShiftedRoot = beforeRoot - 2.0f * delta;

    CHECK(glm::length(world.GetComponent<TransformComponent>(player)->position - expectedRoot) < 1e-3f);
    CHECK(glm::length(Vec3(TransformSystem::ComputeWorldMatrix(world, childChar)[3]) - expectedChildWorld) < 1e-3f);

    // 推进多个物理步，严禁发生双重偏移
    for (int i = 0; i < 15; ++i) {
        physics.Step(world, 1.0f / 60.0f);
    }
    const Vec3 afterStepRoot = world.GetComponent<TransformComponent>(player)->position;
    CHECK(glm::length(afterStepRoot - expectedRoot) < 1e-3f);
    CHECK(glm::length(afterStepRoot - doubleShiftedRoot) > 999.0f);
    CHECK(glm::length(Vec3(TransformSystem::ComputeWorldMatrix(world, childChar)[3]) - expectedChildWorld) < 1e-3f);
    CHECK(world.GetComponent<CharacterControllerComponent>(player)->isGrounded);
    CHECK(physics.GetLinearVelocity(dynBall).x == doctest::Approx(4.0f).epsilon(0.15f));
    CHECK(world.GetComponent<CameraRigComponent>(cam)->smoothedPivot.x == doctest::Approx(-995.0f));
    CHECK(world.GetComponent<NavAgentComponent>(navEnt)->waypoints[0].x == doctest::Approx(-990.0f));

    // 平移后地面 Raycast 在新坐标命中
    const RaycastHit groundHit = physics.Raycast(Vec3(-995.0f, 5.0f, 5.0f), Vec3(0.0f, -1.0f, 0.0f), 10.0f);
    CHECK(groundHit.hit);

    // 连续 10 次与 100 次 ShiftWorldOrigin 无漂移
    const Vec3 posBefore100 = world.GetComponent<TransformComponent>(player)->position;
    Vec3 accum(0.0f);
    for (int i = 0; i < 100; ++i) {
        const Vec3 stepDelta(10.0f, 0.0f, -5.0f);
        streamer.ShiftWorldOrigin(world, stepDelta, &physics, &targets);
        accum += stepDelta;
        physics.Step(world, 1.0f / 60.0f);
    }
    CHECK(glm::length(world.GetComponent<TransformComponent>(player)->position - (posBefore100 - accum)) < 1e-2f);

    physics.Shutdown();
}

namespace {
class CustomOriginListener final : public IWorldOriginAware {
public:
    void OnWorldOriginShifted(const Vec3& shiftDelta, const glm::dvec3& totalOriginOffset) override {
        ++calls;
        lastDelta = shiftDelta;
        lastTotal = totalOriginOffset;
        trackedWorldPos -= shiftDelta;
    }
    int calls = 0;
    Vec3 lastDelta{0.0f};
    glm::dvec3 lastTotal{0.0};
    Vec3 trackedWorldPos{50.0f, 10.0f, 25.0f};
};
} // namespace

TEST_CASE("FLO-02: 百公里 100 次 ShiftWorldOrigin 全子系统无漂移与 IWorldOriginAware 监听验证") {
    World world;
    AssetManager assets;
    EventBus bus;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus, &assets));

    VoxelWorld voxels;
    voxels.BuildDefaultAtlas(assets);
    voxels.GetOrCreateChunk(0, 0);
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            voxels.SetBlock(x, 4, z, 3);
        }
    }
    voxels.SyncToWorld(world, assets, nullptr, nullptr);

    NavGrid navGrid;
    navGrid.InitEmpty(Vec3(0.0f, 5.0f, 0.0f), 16, 16, 2.0f);

    AiSystem ai;
    NavigationSystem nav;
    BallisticsSystem ballistics;
    ParticleSystem particles;
    WorldStreamer streamer;

    CustomOriginListener listener;
    streamer.RegisterOriginListener(&listener);
    int cbCount = 0;
    streamer.AddOriginShiftCallback([&](const Vec3&, const glm::dvec3&) { ++cbCount; });

    Entity agent = world.CreateEntity("AiAgent");
    world.GetComponent<TransformComponent>(agent)->position = {5.0f, 5.0f, 5.0f};
    auto& aiPerc = world.AddComponent<AiPerceptionComponent>(agent);
    aiPerc.hasHome = true;
    aiPerc.homePosition = {5.0f, 5.0f, 5.0f};
    ai.GetBlackboard(agent).Set<Vec3>("targetPos", Vec3(12.0f, 5.0f, 8.0f));

    auto& anim = world.AddComponent<AnimatorComponent>(agent);
    anim.lookAtEnabled = true;
    anim.lookAtWorldTarget = {20.0f, 6.0f, 15.0f};

    Entity voxWalker = world.CreateEntity("VoxWalker");
    world.GetComponent<TransformComponent>(voxWalker)->position = {2.5f, 5.0f, 2.5f};
    world.AddComponent<NavAgentComponent>(voxWalker);
    // 入队体素整数坐标寻路请求（在 shift 后才执行 Update）
    nav.RequestVoxelPath(world, voxWalker, &voxels, IVec3(2, 5, 2), IVec3(10, 5, 2));

    Entity camRig = world.CreateEntity("CamRig");
    world.GetComponent<TransformComponent>(camRig)->position = {10.0f, 8.0f, 10.0f};
    auto& rigComp = world.AddComponent<CameraRigComponent>(camRig);
    rigComp.hasSmoothedPivot = true;
    rigComp.smoothedPivot = Vec3(10.0f, 8.0f, 10.0f);

    // 发射弹丸 + 设置未激活的安全区（验证非激活态也必须同步平移）
    ProjectileDesc pdesc;
    pdesc.origin = Vec3(0.0f, 20.0f, 0.0f);
    pdesc.direction = Vec3(1.0f, 0.0f, 0.0f);
    pdesc.muzzleSpeed = 100.0f;
    ballistics.SpawnProjectile(pdesc);
    ballistics.GetPlayZone().currentCenter = Vec2(100.0f, 50.0f);
    ballistics.GetPlayZone().targetCenter = Vec2(120.0f, 60.0f);

    WorldShiftTargets targets;
    targets.voxels = &voxels;
    targets.ai = &ai;
    targets.navigation = &nav;
    targets.navGrid = &navGrid;
    targets.ballistics = &ballistics;
    targets.particles = &particles;

    // 连续 100 次每次平移 1000m = 100 km
    constexpr double kStepX = 1000.0;
    constexpr double kTotalX = 100.0 * kStepX;
    for (int i = 0; i < 100; ++i) {
        streamer.ShiftWorldOrigin(world, Vec3(static_cast<float>(kStepX), 0.0f, 0.0f), &physics, &targets);
    }

    CHECK(streamer.GetWorldOriginOffset().x == doctest::Approx(kTotalX));
    CHECK(voxels.GetWorldOriginOffsetD().x == doctest::Approx(kTotalX));
    CHECK(listener.calls == 100);
    CHECK(cbCount == 100);
    CHECK(listener.trackedWorldPos.x == doctest::Approx(50.0f - static_cast<float>(kTotalX)));

    // 验证 AI 黑板 Vec3、LookAt 目标、CameraRig、安全区均精确平移 -100 km
    CHECK(ai.GetBlackboard(agent).Get<Vec3>("targetPos").x == doctest::Approx(12.0f - static_cast<float>(kTotalX)));
    CHECK(world.GetComponent<AnimatorComponent>(agent)->lookAtWorldTarget.x == doctest::Approx(20.0f - static_cast<float>(kTotalX)));
    CHECK(world.GetComponent<CameraRigComponent>(camRig)->smoothedPivot.x == doctest::Approx(10.0f - static_cast<float>(kTotalX)));
    CHECK(ballistics.GetPlayZone().currentCenter.x == doctest::Approx(100.0f - static_cast<float>(kTotalX)));

    // 验证 NavGrid 平移后世界<->网格转换仍精确有效
    int gx = -1, gz = -1;
    CHECK(navGrid.WorldToGrid(Vec3(4.0f - static_cast<float>(kTotalX), 5.0f, 4.0f), gx, gz));
    CHECK(gx == 2);
    CHECK(gz == 2);

    // 验证 100 km 偏移下 VoxelWorld::Raycast 仍精确命中体素 (8, 4, 8)
    const Vec3 rayOrigin(8.5f - static_cast<float>(kTotalX), 10.0f, 8.5f);
    const VoxelRaycastHit vhit = voxels.Raycast(rayOrigin, Vec3(0.0f, -1.0f, 0.0f), 20.0f);
    CHECK(vhit.hit);
    CHECK(vhit.blockPos == IVec3(8, 4, 8));

    // 验证此前入队的体素寻路在 100 km 偏移后执行仍能成功找到路径，且航点位于正确的偏移后渲染坐标
    nav.Update(world, &physics, 0.016f);
    const auto* voxNav = world.GetComponent<NavAgentComponent>(voxWalker);
    CHECK(voxNav->hasPath);
    REQUIRE(!voxNav->waypoints.empty());
    CHECK(voxNav->waypoints.front().x == doctest::Approx(2.5f - static_cast<float>(kTotalX)));
    CHECK(voxNav->waypoints.back().x == doctest::Approx(10.5f - static_cast<float>(kTotalX)));

    physics.Shutdown();
}
