/**
 * @file test_ecs.cpp
 * @brief ECS 稀疏集合、实体代数防悬垂、组件增删、父子层级与 TransformSystem 单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"

using namespace vipterra;

TEST_CASE("ECS - 实体创建、销毁与代数防悬垂句柄") {
    World world;
    const Entity e1 = world.CreateEntity("Hero");
    REQUIRE(world.IsAlive(e1));
    CHECK(world.GetComponent<TagComponent>(e1)->name == "Hero");
    CHECK(world.FindEntityByName("Hero") == e1);

    world.DestroyEntity(e1);
    CHECK_FALSE(world.IsAlive(e1));

    // 新实体复用同一索引，但 generation 递增，旧句柄必须判定为失效
    const Entity e2 = world.CreateEntity("Villain");
    CHECK(e2.index == e1.index);
    CHECK(e2.generation > e1.generation);
    CHECK_FALSE(world.IsAlive(e1));
    CHECK(world.IsAlive(e2));
}

TEST_CASE("ECS - 稀疏集合组件池 Swap-and-Pop 完整性") {
    World world;
    std::vector<Entity> list;
    for (int i = 0; i < 10; ++i) {
        Entity e = world.CreateEntity("E_" + std::to_string(i));
        auto& l = world.AddComponent<LightComponent>(e);
        l.intensity = static_cast<float>(i);
        list.push_back(e);
    }

    CHECK(world.ComponentCount<LightComponent>() == 10);
    // 移除中间元素后，其余实体的数据必须保持一一对应
    world.RemoveComponent<LightComponent>(list[2]);
    world.RemoveComponent<LightComponent>(list[7]);
    CHECK(world.ComponentCount<LightComponent>() == 8);

    for (int i = 0; i < 10; ++i) {
        if (i == 2 || i == 7) {
            CHECK_FALSE(world.HasComponent<LightComponent>(list[i]));
        } else {
            REQUIRE(world.HasComponent<LightComponent>(list[i]));
            CHECK(world.GetComponent<LightComponent>(list[i])->intensity == doctest::Approx(static_cast<float>(i)));
        }
    }
}

TEST_CASE("ECS - 父子层级、成环防护、递归销毁与世界矩阵递推") {
    World world;
    Entity parent = world.CreateEntity("Parent");
    Entity child = world.CreateEntity("Child");
    Entity grand = world.CreateEntity("GrandChild");

    REQUIRE(world.SetParent(child, parent));
    REQUIRE(world.SetParent(grand, child));

    // 禁止把祖先设为自身后代的子节点（防成环）
    CHECK_FALSE(world.SetParent(parent, grand));
    CHECK_FALSE(world.SetParent(parent, parent));

    world.GetComponent<TransformComponent>(parent)->position = Vec3(10.0f, 0.0f, 0.0f);
    world.GetComponent<TransformComponent>(child)->position = Vec3(0.0f, 5.0f, 0.0f);
    world.GetComponent<TransformComponent>(grand)->position = Vec3(0.0f, 0.0f, -2.0f);

    TransformSystem::UpdateAll(world);
    const Vec3 wp = world.GetComponent<TransformComponent>(grand)->GetWorldPosition();
    CHECK(wp.x == doctest::Approx(10.0f));
    CHECK(wp.y == doctest::Approx(5.0f));
    CHECK(wp.z == doctest::Approx(-2.0f));

    // 递归销毁父节点应一并销毁子孙
    world.DestroyEntity(parent, true);
    CHECK_FALSE(world.IsAlive(parent));
    CHECK_FALSE(world.IsAlive(child));
    CHECK_FALSE(world.IsAlive(grand));
}

TEST_CASE("ECS - 12 类组件挂载与 View 遍历") {
    World world;
    Entity e = world.CreateEntity("FullEntity");
    world.AddComponent<CameraComponent>(e).isPrimary = true;
    world.AddComponent<MeshRendererComponent>(e).primitive = PrimitiveMeshType::Sphere;
    world.AddComponent<LightComponent>(e).type = LightType::Point;
    world.AddComponent<EnvironmentComponent>(e);
    world.AddComponent<RigidBodyComponent>(e);
    world.AddComponent<ColliderComponent>(e);
    world.AddComponent<AudioSourceComponent>(e);
    world.AddComponent<AudioListenerComponent>(e);
    world.AddComponent<ScriptComponent>(e);

    CHECK(world.GetPrimaryCamera() == e);
    const auto view = world.View<TransformComponent, MeshRendererComponent, RigidBodyComponent>();
    CHECK(view.size() == 1);
    CHECK(view[0] == e);
}
