/**
 * @file test_world_origin.cpp
 * @brief FLO-01 回归测试：大世界浮点原点重定位（根/子 CharacterController、刚体速度、连续平移无漂移）
 */

#include <doctest/doctest.h>

#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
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
