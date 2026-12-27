/**
 * @file test_ecs.cpp
 * @brief ECS 稀疏集合、实体代数防悬垂、组件增删、父子层级与 TransformSystem 单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"

#include <atomic>
#include <vector>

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

TEST_CASE("ECS - 内存快照还原、增量 Transform 改写检测与 CopyEntityFrom") {
    World world;
    const Entity parent = world.CreateEntity("ParentSnap");
    const Entity child = world.CreateEntity("ChildSnap");
    REQUIRE(world.SetParent(child, parent));
    world.GetComponent<TransformComponent>(parent)->position = Vec3(3.0f, 0.0f, 0.0f);
    world.GetComponent<TransformComponent>(child)->position = Vec3(0.0f, 2.0f, 0.0f);
    TransformSystem::UpdateAll(world);

    // 不显式置 dirty，直接修改 position 也必须触发递增传播
    world.GetComponent<TransformComponent>(parent)->position.x = 7.0f;
    TransformSystem::UpdateAll(world);
    CHECK(world.GetComponent<TransformComponent>(child)->GetWorldPosition().x == doctest::Approx(7.0f));

    // 生成内存级快照，修改世界后还原，实体句柄必须保持存活且数据回滚
    const auto snap = world.CreateSnapshot();
    world.GetComponent<TransformComponent>(parent)->position.x = 99.0f;
    const Entity temp = world.CreateEntity("Temporary");
    world.DestroyEntity(child);
    REQUIRE_FALSE(world.IsAlive(child));

    world.RestoreSnapshot(snap);
    CHECK_FALSE(world.IsAlive(temp));
    REQUIRE(world.IsAlive(parent));
    REQUIRE(world.IsAlive(child));
    CHECK(world.GetComponent<TransformComponent>(parent)->position.x == doctest::Approx(7.0f));
    CHECK(world.FindEntityByUuid(world.GetComponent<TagComponent>(child)->uuid) == child);

    // 测试 CopyEntityFrom 与 ForEach
    const Entity cloned = world.CreateEntity("Cloned");
    world.AddComponent<LightComponent>(parent).intensity = 5.5f;
    world.CopyEntityFrom(world, parent, cloned, true);
    CHECK(world.GetComponent<TagComponent>(cloned)->name == "Cloned");
    REQUIRE(world.HasComponent<LightComponent>(cloned));
    CHECK(world.GetComponent<LightComponent>(cloned)->intensity == doctest::Approx(5.5f));

    int lightCount = 0;
    world.ForEach<TransformComponent, LightComponent>([&](Entity, TransformComponent&, LightComponent& l) {
        if (l.intensity > 5.0f) ++lightCount;
    });
    CHECK(lightCount == 2);
}

TEST_CASE("ECS-01 - 非递归销毁父实体后子孙 Transform 缓存标脏并恢复独立世界坐标") {
    World world;
    Entity parent = world.CreateEntity("Parent");
    world.GetComponent<TransformComponent>(parent)->position = Vec3(10.0f, 0.0f, 0.0f);

    Entity child = world.CreateEntity("Child");
    world.GetComponent<TransformComponent>(child)->position = Vec3(1.0f, 2.0f, 3.0f);
    world.SetParent(child, parent);

    Entity grandChild = world.CreateEntity("GrandChild");
    world.GetComponent<TransformComponent>(grandChild)->position = Vec3(0.0f, 5.0f, 0.0f);
    world.SetParent(grandChild, child);

    TransformSystem::UpdateAll(world);
    CHECK(glm::length(world.GetComponent<TransformComponent>(child)->GetWorldPosition() - Vec3(11.0f, 2.0f, 3.0f)) < 1e-4f);
    CHECK(glm::length(world.GetComponent<TransformComponent>(grandChild)->GetWorldPosition() - Vec3(11.0f, 7.0f, 3.0f)) < 1e-4f);

    world.DestroyEntity(parent, false);
    TransformSystem::UpdateAll(world);

    CHECK(world.GetParent(child).IsNull());
    CHECK(glm::length(world.GetComponent<TransformComponent>(child)->GetWorldPosition() - Vec3(1.0f, 2.0f, 3.0f)) < 1e-4f);
    CHECK(glm::length(world.GetComponent<TransformComponent>(grandChild)->GetWorldPosition() - Vec3(1.0f, 7.0f, 3.0f)) < 1e-4f);
}

TEST_CASE("ECS-02: 可变与 const ForEach 零分配遍历与局部匹配") {
    World world;
    for (int i = 0; i < 1000; ++i) {
        Entity e = world.CreateEntity("E_" + std::to_string(i));
        world.GetComponent<TransformComponent>(e)->position = Vec3(static_cast<float>(i), 0.0f, 0.0f);
        if ((i % 2) == 0) {
            auto& mr = world.AddComponent<MeshRendererComponent>(e);
            mr.visible = (i % 4) == 0;
        }
        if ((i % 5) == 0) {
            world.AddComponent<LightComponent>(e).intensity = 2.0f;
        }
    }

    int mutCount = 0;
    world.ForEach<TransformComponent, MeshRendererComponent, LightComponent>(
        [&](Entity, TransformComponent& tf, MeshRendererComponent& mr, LightComponent& lc) {
            if (mr.visible) {
                lc.intensity += 1.0f;
                tf.position.y = 1.0f;
                ++mutCount;
            }
        }
    );
    CHECK(mutCount == 50); // i % 20 == 0 -> 1000 / 20 = 50

    const World& cWorld = world;
    int constCount = 0;
    float sumIntensity = 0.0f;
    cWorld.ForEach<TransformComponent, LightComponent>(
        [&](Entity, const TransformComponent&, const LightComponent& lc) {
            ++constCount;
            sumIntensity += lc.intensity;
        }
    );
    CHECK(constCount == 200);
    CHECK(sumIntensity == doctest::Approx(200.0f * 2.0f + 50.0f * 1.0f));
}

TEST_CASE("PERS-02: 20k 实体 PlayMode 快照移动恢复免二次深拷贝") {
    World world;
    std::vector<Entity> ents;
    ents.reserve(20000);
    for (int i = 0; i < 20000; ++i) {
        Entity e = world.CreateEntity("Ent_" + std::to_string(i));
        world.GetComponent<TransformComponent>(e)->position = Vec3(static_cast<float>(i), 1.0f, 2.0f);
        world.AddComponent<MeshRendererComponent>(e).primitive = PrimitiveMeshType::Cube;
        ents.push_back(e);
    }

    World::WorldSnapshot snap = world.CreateSnapshot();

    // 模拟 PlayMode 运行期大量变更与销毁
    for (int i = 0; i < 5000; ++i) {
        world.GetComponent<TransformComponent>(ents[i])->position = Vec3(999.0f, -50.0f, 0.0f);
        world.DestroyEntity(ents[10000 + i]);
    }
    CHECK(world.GetAliveEntities().size() == 15000u);

    world.RestoreSnapshotMove(std::move(snap));
    CHECK(world.GetAliveEntities().size() == 20000u);
    CHECK(world.IsAlive(ents[12345]));
    CHECK(world.GetComponent<TransformComponent>(ents[42])->position.x == doctest::Approx(42.0f));
}

TEST_CASE("T3-05: JobSystem 三级优先级、零 future Dispatch/WaitCounter 与 JobGraph DAG") {
    using namespace vipterra;
    auto& js = JobSystem::Instance();
    js.Initialize(4);

    // 1. Dispatch + WaitCounter 10k 任务零丢包并发压测
    {
        std::atomic<int> counter{0};
        std::atomic<int> sum{0};
        for (int i = 0; i < 10000; ++i) {
            js.Dispatch(JobPriority::Normal, [&sum]() {
                sum.fetch_add(1, std::memory_order_relaxed);
            }, &counter);
        }
        js.WaitCounter(counter);
        CHECK(counter.load() == 0);
        CHECK(sum.load() == 10000);
    }

    // 2. 嵌套 WaitCounter 协同调度无死锁
    {
        std::atomic<int> outerCounter{0};
        std::atomic<int> innerSum{0};
        for (int i = 0; i < 8; ++i) {
            js.Dispatch(JobPriority::High, [&js, &innerSum]() {
                std::atomic<int> innerCounter{0};
                for (int k = 0; k < 16; ++k) {
                    js.Dispatch(JobPriority::Low, [&innerSum]() {
                        innerSum.fetch_add(1, std::memory_order_relaxed);
                    }, &innerCounter);
                }
                js.WaitCounter(innerCounter);
            }, &outerCounter);
        }
        js.WaitCounter(outerCounter);
        CHECK(innerSum.load() == 128);
    }

    // 3. JobGraph 菱形 DAG 拓扑执行顺序 + 环检测
    {
        JobGraph graph;
        std::vector<int> order;
        std::mutex orderMtx;
        auto pushOrder = [&](int v) {
            std::lock_guard<std::mutex> lk(orderMtx);
            order.push_back(v);
        };
        const auto n0 = graph.AddNode("Root", [&]() { pushOrder(0); }, JobPriority::High);
        const auto n1 = graph.AddNode("BranchA", [&]() { pushOrder(1); });
        const auto n2 = graph.AddNode("BranchB", [&]() { pushOrder(2); });
        const auto n3 = graph.AddNode("Join", [&]() { pushOrder(3); }, JobPriority::High);
        CHECK(graph.AddDependency(n0, n1));
        CHECK(graph.AddDependency(n0, n2));
        CHECK(graph.AddDependency(n1, n3));
        CHECK(graph.AddDependency(n2, n3));
        REQUIRE(graph.Execute(js));
        REQUIRE(order.size() == 4u);
        CHECK(order.front() == 0);
        CHECK(order.back() == 3);

        // 构造环应被安全拒绝
        CHECK(graph.AddDependency(n3, n0));
        CHECK(!graph.Execute(js));
    }
}

TEST_CASE("T3-10: FrameProfiler 细分统计、显存/流式遥测与 JSON 导出") {
    auto& prof = vipterra::FrameProfiler::Instance();
    prof.Reset();

    for (int i = 0; i < 10; ++i) {
        prof.BeginFrame();
        {
            VIPTERRA_PROFILE_SCOPE(vipterra::ProfileBucket::Physics);
            volatile int acc = 0;
            for (int k = 0; k < 2000; ++k) acc += k;
            (void)acc;
        }
        prof.AddSample(vipterra::ProfileBucket::GpuWait, 0.25f);
        prof.SetGpuMemoryBytes(64ull * 1024ull * 1024ull);
        prof.SetStreamingBudgetStats(1.15f, 3u, 12u);
        prof.EndFrame();
    }

    const auto stats = prof.ComputeStats();
    CHECK(stats.sampleCount == 10u);
    CHECK(stats.rssBytes > 0u);
    CHECK(stats.gpuMemoryBytes == 64ull * 1024ull * 1024ull);
    CHECK(stats.streamPendingAsync == 3u);
    CHECK(stats.streamLoadedCells == 12u);
    CHECK(stats.p95Ms >= stats.p50Ms);
    CHECK(stats.p99Ms >= stats.p95Ms);
    CHECK(prof.GetLastBucketMs(vipterra::ProfileBucket::GpuWait) == doctest::Approx(0.25f));
    CHECK(std::string(vipterra::FrameProfiler::BucketName(vipterra::ProfileBucket::GpuWait)) == "GpuWait");

    const std::string json = prof.DumpSummaryJson();
    CHECK(json.find("\"GpuWait\"") != std::string::npos);
    CHECK(json.find("\"gpuMemoryBytes\"") != std::string::npos);
    CHECK(json.find("\"streamLoadedCells\"") == std::string::npos); // nested under streaming.loadedCells
    CHECK(json.find("\"loadedCells\"") != std::string::npos);
    CHECK(json.find("\"onePercentLowFps\"") != std::string::npos);
}
