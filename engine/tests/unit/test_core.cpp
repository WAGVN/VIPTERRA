/**
 * @file test_core.cpp
 * @brief 核心基础层单元测试（Log / Clock / EventBus / FileSystem / Uuid）
 */

#include <doctest/doctest.h>

#include "vipterra/core/Clock.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Types.h"
#include "vipterra/core/Uuid.h"

#include <unordered_set>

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
