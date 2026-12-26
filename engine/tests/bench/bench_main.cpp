/**
 * @file bench_main.cpp
 * @brief VIPTERRA 固定种子多维度性能基准套件（ECS / EventBus / Log / Voxel / Physics / Net / Serialization / Render）
 */

#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/SceneSerializer.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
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

} // namespace

int main(int argc, char** argv) {
    std::string jsonOutPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--json-out" && i + 1 < argc) {
            jsonOutPath = argv[++i];
        }
    }

    Logger::Instance().SetMinLevel(LogLevel::Warn);
    std::vector<BenchMetric> metrics;

    // 1. ECS 10k 实体基准
    {
        World world;
        std::vector<Entity> entities;
        entities.reserve(10000);
        std::vector<Uuid> uuids;
        uuids.reserve(10000);

        const double createMs = MeasureMs([&]() {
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
        });
        metrics.push_back({"ECS.Create10k", createMs, createMs, createMs, FrameProfiler::GetProcessRssBytes(), ""});

        std::vector<double> tfSamples;
        for (int it = 0; it < 20; ++it) {
            if (it == 10) {
                // 仅修改 100 个脏实体，检验增量传播差异
                for (int k = 0; k < 100; ++k) {
                    world.GetComponent<TransformComponent>(entities[k])->position.y += 0.1f;
                }
            }
            tfSamples.push_back(MeasureMs([&]() {
                TransformSystem::UpdateAll(world);
            }));
        }
        double p50 = 0, p95 = 0, p99 = 0;
        ComputePercentiles(tfSamples, p50, p95, p99);
        metrics.push_back({"ECS.TransformUpdate10k", p50, p95, p99, FrameProfiler::GetProcessRssBytes(), "20 iters"});

        std::size_t viewCount = 0;
        const double viewMs = MeasureMs([&]() {
            for (int it = 0; it < 20; ++it) {
                const auto v = world.View<TransformComponent, MeshRendererComponent>();
                viewCount += v.size();
            }
        });
        metrics.push_back({"ECS.View20x10k", viewMs / 20.0, viewMs / 20.0, viewMs / 20.0, FrameProfiler::GetProcessRssBytes(), "count=" + std::to_string(viewCount)});

        const double uuidMs = MeasureMs([&]() {
            for (int it = 0; it < 500; ++it) {
                Entity found = world.FindEntityByUuid(uuids[static_cast<std::size_t>(it * 17) % uuids.size()]);
                if (found.IsNull()) std::abort();
            }
        });
        metrics.push_back({"ECS.FindUuid500", uuidMs, uuidMs, uuidMs, FrameProfiler::GetProcessRssBytes(), ""});

        const double destroyMs = MeasureMs([&]() {
            for (int i = 0; i < 2000; ++i) {
                world.DestroyEntity(entities[static_cast<std::size_t>(i)]);
            }
        });
        metrics.push_back({"ECS.Destroy2k", destroyMs, destroyMs, destroyMs, FrameProfiler::GetProcessRssBytes(), ""});
    }

    // 2. EventBus & Logger 吞吐基准
    {
        struct DummyEvent { int value = 0; };
        EventBus bus;
        std::uint64_t sum = 0;
        bus.Subscribe<DummyEvent>([&](const DummyEvent& ev) { sum += static_cast<std::uint64_t>(ev.value); });
        const double busMs = MeasureMs([&]() {
            for (int i = 0; i < 10000; ++i) {
                bus.Publish(DummyEvent{i});
            }
        });
        metrics.push_back({"EventBus.Publish10k", busMs, busMs, busMs, FrameProfiler::GetProcessRssBytes(), "sum=" + std::to_string(sum)});

        Logger::Instance().SetConsoleEnabled(false);
        Logger::Instance().SetMinLevel(LogLevel::Info);
        Logger::Instance().ClearHistory();
        const double logMs = MeasureMs([&]() {
            for (int i = 0; i < 2500; ++i) {
                VIPTERRA_LOG_INFO("Bench", "Log message payload #", i);
            }
        });
        Logger::Instance().ClearHistory();
        Logger::Instance().SetMinLevel(LogLevel::Warn);
        Logger::Instance().SetConsoleEnabled(true);
        metrics.push_back({"Logger.Log2500", logMs, logMs, logMs, FrameProfiler::GetProcessRssBytes(), ""});
    }

    // 3. Voxel 6x6 生成 / 光照 / 网格同步 / 单格编辑 / 射线基准
    {
        VoxelWorld voxels;
        AssetManager assets;
        World ecsWorld;
        voxels.BuildDefaultAtlas(assets, nullptr);

        const double genMs = MeasureMs([&]() {
            for (int cz = -3; cz < 3; ++cz) {
                for (int cx = -3; cx < 3; ++cx) {
                    voxels.GenerateChunkTerrain(cx, cz, 2026u);
                }
            }
        });
        metrics.push_back({"Voxel.Gen36Chunks", genMs, genMs, genMs, FrameProfiler::GetProcessRssBytes(), ""});

        const double lightMs = MeasureMs([&]() {
            voxels.RecomputeAllLighting();
        });
        metrics.push_back({"Voxel.Relight36Chunks", lightMs, lightMs, lightMs, FrameProfiler::GetProcessRssBytes(), ""});

        const double syncMs = MeasureMs([&]() {
            voxels.SyncToWorld(ecsWorld, assets, nullptr, nullptr);
        });
        metrics.push_back({"Voxel.Sync36Chunks", syncMs, syncMs, syncMs, FrameProfiler::GetProcessRssBytes(), ""});

        std::vector<double> editSamples;
        for (int i = 0; i < 20; ++i) {
            const int wx = (i % 8) - 4;
            const int wz = (i / 8) - 1;
            const BlockId id = (i % 2 == 0) ? 16 : 1; // 交替放置火把与石头
            editSamples.push_back(MeasureMs([&]() {
                voxels.SetBlock(wx, 45, wz, id);
                voxels.SyncToWorld(ecsWorld, assets, nullptr, nullptr);
            }));
        }
        double ep50 = 0, ep95 = 0, ep99 = 0;
        ComputePercentiles(editSamples, ep50, ep95, ep99);
        metrics.push_back({"Voxel.SingleEditSync", ep50, ep95, ep99, FrameProfiler::GetProcessRssBytes(), "20 edits"});

        int hits = 0;
        const double rayMs = MeasureMs([&]() {
            for (int i = 0; i < 1000; ++i) {
                const auto h = voxels.Raycast(Vec3(0.5f, 80.0f, 0.5f), Vec3(0.1f, -1.0f, 0.05f), 96.0f);
                if (h.hit) ++hits;
            }
        });
        metrics.push_back({"Voxel.Raycast1k", rayMs, rayMs, rayMs, FrameProfiler::GetProcessRssBytes(), "hits=" + std::to_string(hits)});
    }

    // 4. Physics 500 动态刚体 + 60 步 + 射线基准
    {
        World world;
        AssetManager assets;
        EventBus bus;
        PhysicsWorld physics;
        physics.Initialize(&bus, &assets);

        Entity ground = world.CreateEntity("Ground");
        auto& gCol = world.AddComponent<ColliderComponent>(ground);
        gCol.boxHalfExtents = Vec3(100.0f, 1.0f, 100.0f);
        auto& gRb = world.AddComponent<RigidBodyComponent>(ground);
        gRb.motionType = BodyMotionType::Static;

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
        metrics.push_back({"Physics.Sync500Bodies", syncMs, syncMs, syncMs, FrameProfiler::GetProcessRssBytes(), ""});

        std::vector<double> stepSamples;
        for (int f = 0; f < 60; ++f) {
            stepSamples.push_back(MeasureMs([&]() {
                physics.Step(world, 1.0f / 60.0f);
                (void)physics.DrainEvents();
            }));
        }
        double sp50 = 0, sp95 = 0, sp99 = 0;
        ComputePercentiles(stepSamples, sp50, sp95, sp99);
        metrics.push_back({"Physics.Step500Bodies", sp50, sp95, sp99, FrameProfiler::GetProcessRssBytes(), "60 steps"});
        physics.Shutdown();
    }

    // 5. Network 64 KiB 可靠传输基准
    {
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
            const double netMs = MeasureMs([&]() {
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
            });
            metrics.push_back({"Net.Reliable64KiB", netMs, netMs, netMs, FrameProfiler::GetProcessRssBytes(), done ? "ok" : "incomplete"});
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
        const double saveMs = MeasureMs([&]() { SceneSerializer::SaveScene(world, scenePath); });
        World loaded;
        const double loadMs = MeasureMs([&]() { SceneSerializer::LoadScene(loaded, scenePath); });
        metrics.push_back({"Serializer.Save500", saveMs, saveMs, saveMs, FrameProfiler::GetProcessRssBytes(), ""});
        metrics.push_back({"Serializer.Load500", loadMs, loadMs, loadMs, FrameProfiler::GetProcessRssBytes(), ""});

        Entity prefabRoot = world.CreateEntity("PrefabRoot");
        world.AddComponent<MeshRendererComponent>(prefabRoot).primitive = PrimitiveMeshType::Sphere;
        const std::string prefabPath = "test_output/bench/bench_item.vprefab";
        SceneSerializer::SavePrefab(world, prefabRoot, prefabPath);
        World spawnWorld;
        const double prefabMs = MeasureMs([&]() {
            for (int i = 0; i < 50; ++i) {
                SceneSerializer::InstantiatePrefab(spawnWorld, prefabPath);
            }
        });
        metrics.push_back({"Serializer.InstantiatePrefab50", prefabMs, prefabMs, prefabMs, FrameProfiler::GetProcessRssBytes(), ""});
    }

    // 7. 无头渲染压力基准（500 网格 + 60 蒙皮 + 16 光源）
    {
        VulkanContext vk;
        VulkanContextConfig vcfg;
        vcfg.headless = true;
        vcfg.enableValidation = false;
        if (vk.Initialize(nullptr, vcfg)) {
            AssetManager assets;
            SceneRenderer renderer;
            if (renderer.Initialize(&vk, &assets, 1280, 720)) {
                const std::string skinnedGlb = "test_output/bench/bench_skinned.glb";
                GltfLoader::WriteProceduralShowcaseGlb(skinnedGlb, true);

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
                }

                AnimationSystem animSys;
                // 预热首帧资源上传
                animSys.Update(world, assets, 0.016f);
                renderer.RenderScene(world);
                vk.EndFrame();

                std::vector<double> renderSamples;
                std::uint32_t lastDraws = 0;
                for (int f = 0; f < 25; ++f) {
                    renderSamples.push_back(MeasureMs([&]() {
                        animSys.Update(world, assets, 0.016f);
                        renderer.RenderScene(world);
                        vk.EndFrame();
                    }));
                    lastDraws = renderer.GetStats().drawCalls;
                }
                double rp50 = 0, rp95 = 0, rp99 = 0;
                ComputePercentiles(renderSamples, rp50, rp95, rp99);
                metrics.push_back({
                    "Render.Stress500M60Skin16L", rp50, rp95, rp99, FrameProfiler::GetProcessRssBytes(),
                    "draws=" + std::to_string(lastDraws) + " gpuMs=" + std::to_string(renderer.GetStats().gpuTotalMs)
                });
                renderer.Shutdown();
            }
            vk.Shutdown();
        }
    }

    std::error_code ec;
    fs::remove_all("test_output/bench", ec);

    std::cout << "=== VIPTERRA Benchmarks (" << VIPTERRA_VERSION_STRING << " / " << VIPTERRA_BUILD_CONFIG << " / " << VIPTERRA_GIT_HASH << ") ===\n";
    for (const auto& m : metrics) {
        std::cout << std::left << std::setw(32) << m.name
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
                {"note", m.note}
            });
        }
        std::ofstream ofs(jsonOutPath);
        if (ofs.is_open()) {
            ofs << root.dump(2);
        }
    }
    return 0;
}
