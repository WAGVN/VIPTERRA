/**
 * @file test_core.cpp
 * @brief 核心基础层单元测试（Log / Clock / EventBus / FileSystem / Uuid）
 */

#include <doctest/doctest.h>

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/Clock.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/RegionPersistence.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/core/Types.h"
#include "vipterra/core/Uuid.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unordered_set>
#include <vector>

using namespace vipterra;

struct SampleEvent {
    int value = 0;
};

TEST_CASE("Core - Uuid 唯一性与十六进制往返转换") {
    std::unordered_set<Uuid> seen;
    for (int i = 0; i < 1000; ++i) {
        const Uuid id = Uuid::Generate();
        CHECK(id.IsValid());
        CHECK(seen.insert(id).second);
    }

    const Uuid orig = Uuid::Generate();
    const std::string hex = orig.ToHexString();
    CHECK(hex.size() == 16);
    CHECK(Uuid::FromHexString(hex) == orig);
}

TEST_CASE("Core - Clock 手动步进与时间缩放") {
    Clock clock;
    clock.SetTimeScale(2.0f);
    clock.StepManual(0.5f);

    CHECK(clock.UnscaledDeltaTime() == doctest::Approx(0.5f));
    CHECK(clock.DeltaTime() == doctest::Approx(1.0f));
    CHECK(clock.ElapsedTime() == doctest::Approx(1.0));
    CHECK(clock.FrameCount() == 1);

    clock.Reset();
    CHECK(clock.FrameCount() == 0);
    CHECK(clock.ElapsedTime() == doctest::Approx(0.0));
}

TEST_CASE("Core - EventBus 订阅、发布与取消订阅") {
    EventBus bus;
    int received = 0;
    const auto subId = bus.Subscribe<SampleEvent>([&](const SampleEvent& e) {
        received += e.value;
    });

    bus.Publish(SampleEvent{7});
    CHECK(received == 7);

    bus.Unsubscribe<SampleEvent>(subId);
    bus.Publish(SampleEvent{10});
    CHECK(received == 7);
}

TEST_CASE("Core - Logger 回调捕获与级别过滤") {
    Logger& logger = Logger::Instance();
    logger.ClearHistory();
    logger.SetMinLevel(LogLevel::Info);

    int captured = 0;
    const auto sinkId = logger.AddSink([&](const LogEntry& entry) {
        if (entry.category == "UnitTest") {
            ++captured;
        }
    });

    VIPTERRA_LOG_TRACE("UnitTest", "should be filtered");
    VIPTERRA_LOG_INFO("UnitTest", "hello ", 123);
    VIPTERRA_LOG_WARN("UnitTest", "warning message");

    CHECK(captured == 2);
    logger.RemoveSink(sinkId);
}

TEST_CASE("Core - FileSystem 读写与哈希一致性") {
    const std::string tmpPath = "test_output/core_fs_check.txt";
    const std::string payload = "VIPTERRA 跨平台 UTF-8 文本测试";

    REQUIRE(FileSystem::WriteTextFile(tmpPath, payload));
    CHECK(FileSystem::Exists(tmpPath));

    std::string readBack;
    REQUIRE(FileSystem::ReadTextFile(tmpPath, readBack));
    CHECK(readBack == payload);

    CHECK(FileSystem::HashString64("abc") == FileSystem::HashString64("abc"));
    CHECK(FileSystem::HashString64("abc") != FileSystem::HashString64("abd"));

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Core - JobSystem ParallelFor 与嵌套 Submit 无死锁") {
    JobSystem::Instance().Initialize(2);
    std::vector<int> values(1000, 0);
    JobSystem::Instance().ParallelFor(values.size(), 64, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            values[i] = static_cast<int>(i * 2 + 1);
        }
    });
    for (std::size_t i = 0; i < values.size(); ++i) {
        REQUIRE(values[i] == static_cast<int>(i * 2 + 1));
    }

    auto fut = JobSystem::Instance().Submit([]() { return 42; });
    while (fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        JobSystem::Instance().HelpExecuteOne();
    }
    CHECK(fut.get() == 42);
}

TEST_CASE("Core - EventBus PublishBatch 与 Logger CopyHistoryDelta") {
    EventBus bus;
    int sum = 0;
    EventSubscriptionId selfId = 0;
    selfId = bus.Subscribe<SampleEvent>([&](const SampleEvent& e) {
        sum += e.value;
        if (e.value == 3) {
            bus.Unsubscribe<SampleEvent>(selfId);
        }
    });

    const std::vector<SampleEvent> batch = {{1}, {2}, {3}, {4}};
    bus.PublishBatch(batch);
    // 同批次快照明确保护四次触发，下一批才彻底移除
    CHECK(sum == 10);
    bus.Publish(SampleEvent{99});
    CHECK(sum == 10);

    Logger& logger = Logger::Instance();
    logger.ClearHistory();
    logger.SetMinLevel(LogLevel::Info);
    int evalCount = 0;
    auto makeStr = [&]() -> const char* {
        ++evalCount;
        return "trace";
    };
    VIPTERRA_LOG_TRACE("DeltaTest", makeStr());
    CHECK(evalCount == 0); // 过滤日志绝不应求值参数表达式

    std::vector<LogEntry> delta;
    std::uint64_t seq = logger.CopyHistoryDelta(0, delta);
    CHECK(delta.empty());

    VIPTERRA_LOG_INFO("DeltaTest", "first");
    VIPTERRA_LOG_WARN("DeltaTest", "second");
    seq = logger.CopyHistoryDelta(seq, delta);
    REQUIRE(delta.size() == 2);
    CHECK(delta[0].message == "first");
    CHECK(delta[1].message == "second");

    const std::uint64_t prevSeq = seq;
    seq = logger.CopyHistoryDelta(seq, delta);
    CHECK(seq == prevSeq);
    CHECK(delta.empty());
}

TEST_CASE("Core - AABB 包围盒计算") {
    AABB box;
    CHECK_FALSE(box.valid);
    box.Expand(Vec3(-1.0f, 0.0f, -2.0f));
    box.Expand(Vec3(3.0f, 4.0f, 2.0f));
    CHECK(box.valid);
    CHECK(box.Center().x == doctest::Approx(1.0f));
    CHECK(box.Center().y == doctest::Approx(2.0f));
    CHECK(box.Center().z == doctest::Approx(0.0f));
    CHECK(box.Extents().x == doctest::Approx(2.0f));
}

TEST_CASE("Core Regression: JobSystem exception safety & restart, UTF-8 atomic RegionArchive recovery, transformless parent, normal map mips") {
    namespace fs = std::filesystem;

    // 1. JobSystem Dispatch 异常安全隔离 + ParallelFor 重抛异常 + Shutdown/Initialize 往返
    {
        JobSystem::Instance().Initialize(2);
        std::atomic<int> errCounter{0};
        JobSystem::Instance().Dispatch(JobPriority::Normal, []() {
            throw std::runtime_error("intentional dispatch error");
        }, &errCounter);
        JobSystem::Instance().WaitCounter(errCounter);

        std::atomic<int> okCounter{0};
        int okVal = 0;
        JobSystem::Instance().Dispatch(JobPriority::Normal, [&]() { okVal = 77; }, &okCounter);
        JobSystem::Instance().WaitCounter(okCounter);
        CHECK(okVal == 77);

        CHECK_THROWS_AS(
            JobSystem::Instance().ParallelFor(100, 10, [](std::size_t begin, std::size_t) {
                if (begin == 0) throw std::runtime_error("parallel chunk fail");
            }),
            std::runtime_error
        );

        JobSystem::Instance().Shutdown();
        JobSystem::Instance().Initialize(2);
        CHECK(JobSystem::Instance().Submit([]() { return 123; }).get() == 123);
    }

    // 2. SaveSystem 并发异步写入同一文件（独立 temp 序列号）与 RegionArchive UTF-8 目录崩溃恢复
    const fs::path regDir = fs::u8path("test_output/区域存档_UTF8");
    std::error_code ec;
    fs::remove_all(regDir, ec);
    fs::create_directories(regDir, ec);
    {
        const std::string concurrentPath = (regDir / "slot.vsav").u8string();
        std::vector<std::future<Result>> futs;
        for (int i = 0; i < 8; ++i) {
            std::vector<std::uint8_t> bytes(128u, static_cast<std::uint8_t>(i));
            futs.push_back(SaveSystem::SaveBinaryAsync(concurrentPath, 2u, std::move(bytes)));
        }
        for (auto& f : futs) {
            CHECK(f.get().ok);
        }

        // 构造有效 *.vreg.12.tmp 与截断 *.vreg.99.tmp
        const std::string baseReg = (regDir / "r.0.0.vreg").u8string();
        RegionRecord rec;
        rec.kind = RegionRecordKind::VoxelChunk;
        rec.localX = 1;
        rec.localZ = 1;
        rec.schemaVersion = 1u;
        rec.payload = {11, 22, 33, 44};
        REQUIRE(RegionArchive::WriteRegionFileAtomic(baseReg, 0, 0, {rec}));
        fs::rename(fs::u8path(baseReg), fs::u8path(baseReg + ".12.tmp"), ec);
        REQUIRE(!ec);
        {
            std::ofstream bad(fs::u8path(baseReg + ".99.tmp"), std::ios::binary | std::ios::trunc);
            const char junk[8] = {'V', 'R', 'E', 'G', 1, 0, 0, 0};
            bad.write(junk, sizeof(junk));
        }

        RegionArchive archive;
        REQUIRE(archive.OpenAndRecoverDirectory(regDir.u8string()));
        CHECK(archive.GetRecoveredTmpCount() == 1u);
        CHECK(archive.GetDiscardedCorruptTmpCount() == 1u);
        RegionRecord got;
        REQUIRE(archive.GetRecord(RegionRecordKind::VoxelChunk, 1, 1, got));
        CHECK(got.payload == rec.payload);
    }

    // 3. TransformSystem 子节点挂在无 TransformComponent 的存活父节点下仍应更新世界矩阵
    {
        World world;
        Entity parentNoTf = world.CreateEntity("NoTfParent");
        world.RemoveComponent<TransformComponent>(parentNoTf);
        Entity child = world.CreateEntity("ChildWithTf");
        world.SetParent(child, parentNoTf);
        world.GetComponent<TransformComponent>(child)->position = Vec3(3.0f, 4.0f, 5.0f);
        world.GetComponent<TransformComponent>(child)->InvalidateLocalCache();
        TransformSystem::UpdateAll(world);
        const Vec3 wp = world.GetComponent<TransformComponent>(child)->GetWorldPosition();
        CHECK(wp.x == doctest::Approx(3.0f));
        CHECK(wp.y == doctest::Approx(4.0f));
        CHECK(wp.z == doctest::Approx(5.0f));
    }

    // 4. AssetManager 法线 Mip 标记 + 析构安全等待后台 Prefetch
    {
        const std::string normPath = (regDir / "normal_test.png").u8string();
        std::vector<std::uint8_t> pixels(8u * 8u * 4u, 255u);
        for (std::size_t i = 0; i < 64u; ++i) {
            pixels[i * 4u + 0] = 128u;
            pixels[i * 4u + 1] = 128u;
            pixels[i * 4u + 2] = 255u;
        }
        REQUIRE(ImageIO::SavePngRGBA8(normPath, 8, 8, pixels.data()));

        AssetManager assets;
        auto img = assets.GetTexture(normPath, false, true);
        REQUIRE(static_cast<bool>(img));
        CHECK(img->isNormalMap);
        CHECK(!img->prebuiltMips.empty());
        (void)assets.PrefetchTextureAsync(normPath + "_missing.png", false, true);
    }

    fs::remove_all("test_output", ec);
}

TEST_CASE("Core Regression: JobSystem empty DispatchBatch/JobGraph cycle & FileSystem subpath rejection") {
    JobSystem& js = JobSystem::Instance();
    js.Initialize(2);

    // 1. DispatchBatch(0) 空任务批不应死锁或出错
    {
        std::vector<std::function<void()>> emptyTasks;
        std::atomic<int> counter{0};
        CHECK(js.DispatchBatch(JobPriority::Normal, emptyTasks, &counter));
        js.WaitCounter(counter);
        CHECK(counter.load() == 0);
    }

    // 2. JobGraph 自环及多节点环依赖必须被拒绝（不死锁且 Execute 返回 false）
    {
        JobGraph selfLoop;
        const auto a = selfLoop.AddNode("A", []() {});
        CHECK_FALSE(selfLoop.AddDependency(a, a));

        JobGraph cycle;
        const auto n0 = cycle.AddNode("N0", []() {});
        const auto n1 = cycle.AddNode("N1", []() {});
        const auto n2 = cycle.AddNode("N2", []() {});
        CHECK(cycle.AddDependency(n0, n1));
        CHECK(cycle.AddDependency(n1, n2));
        CHECK(cycle.AddDependency(n2, n0));
        CHECK_FALSE(cycle.Execute(js));
    }

    // 3. engine:// 与 project:// 目录穿越路径安全拒绝
    CHECK(FileSystem::ResolveEnginePath("engine://../secret.txt").empty());
    CHECK(FileSystem::ResolveEnginePath("engine://shaders/../../secret.txt").empty());
    CHECK(FileSystem::ResolveAssetPath("project://../../escape.txt").empty());
    CHECK(FileSystem::ResolveAssetPath("project:///abs/escape.txt").empty());
}
