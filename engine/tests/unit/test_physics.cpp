/**
 * @file test_physics.cpp
 * @brief JoltPhysics 3D 物理世界单元测试（自由落体、碰撞回调、触发器、施力/冲量与射线检测）
 */

#include <doctest/doctest.h>

#include "vipterra/physics/PhysicsWorld.h"

using namespace vipterra;

TEST_CASE("Physics - 自由落体、碰撞地面与碰撞回调") {
    EventBus bus;
    int collisionEnterCount = 0;
    bus.Subscribe<PhysicsContactEvent>([&](const PhysicsContactEvent& ev) {
        if (ev.type == PhysicsEventType::CollisionEnter) ++collisionEnterCount;
    });

    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus));

    World world;
    // 静态地面
    Entity ground = world.CreateEntity("Ground");
    world.GetComponent<TransformComponent>(ground)->position = Vec3(0.0f, -0.5f, 0.0f);
    auto& gRb = world.AddComponent<RigidBodyComponent>(ground);
    gRb.motionType = BodyMotionType::Static;
    auto& gCol = world.AddComponent<ColliderComponent>(ground);
    gCol.shapeType = ColliderShapeType::Box;
    gCol.boxHalfExtents = Vec3(10.0f, 0.5f, 10.0f);

    // 动态球体从 4m 高处落下
    Entity ball = world.CreateEntity("Ball");
    world.GetComponent<TransformComponent>(ball)->position = Vec3(0.0f, 4.0f, 0.0f);
    auto& bRb = world.AddComponent<RigidBodyComponent>(ball);
    bRb.motionType = BodyMotionType::Dynamic;
    bRb.mass = 2.0f;
    bRb.restitution = 0.35f;
    auto& bCol = world.AddComponent<ColliderComponent>(ball);
    bCol.shapeType = ColliderShapeType::Sphere;
    bCol.sphereRadius = 0.5f;

    for (int i = 0; i < 120; ++i) {
        physics.Step(world, 1.0f / 60.0f);
        physics.DrainEvents();
    }

    const float finalY = world.GetComponent<TransformComponent>(ball)->position.y;
    CHECK(finalY < 1.2f);
    CHECK(finalY > 0.25f);
    CHECK(collisionEnterCount >= 1);

    // 测试射线检测命中地面与球体
    const RaycastHit hit = physics.Raycast(Vec3(0.0f, 10.0f, 0.0f), Vec3(0.0f, -1.0f, 0.0f), 20.0f);
    CHECK(hit.hit);
    CHECK(hit.distance > 0.0f);

    // 测试冲量控制与球体重叠查询
    CHECK(physics.AddImpulse(ball, Vec3(10.0f, 5.0f, 0.0f)));
    const Vec3 vel = physics.GetLinearVelocity(ball);
    CHECK(vel.x > 1.0f);

    const auto overlaps = physics.OverlapSphere(Vec3(0.0f, 0.5f, 0.0f), 2.0f);
    CHECK(overlaps.size() >= 1);

    physics.Shutdown();
}

TEST_CASE("Physics - Trigger 触发器进入回调") {
    int triggerEnter = 0;
    EventBus bus;
    bus.Subscribe<PhysicsContactEvent>([&](const PhysicsContactEvent& ev) {
        if (ev.type == PhysicsEventType::TriggerEnter) ++triggerEnter;
    });

    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus));

    World world;
    Entity zone = world.CreateEntity("TriggerZone");
    world.GetComponent<TransformComponent>(zone)->position = Vec3(0.0f, 1.0f, 0.0f);
    world.AddComponent<RigidBodyComponent>(zone).motionType = BodyMotionType::Static;
    auto& zCol = world.AddComponent<ColliderComponent>(zone);
    zCol.shapeType = ColliderShapeType::Box;
    zCol.boxHalfExtents = Vec3(2.0f, 1.0f, 2.0f);
    zCol.isTrigger = true;

    Entity drop = world.CreateEntity("Dropper");
    world.GetComponent<TransformComponent>(drop)->position = Vec3(0.0f, 3.0f, 0.0f);
    world.AddComponent<RigidBodyComponent>(drop).motionType = BodyMotionType::Dynamic;
    world.AddComponent<ColliderComponent>(drop).shapeType = ColliderShapeType::Sphere;

    for (int i = 0; i < 60; ++i) {
        physics.Step(world, 1.0f / 60.0f);
        physics.DrainEvents();
    }
    CHECK(triggerEnter >= 1);

    physics.Shutdown();
}
