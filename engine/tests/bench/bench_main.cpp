/**
 * @file bench_main.cpp
 * @brief VIPTERRA 固定种子多维度性能基准套件（ECS / EventBus / Log / Voxel / Physics / Net / Serialization / Render）
 */

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/net/ReplicationSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/terrain/TerrainSystem.h"
#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/world/WorldStreamer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using namespace vipterra;
namespace fs = std::filesystem;

namespace {

struct BenchMetric {
    std::string name;
    double valueMs = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    std::uint64_t rssBytes = 0;
    std::uint32_t iterations = 1;
    std::vector<double> samples;
    std::uint32_t draws = 0;
    std::uint32_t skinnedDraws = 0;
    std::uint32_t skinnedMeshes = 0;
    std::uint32_t activeBodies = 0;
    std::uint64_t uploadBytes = 0;
    double gpuMs = 0.0;
    std::string note;
};

template <typename Fn>
double MeasureMs(Fn&& fn) {
    const auto t0 = std::chrono::steady_clock::now();
    fn();
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void ComputePercentiles(std::vector<double> samples, double& outP50, double& outP95, double& outP99) {
    if (samples.empty()) {
        outP50 = outP95 = outP99 = 0.0;
        return;
    }
    std::sort(samples.begin(), samples.end());
    auto pick = [&](double q) {
        const std::size_t idx = std::min<std::size_t>(
            samples.size() - 1u,
            static_cast<std::size_t>(q * static_cast<double>(samples.size() - 1u))
        );
        return samples[idx];
    };
    outP50 = pick(0.50);
    outP95 = pick(0.95);
    outP99 = pick(0.99);
}

BenchMetric MakeMetricFromSamples(
    const std::string& name,
    const std::vector<double>& samples,
    std::uint64_t rssBytes,
    const std::string& note = {}
) {
    BenchMetric m;
    m.name = name;
    m.samples = samples;
    m.iterations = static_cast<std::uint32_t>(samples.size());
    m.rssBytes = rssBytes;
    m.note = note;
    ComputePercentiles(samples, m.valueMs, m.p95Ms, m.p99Ms);
    return m;
}

} // namespace

int main(int argc, char** argv) {
    std::string jsonOutPath;
    std::string filterSubstr;
    std::string thresholdsPath;
    std::string baselinePath;
    double maxRegressionPct = 5.0;
    int repeats = 5;
    bool cpuOnly = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--json-out" && i + 1 < argc) {
            jsonOutPath = argv[++i];
        } else if (arg == "--filter" && i + 1 < argc) {
            filterSubstr = argv[++i];
        } else if (arg == "--check-thresholds" && i + 1 < argc) {
            thresholdsPath = argv[++i];
        } else if (arg == "--compare-baseline" && i + 1 < argc) {
            baselinePath = argv[++i];
        } else if (arg == "--max-regression-pct" && i + 1 < argc) {
            maxRegressionPct = std::max(0.0, std::atof(argv[++i]));
        } else if (arg == "--repeats" && i + 1 < argc) {
            repeats = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--cpu-only") {
            cpuOnly = true;
        }
    }
    auto wantsBench = [&](const char* group) -> bool {
        return filterSubstr.empty() || std::string(group).find(filterSubstr) != std::string::npos;
    };

    Logger::Instance().SetMinLevel(LogLevel::Warn);
    std::vector<BenchMetric> metrics;

    // 1. ECS 10k 实体基准（repeats 次独立世界测量）
    {
        std::vector<double> createSamples, tfSamples, viewSamples, uuidSamples, destroySamples;
        std::uint64_t rss = 0;
        std::size_t viewCount = 0;
        for (int r = 0; r < repeats; ++r) {
            World world;
            std::vector<Entity> entities;
            entities.reserve(10000);
            std::vector<Uuid> uuids;
            uuids.reserve(10000);

            createSamples.push_back(MeasureMs([&]() {
                for (int i = 0; i < 10000; ++i) {
                    Entity e = world.CreateEntity("E_" + std::to_string(i));
                    auto* tf = world.GetComponent<TransformComponent>(e);
                    tf->position = Vec3(static_cast<float>(i % 100), 0.0f, static_cast<float>(i / 100));
                    if ((i % 2) == 0) {
                        auto& mr = world.AddComponent<MeshRendererComponent>(e);
                        mr.primitive = PrimitiveMeshType::Cube;
                    }
                    entities.push_back(e);
                    uuids.push_back(world.GetComponent<TagComponent>(e)->uuid);
                }
            }));

            for (int it = 0; it < 10; ++it) {
                if (it == 5) {
                    for (int k = 0; k < 100; ++k) {
                        world.GetComponent<TransformComponent>(entities[k])->position.y += 0.1f;
                    }
                }
                tfSamples.push_back(MeasureMs([&]() {
                    TransformSystem::UpdateAll(world);
                }));
            }

            viewSamples.push_back(MeasureMs([&]() {
                const auto v = world.View<TransformComponent, MeshRendererComponent>();
                viewCount += v.size();
            }));

            uuidSamples.push_back(MeasureMs([&]() {
                for (int it = 0; it < 500; ++it) {
                    Entity found = world.FindEntityByUuid(uuids[static_cast<std::size_t>(it * 17) % uuids.size()]);
                    if (found.IsNull()) std::abort();
                }
            }));

            destroySamples.push_back(MeasureMs([&]() {
                for (int i = 0; i < 2000; ++i) {
                    world.DestroyEntity(entities[static_cast<std::size_t>(i)]);
                }
            }));
            rss = FrameProfiler::GetProcessRssBytes();
        }

        metrics.push_back(MakeMetricFromSamples("ECS.Create10k", createSamples, rss));
        metrics.push_back(MakeMetricFromSamples("ECS.TransformUpdate10k", tfSamples, rss, "10 iters/repeat"));
        metrics.push_back(MakeMetricFromSamples("ECS.View10k", viewSamples, rss, "total=" + std::to_string(viewCount)));
        metrics.push_back(MakeMetricFromSamples("ECS.FindUuid500", uuidSamples, rss));
        metrics.push_back(MakeMetricFromSamples("ECS.Destroy2k", destroySamples, rss));
    }

    // 2. EventBus & Logger 吞吐基准
    {
        struct DummyEvent { int value = 0; };
        std::vector<double> busSamples, logSamples;
        std::uint64_t sum = 0;
        for (int r = 0; r < repeats; ++r) {
            EventBus bus;
            bus.Subscribe<DummyEvent>([&](const DummyEvent& ev) { sum += static_cast<std::uint64_t>(ev.value); });
            busSamples.push_back(MeasureMs([&]() {
                for (int i = 0; i < 10000; ++i) {
                    bus.Publish(DummyEvent{i});
                }
            }));
        }
        metrics.push_back(MakeMetricFromSamples("EventBus.Publish10k", busSamples, FrameProfiler::GetProcessRssBytes(), "sum=" + std::to_string(sum)));

        Logger::Instance().SetConsoleEnabled(false);
        Logger::Instance().SetMinLevel(LogLevel::Info);
        for (int r = 0; r < repeats; ++r) {
            Logger::Instance().ClearHistory();
            logSamples.push_back(MeasureMs([&]() {
                for (int i = 0; i < 2500; ++i) {
                    VIPTERRA_LOG_INFO("Bench", "Log message payload #", i);
                }
            }));
        }
        Logger::Instance().ClearHistory();
        Logger::Instance().SetMinLevel(LogLevel::Warn);
        Logger::Instance().SetConsoleEnabled(true);
        metrics.push_back(MakeMetricFromSamples("Logger.Log2500", logSamples, FrameProfiler::GetProcessRssBytes()));
    }

    // 3. Voxel 6x6 生成 / 光照 / 网格同步（CPU-only 与 Full Renderer+Jolt 对照）
    {
        std::vector<double> genSamples, lightSamples, syncCpuSamples, editCpuSamples, raySamples;
        std::uint64_t rssCpu = 0;
        int hits = 0;
        for (int r = 0; r < repeats; ++r) {
            VoxelWorld voxels;
            AssetManager assets;
            World ecsWorld;
            voxels.BuildDefaultAtlas(assets, nullptr);

            genSamples.push_back(MeasureMs([&]() {
                for (int cz = -3; cz < 3; ++cz) {
                    for (int cx = -3; cx < 3; ++cx) {
                        voxels.GenerateChunkTerrain(cx, cz, 2026u);
                    }
                }
            }));
            lightSamples.push_back(MeasureMs([&]() {
                voxels.RecomputeAllLighting();
            }));
            syncCpuSamples.push_back(MeasureMs([&]() {
                voxels.SyncToWorld(ecsWorld, assets, nullptr, nullptr);
            }));

            for (int i = 0; i < 5; ++i) {
                const int wx = (i % 8) - 4;
                const int wz = (i / 8) - 1;
                const BlockId id = ((i + r) % 2 == 0) ? 16 : 1;
                editCpuSamples.push_back(MeasureMs([&]() {
                    voxels.SetBlock(wx, 45, wz, id);
                    voxels.SyncToWorld(ecsWorld, assets, nullptr, nullptr);
                }));
            }
            if (r == 0) {
                raySamples.push_back(MeasureMs([&]() {
                    for (int i = 0; i < 1000; ++i) {
                        const auto h = voxels.Raycast(Vec3(0.5f, 80.0f, 0.5f), Vec3(0.1f, -1.0f, 0.05f), 96.0f);
                        if (h.hit) ++hits;
                    }
                }));
            }
            rssCpu = FrameProfiler::GetProcessRssBytes();
        }
        metrics.push_back(MakeMetricFromSamples("Voxel.Gen36Chunks", genSamples, rssCpu));
        metrics.push_back(MakeMetricFromSamples("Voxel.Relight36Chunks", lightSamples, rssCpu));
        metrics.push_back(MakeMetricFromSamples("Voxel.Sync36Chunks_CpuOnly", syncCpuSamples, rssCpu, "renderer=nullptr, physics=nullptr"));
        metrics.push_back(MakeMetricFromSamples("Voxel.SingleEditSync_CpuOnly", editCpuSamples, rssCpu, "renderer=nullptr, physics=nullptr"));
        metrics.push_back(MakeMetricFromSamples("Voxel.Raycast1k", raySamples, rssCpu, "hits=" + std::to_string(hits)));

        if (!cpuOnly) {
            VulkanContext vk;
            VulkanContextConfig vcfg;
            vcfg.headless = true;
            vcfg.enableValidation = false;
            if (vk.Initialize(nullptr, vcfg)) {
                AssetManager assets;
                SceneRenderer renderer;
                PhysicsWorld physics;
                if (renderer.Initialize(&vk, &assets, 1280, 720) && physics.Initialize(nullptr, &assets)) {
                    std::vector<double> syncFullSamples, editFullSamples;
                    std::uint64_t rssFull = 0;
                    for (int r = 0; r < repeats; ++r) {
                        VoxelWorld voxels;
                        World ecsWorld;
                        voxels.BuildDefaultAtlas(assets, &renderer);
                        for (int cz = -3; cz < 3; ++cz) {
                            for (int cx = -3; cx < 3; ++cx) {
                                voxels.GenerateChunkTerrain(cx, cz, 2026u);
                            }
                        }
                        voxels.RecomputeAllLighting();
                        syncFullSamples.push_back(MeasureMs([&]() {
                            voxels.SyncToWorld(ecsWorld, assets, &renderer, &physics);
                        }));
                        for (int i = 0; i < 4; ++i) {
                            editFullSamples.push_back(MeasureMs([&]() {
                                voxels.SetBlock(i - 2, 45, 0, (i % 2 == 0) ? 16 : 1);
                                voxels.SyncToWorld(ecsWorld, assets, &renderer, &physics);
                            }));
                        }
                        rssFull = FrameProfiler::GetProcessRssBytes();
                        physics.ResetBodies();
                    }
                    metrics.push_back(MakeMetricFromSamples("Voxel.Sync36Chunks_FullRendererJolt", syncFullSamples, rssFull, "CPU+Jolt BVH+Mesh upload"));
                    metrics.push_back(MakeMetricFromSamples("Voxel.SingleEditSync_FullRendererJolt", editFullSamples, rssFull, "CPU+Jolt BVH+Mesh upload"));
                    physics.Shutdown();
                    renderer.Shutdown();
                }
                vk.Shutdown();
            }
        }
    }

    // 4. Physics 500 刚体 + 2k 持续活跃刚体基准
    {
        World world;
        AssetManager assets;
        EventBus bus;
        PhysicsWorld physics;
        physics.Initialize(&bus, &assets);

        Entity ground = world.CreateEntity("Ground");
        auto& gCol = world.AddComponent<ColliderComponent>(ground);
        gCol.boxHalfExtents = Vec3(200.0f, 1.0f, 200.0f);
        world.AddComponent<RigidBodyComponent>(ground).motionType = BodyMotionType::Static;

        for (int i = 0; i < 500; ++i) {
            Entity b = world.CreateEntity("Body_" + std::to_string(i));
            world.GetComponent<TransformComponent>(b)->position = Vec3(
                static_cast<float>((i % 25) - 12) * 2.0f,
                3.0f + static_cast<float>(i / 25) * 1.5f,
                static_cast<float>((i / 5) % 5) * 2.0f
            );
            world.AddComponent<ColliderComponent>(b).boxHalfExtents = Vec3(0.45f);
            world.AddComponent<RigidBodyComponent>(b).motionType = BodyMotionType::Dynamic;
        }
        const double syncMs = MeasureMs([&]() { physics.SyncBodies(world); });
        BenchMetric syncM = MakeMetricFromSamples("Physics.Sync500Bodies", {syncMs}, FrameProfiler::GetProcessRssBytes());
        syncM.activeBodies = static_cast<std::uint32_t>(physics.GetActiveBodyCount());
        metrics.push_back(syncM);

        std::vector<double> stepSamples;
        for (int f = 0; f < 60; ++f) {
            stepSamples.push_back(MeasureMs([&]() {
                physics.Step(world, 1.0f / 60.0f);
                (void)physics.DrainEvents();
            }));
        }
        BenchMetric stepM = MakeMetricFromSamples("Physics.Step500Bodies", stepSamples, FrameProfiler::GetProcessRssBytes(),
                                                "60 steps, active=" + std::to_string(physics.GetActiveBodyCount()));
        stepM.activeBodies = static_cast<std::uint32_t>(physics.GetActiveBodyCount());
        metrics.push_back(stepM);
        physics.Shutdown();

        // 2000 持续活跃动态刚体（allowSleep=false）
        World activeWorld;
        PhysicsWorld activePhys;
        activePhys.Initialize(&bus, &assets);
        Entity aGround = activeWorld.CreateEntity("AGround");
        activeWorld.AddComponent<ColliderComponent>(aGround).boxHalfExtents = Vec3(300.0f, 1.0f, 300.0f);
        activeWorld.AddComponent<RigidBodyComponent>(aGround).motionType = BodyMotionType::Static;
        for (int i = 0; i < 2000; ++i) {
            Entity b = activeWorld.CreateEntity("ABody_" + std::to_string(i));
            activeWorld.GetComponent<TransformComponent>(b)->position = Vec3(
                static_cast<float>((i % 40) - 20) * 2.2f,
                2.5f + static_cast<float>((i / 40) % 10) * 1.4f,
                static_cast<float>((i / 400)) * 2.2f
            );
            activeWorld.AddComponent<ColliderComponent>(b).boxHalfExtents = Vec3(0.4f);
            auto& rb = activeWorld.AddComponent<RigidBodyComponent>(b);
            rb.motionType = BodyMotionType::Dynamic;
            rb.allowSleep = false;
        }
        activePhys.SyncBodies(activeWorld);
        std::vector<double> activeStepSamples;
        for (int f = 0; f < 30; ++f) {
            activeStepSamples.push_back(MeasureMs([&]() {
                activePhys.Step(activeWorld, 1.0f / 60.0f);
                (void)activePhys.DrainEvents();
            }));
        }
        BenchMetric aStepM = MakeMetricFromSamples("Physics.Step2kActive", activeStepSamples, FrameProfiler::GetProcessRssBytes(),
                                                 "30 steps, allowSleep=false, active=" + std::to_string(activePhys.GetActiveBodyCount()));
        aStepM.activeBodies = static_cast<std::uint32_t>(activePhys.GetActiveBodyCount());
        metrics.push_back(aStepM);
        activePhys.Shutdown();
    }

    // 5. Network 64 KiB 可靠传输基准（本机回环零丢包）
    {
        std::vector<double> netSamples;
        bool allOk = true;
        for (int r = 0; r < repeats; ++r) {
            NetworkManager srv, cli;
            if (srv.StartServer(0, 8) && cli.Connect("127.0.0.1", srv.GetBoundPort())) {
                for (int i = 0; i < 20; ++i) {
                    srv.Poll(0.016f);
                    cli.Poll(0.016f);
                    if (srv.GetConnectedPeerCount() == 1 && cli.GetConnectedPeerCount() == 1) break;
                }
                (void)srv.DrainEvents();
                (void)cli.DrainEvents();
                std::vector<std::uint8_t> payload(65536u, 0x5Au);
                bool done = false;
                netSamples.push_back(MeasureMs([&]() {
                    cli.SendToServer(NetChannel::ReliableOrdered, payload.data(), payload.size());
                    for (int i = 0; i < 60; ++i) {
                        srv.Poll(0.016f);
                        cli.Poll(0.016f);
                        for (const auto& ev : srv.DrainEvents()) {
                            if (ev.type == NetEventType::Packet && ev.payload.size() == payload.size()) {
                                done = true;
                            }
                        }
                        if (done && cli.GetUnackedCount(0) == 0) break;
                    }
                }));
                if (!done) allOk = false;
            }
        }
        metrics.push_back(MakeMetricFromSamples("Net.Reliable64KiB", netSamples, FrameProfiler::GetProcessRssBytes(),
                                                std::string("loopback zero-loss ") + (allOk ? "ok" : "incomplete")));

        // 加密版 64KiB 可靠分片回环基准（ChaCha20-Poly1305 AEAD）
        std::vector<double> encSamples;
        bool encOk = true;
        const std::array<std::uint8_t, 32> kBenchPsk{
            1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
        };
        for (int r = 0; r < repeats; ++r) {
            NetworkManager srv, cli;
            srv.SetPreSharedKey(kBenchPsk);
            cli.SetPreSharedKey(kBenchPsk);
            if (srv.StartServer(0, 8) && cli.Connect("127.0.0.1", srv.GetBoundPort())) {
                for (int i = 0; i < 20; ++i) {
                    srv.Poll(0.016f);
                    cli.Poll(0.016f);
                    if (srv.GetConnectedPeerCount() == 1 && cli.GetConnectedPeerCount() == 1) break;
                }
                (void)srv.DrainEvents();
                (void)cli.DrainEvents();
                std::vector<std::uint8_t> payload(65536u, 0xA5u);
                bool done = false;
                encSamples.push_back(MeasureMs([&]() {
                    cli.SendToServer(NetChannel::ReliableOrdered, payload.data(), payload.size());
                    for (int i = 0; i < 60; ++i) {
                        srv.Poll(0.016f);
                        cli.Poll(0.016f);
                        for (const auto& ev : srv.DrainEvents()) {
                            if (ev.type == NetEventType::Packet && ev.payload.size() == payload.size()) done = true;
                        }
                        if (done && cli.GetUnackedCount(0) == 0) break;
                    }
                }));
                if (!done) encOk = false;
            }
        }
        metrics.push_back(MakeMetricFromSamples("Net.ReliableEncrypted64KiB", encSamples, FrameProfiler::GetProcessRssBytes(),
                                                std::string("ChaCha20-Poly1305 ") + (encOk ? "ok" : "incomplete")));

        if (wantsBench("Net")) {
            NetworkManager rSrv;
            NetLimitsConfig rLim = rSrv.GetLimits();
            rLim.maxConnectsPerIpPerSec = 128u;
            rSrv.SetLimits(rLim);
            rSrv.StartServer(0, 32);
            std::vector<std::unique_ptr<NetworkManager>> rClis(16);
            std::vector<ReplicationClient> rReps(16);
            ReplicationServer repSrv;
            ReplicationConfig rCfg;
            rCfg.maxBytesPerClientPerTick = 900u;
            repSrv.Configure(rCfg);
            for (int i = 0; i < 16; ++i) {
                rClis[i] = std::make_unique<NetworkManager>();
                rClis[i]->Connect("127.0.0.1", rSrv.GetBoundPort());
                rReps[i].Configure(rCfg);
            }
            for (int s = 0; s < 30 && rSrv.GetConnectedPeerCount() < 16; ++s) {
                rSrv.Poll(0.016f);
                for (auto& c : rClis) c->Poll(0.016f);
            }
            for (int i = 0; i < 16; ++i) {
                repSrv.RegisterEntity({static_cast<std::uint32_t>(i + 1), Vec3(static_cast<float>(i), 0.0f, 0.0f)});
                repSrv.BindClientAvatar(static_cast<std::uint32_t>(i + 1), static_cast<std::uint32_t>(i + 1));
            }
            std::vector<double> repSamples;
            for (int r = 0; r < repeats; ++r) {
                repSamples.push_back(MeasureMs([&]() {
                    for (int t = 0; t < 10; ++t) {
                        rReps[0].SendInput(*rClis[0], ClientInputCmd{static_cast<std::uint32_t>(r * 10 + t + 1), 1.0f / 30.0f, Vec3(1, 0, 0)});
                        rSrv.Poll(1.0f / 30.0f);
                        repSrv.Step(rSrv, 1.0f / 30.0f);
                        for (int i = 0; i < 16; ++i) {
                            rClis[i]->Poll(1.0f / 30.0f);
                            rReps[i].Step(*rClis[i], 1.0f / 30.0f);
                        }
                    }
                }));
            }
            metrics.push_back(MakeMetricFromSamples("Net.Replication16Clients", repSamples, FrameProfiler::GetProcessRssBytes(),
                                                    "10 ticks x 16 clients AOI + delta snapshot + prediction"));
            for (auto& c : rClis) c->Disconnect();
            rSrv.Disconnect();
        }
    }

    // 6. SceneSerializer 保存/加载 & Prefab 实例化基准
    {
        fs::create_directories("test_output/bench");
        World world;
        for (int i = 0; i < 500; ++i) {
            Entity e = world.CreateEntity("Ser_" + std::to_string(i));
            world.GetComponent<TransformComponent>(e)->position = Vec3(static_cast<float>(i), 1.0f, 0.0f);
            world.AddComponent<MeshRendererComponent>(e).primitive = PrimitiveMeshType::Cube;
        }
        const std::string scenePath = "test_output/bench/bench_scene.vscene";
        std::vector<double> saveSamples, loadSamples, prefabSamples;
        for (int r = 0; r < repeats; ++r) {
            saveSamples.push_back(MeasureMs([&]() { SceneSerializer::SaveScene(world, scenePath); }));
            World loaded;
            loadSamples.push_back(MeasureMs([&]() { SceneSerializer::LoadScene(loaded, scenePath); }));
        }
        metrics.push_back(MakeMetricFromSamples("Serializer.Save500", saveSamples, FrameProfiler::GetProcessRssBytes()));
        metrics.push_back(MakeMetricFromSamples("Serializer.Load500", loadSamples, FrameProfiler::GetProcessRssBytes()));

        Entity prefabRoot = world.CreateEntity("PrefabRoot");
        world.AddComponent<MeshRendererComponent>(prefabRoot).primitive = PrimitiveMeshType::Sphere;
        const std::string prefabPath = "test_output/bench/bench_item.vprefab";
        SceneSerializer::SavePrefab(world, prefabRoot, prefabPath);
        for (int r = 0; r < repeats; ++r) {
            World spawnWorld;
            prefabSamples.push_back(MeasureMs([&]() {
                for (int i = 0; i < 50; ++i) {
                    SceneSerializer::InstantiatePrefab(spawnWorld, prefabPath);
                }
            }));
        }
        metrics.push_back(MakeMetricFromSamples("Serializer.InstantiatePrefab50", prefabSamples, FrameProfiler::GetProcessRssBytes()));
    }

    // 6b. 开放世界 20km 分区流式穿越 + 2 级 HLOD 代理基准
    if (wantsBench("Streaming")) {
        std::vector<double> streamSamples;
        std::uint64_t rssStream = 0;
        for (int r = 0; r < repeats; ++r) {
            World sw;
            WorldStreamer streamer;
            streamer.Configure(100.0f, 1, 2, 8);
            streamer.SetCellCallbacks(
                [&](int cx, int cz, std::vector<Entity>& out) {
                    Entity e = sw.CreateEntity("S_" + std::to_string(cx) + "_" + std::to_string(cz));
                    out.push_back(e);
                },
                nullptr
            );
            for (int c = 0; c <= 200; ++c) {
                streamer.BindCellHlod(c, 0, "hlod://l1", "hlod://l2", 3.0f, 6.0f);
            }
            streamSamples.push_back(MeasureMs([&]() {
                for (int step = 0; step <= 200; ++step) {
                    streamer.Update(sw, Vec3(static_cast<float>(step) * 100.0f, 0.0f, 0.0f));
                }
            }));
            rssStream = FrameProfiler::GetProcessRssBytes();
            streamer.Clear(&sw);
        }
        metrics.push_back(MakeMetricFromSamples(
            "Streaming.Traverse20km",
            streamSamples,
            rssStream,
            "20km (201 steps, 100m cells + 2-level HLOD)"
        ));
    }

    // 6c. 4x4 km (16 Tiles, 4 级 LOD + 裙边 + 异步 Jolt HeightField) 地形构建基准
    if (wantsBench("Terrain")) {
        std::vector<double> terSamples;
        std::uint64_t rssTer = 0;
        for (int r = 0; r < repeats; ++r) {
            AssetManager assets;
            World tw;
            PhysicsWorld physics;
            physics.Initialize(nullptr, &assets);
            TerrainSystem terrainSys;
            terrainSys.SetAsyncPhysicsEnabled(true);
            TiledTerrainConfig cfg;
            cfg.tilesX = 4;
            cfg.tilesZ = 4;
            cfg.tileSize = 1000.0f;
            cfg.samplesPerTile = 64;
            terSamples.push_back(MeasureMs([&]() {
                (void)terrainSys.CreateTiledTerrain(tw, cfg, [](float wx, float wz) {
                    return 30.0f + 15.0f * std::sin(wx * 0.002f) * std::cos(wz * 0.002f);
                });
                terrainSys.Update(tw, assets, nullptr, &physics);
                terrainSys.WaitPendingPhysicsJobs(tw, &physics);
            }));
            rssTer = FrameProfiler::GetProcessRssBytes();
            physics.Shutdown();
        }
        metrics.push_back(MakeMetricFromSamples(
            "Terrain.Build4x4km",
            terSamples,
            rssTer,
            "16 tiles (4x4 km), 4 LODs + skirts + async Jolt HeightField"
        ));
    }

    // 6d. JobSystem 零 future DispatchBatch 100k 任务吞吐基准
    if (wantsBench("Jobs")) {
        auto& js = JobSystem::Instance();
        js.Initialize(0);
        std::vector<double> jobSamples;
        for (int r = 0; r < repeats; ++r) {
            std::atomic<int> counter{0};
            std::atomic<std::uint64_t> acc{0};
            std::vector<std::function<void()>> batch;
            batch.reserve(20000u);
            for (int i = 0; i < 20000; ++i) {
                batch.emplace_back([&acc]() { acc.fetch_add(1u, std::memory_order_relaxed); });
            }
            jobSamples.push_back(MeasureMs([&]() {
                js.DispatchBatch(JobPriority::Normal, batch, &counter);
                js.WaitCounter(counter);
            }));
        }
        metrics.push_back(MakeMetricFromSamples(
            "Jobs.Dispatch20kBatch",
            jobSamples,
            FrameProfiler::GetProcessRssBytes(),
            "zero-future DispatchBatch + WaitCounter"
        ));
    }

    // 6e. 500 骨骼角色并行动画评估基准（状态机 + 混合 + 蒙皮矩阵）
    if (wantsBench("Anim")) {
        fs::create_directories("test_output/bench");
        const std::string animGlb = "test_output/bench/bench_anim500.glb";
        if (GltfLoader::WriteProceduralSkinnedGlb(animGlb)) {
            AssetManager assets;
            World aw;
            AnimationSystem animSys;
            for (int i = 0; i < 500; ++i) {
                Entity e = aw.CreateEntity("Anim_" + std::to_string(i));
                aw.GetComponent<TransformComponent>(e)->position = Vec3(static_cast<float>(i % 25) * 2.0f, 0.0f, static_cast<float>(i / 25) * 2.0f);
                auto& ac = aw.AddComponent<AnimatorComponent>(e);
                ac.assetPath = animGlb;
            }
            TransformSystem::UpdateAll(aw);
            animSys.Update(aw, assets, 0.016f); // 预热加载资产
            std::vector<double> animSamples;
            for (int r = 0; r < repeats; ++r) {
                animSamples.push_back(MeasureMs([&]() {
                    animSys.Update(aw, assets, 0.016f);
                }));
            }
            metrics.push_back(MakeMetricFromSamples(
                "Anim.Eval500Actors",
                animSamples,
                FrameProfiler::GetProcessRssBytes(),
                "500 skinned actors, JobSystem::ParallelFor"
            ));
        }
    }

    // 6f. 500 NPC AI 增量空间感知 + 行为树 + RVO 导航更新基准
    if (wantsBench("AiNav")) {
        World nw;
        AiSystem ai;
        NavigationSystem nav;
        Entity player = nw.CreateEntity("BenchPlayer");
        nw.GetComponent<TagComponent>(player)->tag = "Player";
        nw.GetComponent<TransformComponent>(player)->position = Vec3(0.0f, 0.0f, 0.0f);
        auto tree = std::make_shared<BtAction>([](World&, Entity, Blackboard& bb, float) {
            bb.Set<int>("tick", bb.Get<int>("tick", 0) + 1);
            return BtStatus::Success;
        });
        for (int i = 0; i < 500; ++i) {
            Entity npc = nw.CreateEntity("Npc_" + std::to_string(i));
            nw.GetComponent<TransformComponent>(npc)->position = Vec3(
                static_cast<float>(i % 25) * 3.0f - 36.0f, 0.0f, static_cast<float>(i / 25) * 3.0f - 30.0f
            );
            auto& p = nw.AddComponent<AiPerceptionComponent>(npc);
            p.sightRange = 18.0f;
            p.perceptionInterval = 0.1f;
            auto& na = nw.AddComponent<NavAgentComponent>(npc);
            na.waypoints = {Vec3(0.0f, 0.0f, 0.0f)};
            na.hasPath = true;
            ai.AttachBehaviorTree(npc, tree);
        }
        TransformSystem::UpdateAll(nw);
        std::vector<double> aiSamples;
        for (int r = 0; r < repeats; ++r) {
            aiSamples.push_back(MeasureMs([&]() {
                ai.Update(nw, 0.016f, 0.25f);
                nav.Update(nw, nullptr, 0.016f);
            }));
        }
        metrics.push_back(MakeMetricFromSamples(
            "AiNav.Update500Npcs",
            aiSamples,
            FrameProfiler::GetProcessRssBytes(),
            "500 NPCs incremental spatial grid + BT + RVO crowd avoidance"
        ));
    }

    // 7. 无头渲染压力基准（500 静态网格 + 60 真实骨骼蒙皮 + 16 光源 + 10k 静态收集）
    if (!cpuOnly && (wantsBench("Render") || wantsBench("Scale5k"))) {
        VulkanContext vk;
        VulkanContextConfig vcfg;
        vcfg.headless = true;
        vcfg.enableValidation = false;
        if (vk.Initialize(nullptr, vcfg)) {
            AssetManager assets;
            SceneRenderer renderer;
            if (renderer.Initialize(&vk, &assets, 1280, 720)) {
                const std::string skinnedGlb = "test_output/bench/bench_skinned.glb";
                if (!GltfLoader::WriteProceduralSkinnedGlb(skinnedGlb)) {
                    std::cerr << "[BENCH ERROR] Failed to write procedural skinned GLB\n";
                    return 2;
                }

                World world;
                Entity cam = world.CreateEntity("Cam");
                world.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 15.0f, 45.0f);
                world.GetComponent<TransformComponent>(cam)->SetEulerDegrees(Vec3(-15.0f, 0.0f, 0.0f));
                world.AddComponent<CameraComponent>(cam).isPrimary = true;

                for (int i = 0; i < 16; ++i) {
                    Entity l = world.CreateEntity("Light_" + std::to_string(i));
                    auto* tf = world.GetComponent<TransformComponent>(l);
                    tf->position = Vec3(static_cast<float>((i % 4) * 12 - 18), 6.0f, static_cast<float>((i / 4) * 12 - 18));
                    auto& lc = world.AddComponent<LightComponent>(l);
                    lc.type = (i == 0) ? LightType::Directional : LightType::Point;
                    lc.castShadows = (i == 0);
                    if (i == 0) tf->SetEulerDegrees(Vec3(-45.0f, 35.0f, 0.0f));
                }

                for (int i = 0; i < 500; ++i) {
                    Entity m = world.CreateEntity("Mesh_" + std::to_string(i));
                    world.GetComponent<TransformComponent>(m)->position = Vec3(
                        static_cast<float>((i % 25) - 12) * 2.5f,
                        0.5f,
                        static_cast<float>((i / 25) - 10) * 2.5f
                    );
                    auto& mr = world.AddComponent<MeshRendererComponent>(m);
                    mr.primitive = (i % 3 == 0) ? PrimitiveMeshType::Cube : ((i % 3 == 1) ? PrimitiveMeshType::Sphere : PrimitiveMeshType::Cylinder);
                    mr.material.baseColorFactor = Vec4(0.8f, 0.6f, 0.4f, 1.0f);
                }

                for (int i = 0; i < 60; ++i) {
                    Entity sk = assets.ImportGltfIntoWorld(world, skinnedGlb, "Skin_" + std::to_string(i));
                    world.GetComponent<TransformComponent>(sk)->position = Vec3(
                        static_cast<float>((i % 10) - 5) * 3.0f,
                        0.0f,
                        static_cast<float>((i / 10) - 3) * 3.0f
                    );
                    const Entity animEnt = AnimationSystem::FindFirstAnimator(world, sk);
                    if (auto* anim = world.GetComponent<AnimatorComponent>(animEnt)) {
                        anim->CrossFade((i % 2 == 0) ? "Action" : "Idle", 0.1f, true);
                    }
                }

                AnimationSystem animSys;
                // 预热首帧资源上传
                TransformSystem::UpdateAll(world);
                animSys.Update(world, assets, 0.016f);
                renderer.RenderScene(world);
                vk.EndFrame();

                const RenderStats& warmStats = renderer.GetStats();
                if (warmStats.skinnedMeshCount < 60u || warmStats.skinnedDrawCalls == 0u) {
                    std::cerr << "[BENCH ERROR] Render.Stress500M60Skin16L sanity check failed: skinnedMeshCount="
                              << warmStats.skinnedMeshCount << " skinnedDrawCalls=" << warmStats.skinnedDrawCalls << "\n";
                    return 3;
                }

                std::vector<double> renderSamples;
                RenderStats lastStats{};
                for (int f = 0; f < 25; ++f) {
                    renderSamples.push_back(MeasureMs([&]() {
                        TransformSystem::UpdateAll(world);
                        animSys.Update(world, assets, 0.016f);
                        renderer.RenderScene(world);
                        vk.EndFrame();
                    }));
                    lastStats = renderer.GetStats();
                }
                BenchMetric rm = MakeMetricFromSamples(
                    "Render.Stress500M60Skin16L",
                    renderSamples,
                    FrameProfiler::GetProcessRssBytes(),
                    "1280x720, 500 static + 60 real skinned + 16 lights, includes vk.EndFrame GPU wait, draws=" +
                    std::to_string(lastStats.drawCalls) +
                    " skinnedDraws=" + std::to_string(lastStats.skinnedDrawCalls) +
                    " skinnedMeshes=" + std::to_string(lastStats.skinnedMeshCount) +
                    " gpuMs=" + std::to_string(lastStats.gpuTotalMs)
                );
                rm.draws = lastStats.drawCalls;
                rm.skinnedDraws = lastStats.skinnedDrawCalls;
                rm.skinnedMeshes = lastStats.skinnedMeshCount;
                rm.uploadBytes = lastStats.ssboUploadBytesThisFrame;
                rm.gpuMs = lastStats.gpuTotalMs;
                metrics.push_back(rm);

                // 10k 静态渲染收集基线
                World static10k;
                Entity sCam = static10k.CreateEntity("SCam");
                static10k.GetComponent<TransformComponent>(sCam)->position = Vec3(0.0f, 35.0f, 120.0f);
                static10k.GetComponent<TransformComponent>(sCam)->SetEulerDegrees(Vec3(-18.0f, 0.0f, 0.0f));
                static10k.AddComponent<CameraComponent>(sCam).isPrimary = true;
                for (int i = 0; i < 10000; ++i) {
                    Entity e = static10k.CreateEntity("S_" + std::to_string(i));
                    static10k.GetComponent<TransformComponent>(e)->position = Vec3(
                        static_cast<float>((i % 100) - 50) * 2.0f,
                        0.0f,
                        static_cast<float>((i / 100) - 50) * 2.0f
                    );
                    auto& mr = static10k.AddComponent<MeshRendererComponent>(e);
                    mr.primitive = PrimitiveMeshType::Cube;
                    mr.castShadows = false;
                }
                TransformSystem::UpdateAll(static10k);
                renderer.RenderScene(static10k);
                vk.EndFrame();

                std::vector<double> collect10kSamples;
                RenderStats s10kStats{};
                for (int f = 0; f < 10; ++f) {
                    collect10kSamples.push_back(MeasureMs([&]() {
                        renderer.RenderScene(static10k);
                        vk.EndFrame();
                    }));
                    s10kStats = renderer.GetStats();
                }
                BenchMetric s10kM = MakeMetricFromSamples(
                    "Render.Collect10k_Static",
                    collect10kSamples,
                    FrameProfiler::GetProcessRssBytes(),
                    "1280x720, 10k static cubes, includes vk.EndFrame, draws=" + std::to_string(s10kStats.drawCalls) +
                    " uploadBytes=" + std::to_string(s10kStats.ssboUploadBytesThisFrame)
                );
                s10kM.draws = s10kStats.drawCalls;
                s10kM.uploadBytes = s10kStats.ssboUploadBytesThisFrame;
                s10kM.gpuMs = s10kStats.gpuTotalMs;
                metrics.push_back(s10kM);

                // Render.Collect100k_Static（10 万可见静态实体，验证零 SSBO 重传持久静态合批）
                World static100k;
                Entity cam100k = static100k.CreateEntity("Cam100k");
                static100k.GetComponent<TransformComponent>(cam100k)->position = {0.0f, 45.0f, 560.0f};
                static100k.GetComponent<TransformComponent>(cam100k)->SetEulerDegrees({-15.0f, 0.0f, 0.0f});
                auto& cc100k = static100k.AddComponent<CameraComponent>(cam100k);
                cc100k.isPrimary = true;
                cc100k.farPlane = 1000.0f;

                Entity sun100k = static100k.CreateEntity("Sun100k");
                static100k.GetComponent<TransformComponent>(sun100k)->SetEulerDegrees({-45.0f, 25.0f, 0.0f});
                auto& sl100k = static100k.AddComponent<LightComponent>(sun100k);
                sl100k.type = LightType::Directional;
                sl100k.intensity = 2.0f;

                for (int i = 0; i < 100000; ++i) {
                    const int gx = i % 320;
                    const int gz = i / 320;
                    Entity e = static100k.CreateEntity("SC100k");
                    static100k.GetComponent<TransformComponent>(e)->position = {
                        static_cast<float>(gx - 160) * 1.6f,
                        0.0f,
                        static_cast<float>(gz) * 1.6f + 10.0f
                    };
                    auto& mr = static100k.AddComponent<MeshRendererComponent>(e);
                    mr.primitive = PrimitiveMeshType::Cube;
                }
                TransformSystem::UpdateAll(static100k);
                // 预热 2 帧让持久静态合批上传一次后进入稳态
                for (int w = 0; w < 2; ++w) {
                    renderer.RenderScene(static100k);
                    vk.EndFrame();
                }

                std::vector<double> collect100kSamples;
                RenderStats s100kStats{};
                for (int f = 0; f < 5; ++f) {
                    collect100kSamples.push_back(MeasureMs([&]() {
                        renderer.RenderScene(static100k);
                        vk.EndFrame();
                    }));
                    s100kStats = renderer.GetStats();
                }
                BenchMetric s100kM = MakeMetricFromSamples(
                    "Render.Collect100k_Static",
                    collect100kSamples,
                    FrameProfiler::GetProcessRssBytes(),
                    "1280x720, 100k static cubes, persistent auto-batch, includes vk.EndFrame, draws=" + std::to_string(s100kStats.drawCalls) +
                    " uploadBytes=" + std::to_string(s100kStats.ssboUploadBytesThisFrame)
                );
                s100kM.draws = s100kStats.drawCalls;
                s100kM.uploadBytes = s100kStats.ssboUploadBytesThisFrame;
                s100kM.gpuMs = s100kStats.gpuTotalMs;
                metrics.push_back(s100kM);

                // 1K / 2K / 4K sRGB 纹理首次上传主线程耗时（验证 IEC LUT 与零 Mip0 拷贝）
                for (int texDim : {1024, 2048, 4096}) {
                    std::vector<double> texSamples;
                    for (int r = 0; r < 5; ++r) {
                        const std::string tkey = "bench://tex_" + std::to_string(texDim) + "_" + std::to_string(r);
                        ImageDataRGBA8 img;
                        img.width = texDim;
                        img.height = texDim;
                        img.srgb = true;
                        img.pixels.assign(static_cast<std::size_t>(texDim) * texDim * 4u, 188u);
                        assets.RegisterTexture(tkey, std::move(img));

                        World tw;
                        Entity tcam = tw.CreateEntity("TCam");
                        tw.GetComponent<TransformComponent>(tcam)->position = {0.0f, 0.0f, 5.0f};
                        tw.AddComponent<CameraComponent>(tcam).isPrimary = true;
                        Entity tq = tw.CreateEntity("TQuad");
                        auto& tmr = tw.AddComponent<MeshRendererComponent>(tq);
                        tmr.primitive = PrimitiveMeshType::Cube;
                        tmr.material.baseColorTexture = tkey;
                        TransformSystem::UpdateAll(tw);

                        texSamples.push_back(MeasureMs([&]() {
                            renderer.RenderScene(tw);
                            vk.EndFrame();
                        }));
                        renderer.InvalidateTexture(tkey);
                        assets.UnregisterTexture(tkey);
                    }
                    metrics.push_back(MakeMetricFromSamples(
                        "Render.TexUpload_" + std::to_string(texDim) + "_sRGB",
                        texSamples,
                        FrameProfiler::GetProcessRssBytes(),
                        "CPU mip LUT + GPU upload, zero Mip0 copy"
                    ));
                }

                // T3-03 规模验收场景：5k 混合网格 + 1k 蒙皮 + 100k 实例 + 64 灯 @ 1080p
                if (filterSubstr.empty() || filterSubstr.find("Scale5k") != std::string::npos || filterSubstr.find("Render") != std::string::npos) {
                    renderer.Resize(1920, 1080);
                    renderer.GetSettings().enableClusteredLighting = true;
                    renderer.GetSettings().enableIndirectDraw = true;
                    renderer.GetSettings().enableOcclusionCulling = true;
                    renderer.GetSettings().enableTAA = true;

                    World scaleW;
                    Entity scam = scaleW.CreateEntity("ScaleCam");
                    scaleW.GetComponent<TransformComponent>(scam)->position = Vec3(0.0f, 22.0f, 120.0f);
                    scaleW.GetComponent<TransformComponent>(scam)->SetEulerDegrees(Vec3(-12.0f, 0.0f, 0.0f));
                    scaleW.AddComponent<CameraComponent>(scam).isPrimary = true;

                    Entity sdir = scaleW.CreateEntity("ScaleSun");
                    scaleW.GetComponent<TransformComponent>(sdir)->SetEulerDegrees(Vec3(-50.0f, 30.0f, 0.0f));
                    auto& sdirL = scaleW.AddComponent<LightComponent>(sdir);
                    sdirL.type = LightType::Directional;
                    sdirL.castShadows = true;

                    for (int i = 0; i < 63; ++i) {
                        Entity l = scaleW.CreateEntity("ClusterL_" + std::to_string(i));
                        scaleW.GetComponent<TransformComponent>(l)->position = Vec3(
                            static_cast<float>((i % 9) - 4) * 14.0f,
                            4.0f,
                            static_cast<float>((i / 9) - 3) * 14.0f
                        );
                        auto& lc = scaleW.AddComponent<LightComponent>(l);
                        lc.type = LightType::Point;
                        lc.range = 24.0f;
                        lc.intensity = 6.0f;
                    }

                    // 5k 混合静态网格
                    for (int i = 0; i < 5000; ++i) {
                        Entity e = scaleW.CreateEntity("Mix_" + std::to_string(i));
                        scaleW.GetComponent<TransformComponent>(e)->position = Vec3(
                            static_cast<float>((i % 100) - 50) * 2.5f,
                            static_cast<float>((i / 2500)) * 3.0f,
                            static_cast<float>(((i / 100) % 25) - 12) * 3.0f
                        );
                        auto& mr = scaleW.AddComponent<MeshRendererComponent>(e);
                        mr.primitive = (i % 2 == 0) ? PrimitiveMeshType::Cube : PrimitiveMeshType::Sphere;
                        mr.material.baseColorFactor = Vec4(0.6f, 0.7f, 0.8f, 1.0f);
                    }

                    // 1k 骨骼蒙皮实体
                    for (int i = 0; i < 1000; ++i) {
                        Entity se = scaleW.CreateEntity("Skin1k_" + std::to_string(i));
                        scaleW.GetComponent<TransformComponent>(se)->position = Vec3(
                            static_cast<float>((i % 50) - 25) * 3.0f,
                            0.0f,
                            static_cast<float>((i / 50) - 10) * 4.0f
                        );
                        auto& mr = scaleW.AddComponent<MeshRendererComponent>(se);
                        mr.meshPath = skinnedGlb + "#0";
                        auto& anim = scaleW.AddComponent<AnimatorComponent>(se);
                        anim.assetPath = skinnedGlb;
                        anim.boneMatrices.assign(2u, Mat4(1.0f));
                    }

                    // 100k 显式硬件实例化（4 组 x 25k 实例）
                    for (int g = 0; g < 4; ++g) {
                        Entity ie = scaleW.CreateEntity("InstGroup_" + std::to_string(g));
                        auto& ic = scaleW.AddComponent<InstancedMeshComponent>(ie);
                        ic.primitive = PrimitiveMeshType::Cube;
                        ic.castShadows = false;
                        ic.transforms.resize(25000u);
                        ic.colors.resize(25000u, Vec4(0.5f, 0.8f, 0.5f, 1.0f));
                        for (std::size_t k = 0; k < 25000u; ++k) {
                            const float x = static_cast<float>(k % 250) * 1.4f - 175.0f;
                            const float z = static_cast<float>(k / 250) * 1.4f - 70.0f + static_cast<float>(g) * 0.5f;
                            ic.transforms[k] = glm::translate(Mat4(1.0f), Vec3(x, -1.5f, z));
                        }
                    }

                    TransformSystem::UpdateAll(scaleW);
                    for (int w = 0; w < 2; ++w) {
                        renderer.RenderScene(scaleW);
                        vk.EndFrame();
                    }

                    std::vector<double> scaleSamples;
                    RenderStats scaleStats{};
                    for (int f = 0; f < repeats; ++f) {
                        scaleSamples.push_back(MeasureMs([&]() {
                            renderer.RenderScene(scaleW);
                            vk.EndFrame();
                        }));
                        scaleStats = renderer.GetStats();
                    }
                    BenchMetric sm = MakeMetricFromSamples(
                        "Render.Scale5kM1kSkin100kInst64L_1080p",
                        scaleSamples,
                        FrameProfiler::GetProcessRssBytes(),
                        "1920x1080, 5k mixed + 1k skinned + 100k inst + 64 lights, clustered+indirect+HiZ+TAA, cpuMs=" +
                        std::to_string(scaleStats.cpuRenderMs) + " gpuMs=" + std::to_string(scaleStats.gpuTotalMs) +
                        " occluded=" + std::to_string(scaleStats.occludedMeshCount) +
                        " draws=" + std::to_string(scaleStats.drawCalls)
                    );
                    sm.draws = scaleStats.drawCalls;
                    sm.skinnedDraws = scaleStats.skinnedDrawCalls;
                    sm.skinnedMeshes = scaleStats.skinnedMeshCount;
                    sm.uploadBytes = scaleStats.ssboUploadBytesThisFrame;
                    sm.gpuMs = scaleStats.gpuTotalMs;
                    metrics.push_back(sm);
                }

                renderer.Shutdown();
            }
            vk.Shutdown();
        }
    }

    std::error_code ec;
    fs::remove_all("test_output/bench", ec);

    std::cout << "=== VIPTERRA Benchmarks (" << VIPTERRA_VERSION_STRING << " / " << VIPTERRA_BUILD_CONFIG << " / " << VIPTERRA_GIT_HASH << ") ===\n";
    for (const auto& m : metrics) {
        std::cout << std::left << std::setw(36) << m.name
                  << " p50=" << std::fixed << std::setprecision(3) << std::setw(9) << m.valueMs
                  << " p95=" << std::setw(9) << m.p95Ms
                  << " p99=" << std::setw(9) << m.p99Ms
                  << " rssMB=" << std::setprecision(1) << (static_cast<double>(m.rssBytes) / (1024.0 * 1024.0));
        if (!m.note.empty()) std::cout << " [" << m.note << "]";
        std::cout << "\n";
    }

    if (!jsonOutPath.empty()) {
        nlohmann::json root = nlohmann::json::array();
        for (const auto& m : metrics) {
            root.push_back({
                {"name", m.name},
                {"p50_ms", m.valueMs},
                {"p95_ms", m.p95Ms},
                {"p99_ms", m.p99Ms},
                {"rss_bytes", m.rssBytes},
                {"iterations", m.iterations},
                {"samples", m.samples},
                {"draws", m.draws},
                {"skinned_draws", m.skinnedDraws},
                {"skinned_meshes", m.skinnedMeshes},
                {"active_bodies", m.activeBodies},
                {"upload_bytes", m.uploadBytes},
                {"gpu_ms", m.gpuMs},
                {"note", m.note}
            });
        }
        std::ofstream ofs(jsonOutPath);
        if (ofs.is_open()) {
            ofs << root.dump(2);
        }
    }

    int exitCode = 0;
    if (!thresholdsPath.empty()) {
        std::ifstream tfs(thresholdsPath);
        if (!tfs.is_open()) {
            std::cerr << "[BENCH GATE] Failed to open thresholds file: " << thresholdsPath << "\n";
            return 2;
        }
        nlohmann::json tj = nlohmann::json::parse(tfs, nullptr, false);
        if (!tj.is_object()) {
            std::cerr << "[BENCH GATE] Invalid thresholds JSON: " << thresholdsPath << "\n";
            return 2;
        }
        for (const auto& m : metrics) {
            auto it = tj.find(m.name);
            if (it == tj.end() || !it->is_object()) continue;
            if (it->contains("max_p50_ms")) {
                const double lim = (*it)["max_p50_ms"].get<double>();
                if (m.valueMs > lim) {
                    std::cerr << "[BENCH GATE FAIL] " << m.name << " p50=" << m.valueMs << " ms > max_p50_ms=" << lim << " ms\n";
                    exitCode = 2;
                }
            }
            if (it->contains("max_p99_ms")) {
                const double lim = (*it)["max_p99_ms"].get<double>();
                if (m.p99Ms > lim) {
                    std::cerr << "[BENCH GATE FAIL] " << m.name << " p99=" << m.p99Ms << " ms > max_p99_ms=" << lim << " ms\n";
                    exitCode = 2;
                }
            }
        }
    }

    if (!baselinePath.empty()) {
        std::ifstream bfs(baselinePath);
        if (!bfs.is_open()) {
            std::cerr << "[BENCH BASELINE] Failed to open baseline file: " << baselinePath << "\n";
            return 3;
        }
        nlohmann::json bj = nlohmann::json::parse(bfs, nullptr, false);
        if (!bj.is_array()) {
            std::cerr << "[BENCH BASELINE] Invalid baseline JSON array: " << baselinePath << "\n";
            return 3;
        }
        const double factor = 1.0 + maxRegressionPct / 100.0;
        for (const auto& m : metrics) {
            for (const auto& entry : bj) {
                if (!entry.is_object() || entry.value("name", std::string{}) != m.name) continue;
                const double baseP50 = entry.value("p50_ms", 0.0);
                const double baseP99 = entry.value("p99_ms", 0.0);
                const double allowP50 = std::max(baseP50 * factor, baseP50 + 0.25);
                const double allowP99 = std::max(baseP99 * factor, baseP99 + 0.25);
                if (m.valueMs > allowP50 || m.p99Ms > allowP99) {
                    std::cerr << "[BENCH REGRESSION] " << m.name
                              << " p50=" << m.valueMs << " (base=" << baseP50 << ", allow=" << allowP50 << ")"
                              << " p99=" << m.p99Ms << " (base=" << baseP99 << ", allow=" << allowP99 << ")\n";
                    if (exitCode == 0) exitCode = 3;
                }
                break;
            }
        }
    }
    return exitCode;
}
