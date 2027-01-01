/**
 * @file test_ui_particles_net.cpp
 * @brief 大气雾、HDR Bloom、粒子系统、纯 NVRHI 2D HUD、音频总线与跨平台 UDP 多人网络单元测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/audio/AudioEngine.h"
#include "vipterra/ecs/World.h"
#include "vipterra/net/NetworkManager.h"
#include "vipterra/net/ReplicationSystem.h"
#include "vipterra/platform/Window.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/ui/UiCanvas.h"

#include <array>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>

TEST_CASE("ParticleSystem emission, flipbook frames, and lifetime expiry") {
    using namespace vipterra;

    World world;
    ParticleSystem particles;

    Entity emitter = world.CreateEntity("MuzzleSmoke");
    world.GetComponent<TransformComponent>(emitter)->position = Vec3(0.0f, 1.0f, 0.0f);
    auto& pe = world.AddComponent<ParticleEmitterComponent>(emitter);
    pe.atlasCols = 4;
    pe.atlasRows = 2;
    pe.spawnRate = 0.0f;
    pe.minLifetime = 0.4f;
    pe.maxLifetime = 0.4f;

    particles.EmitBurst(world, emitter, 12);
    particles.Update(world, 0.1f);
    CHECK(particles.GetActiveParticleCount() == 12);

    std::vector<ParticleDrawBatch> batches;
    particles.BuildRenderBatches(world, Vec3(1, 0, 0), Vec3(0, 1, 0), batches);
    REQUIRE(batches.size() == 1);
    CHECK(batches[0].vertices.size() == 12u * 6u);

    // 寿命结束后应全部回收清理
    particles.Update(world, 0.5f);
    CHECK(particles.GetActiveParticleCount() == 0);
}

TEST_CASE("UiCanvas 2D HUD, ParticleSystem, Fog, and Bloom headless NVRHI render verification") {
    using namespace vipterra;

    Window win;
    WindowConfig wc;
    wc.width = 320;
    wc.height = 180;
    wc.headless = true;
    REQUIRE(win.Initialize(wc));
    win.SetCursorLocked(true);
    CHECK(win.IsCursorLocked());
    win.SetCursorLocked(false);
    CHECK(!win.IsCursorLocked());

    VulkanContext vk;
    VulkanContextConfig vkc;
    vkc.headless = true;
    vkc.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(vk.Initialize(&win, vkc));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&vk, &assets, 320, 180));
    renderer.GetSettings().enableFog = true;
    renderer.GetSettings().fogDensity = 0.02f;
    renderer.GetSettings().enableBloom = true;
    renderer.GetSettings().bloomThreshold = 0.8f;
    renderer.GetSettings().bloomIntensity = 0.35f;

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 1.5f, 5.0f);
    auto& camComp = world.AddComponent<CameraComponent>(cam);
    camComp.isPrimary = true;

    Entity cube = world.CreateEntity("Box");
    auto& mr = world.AddComponent<MeshRendererComponent>(cube);
    mr.primitive = PrimitiveMeshType::Cube;
    mr.material.emissiveFactor = Vec3(2.2f, 1.2f, 0.3f);

    ParticleSystem particles;
    Entity fx = world.CreateEntity("Sparks");
    world.GetComponent<TransformComponent>(fx)->position = Vec3(0.0f, 1.2f, 0.0f);
    particles.EmitBurst(world, fx, 16);
    world.AddComponent<ParticleEmitterComponent>(fx);
    particles.Update(world, 0.05f);

    UiCanvas ui;
    ui.BeginFrame(320.0f, 180.0f);
    // 左上角绘制高亮纯红血条矩形与十字准星，用于像素回读实证
    ui.DrawProgressBar(Vec2(12.0f, 12.0f), Vec2(100.0f, 14.0f), 1.0f, Vec4(0.95f, 0.1f, 0.1f, 1.0f), Vec4(0.1f, 0.1f, 0.1f, 0.9f));
    ui.DrawCrosshair(Vec2(160.0f, 90.0f), 3.0f, 6.0f, 2.0f, Vec4(0.1f, 0.98f, 0.2f, 1.0f), true);
    ui.DrawString("HP 100/100", Vec2(16.0f, 34.0f), 12.0f, Vec4(1.0f, 1.0f, 1.0f, 1.0f));
    CHECK(UiCanvas::HitTestRect(Vec2(20.0f, 18.0f), Vec2(12.0f, 12.0f), Vec2(100.0f, 14.0f)));
    CHECK(!UiCanvas::HitTestRect(Vec2(250.0f, 18.0f), Vec2(12.0f, 12.0f), Vec2(100.0f, 14.0f)));

    renderer.RenderScene(world, nullptr, nullptr, &particles, &ui);
    CHECK(vk.GetValidationErrorCount() == 0);

    ImageDataRGBA8 readback;
    REQUIRE(renderer.ReadbackOutputRGBA8(readback));
    REQUIRE(readback.IsValid());

    // 验证左上角血条中心像素 (50, 19) 呈显著红色（R > 200, G < 60），且中心准星绿色像素存在
    const std::size_t hpIdx = (static_cast<std::size_t>(19) * readback.width + 50u) * 4u;
    CHECK(readback.pixels[hpIdx + 0] > 200);
    CHECK(readback.pixels[hpIdx + 1] < 60);

    const std::size_t crossIdx = (static_cast<std::size_t>(90) * readback.width + 160u) * 4u;
    CHECK(readback.pixels[crossIdx + 1] > 200);

    renderer.Shutdown();
    vk.Shutdown();
    win.Shutdown();
}

TEST_CASE("AudioEngine bus volumes and 3D rolloff null-backend safety") {
    using namespace vipterra;

    AudioEngine audio;
    REQUIRE(audio.Initialize(true));
    audio.SetBusVolume(AudioBus::SFX, 0.7f);
    audio.SetBusVolume(AudioBus::Music, 0.45f);
    CHECK(audio.GetBusVolume(AudioBus::SFX) == doctest::Approx(0.7f));
    CHECK(audio.GetBusVolume(AudioBus::Music) == doctest::Approx(0.45f));
    CHECK(!audio.PlayOneShot3D("nonexistent_audio.wav", Vec3(1, 2, 3), 1.0f, 1.0f, 1.0f, 40.0f, AudioBus::SFX, AudioRolloff::Linear));
}

TEST_CASE("NetworkManager UDP loopback 1 Server + 2 Clients, 24KB Reliable fragmentation, SnapshotInterpolator, and LagCompensator") {
    using namespace vipterra;

    NetworkManager server;
    NetworkManager c1;
    NetworkManager c2;

    REQUIRE(server.StartServer(0, 16));
    const std::uint16_t port = server.GetBoundPort();
    REQUIRE(port > 0);

    REQUIRE(c1.Connect("127.0.0.1", port));
    REQUIRE(c2.Connect("127.0.0.1", port));

    for (int i = 0; i < 20; ++i) {
        server.Poll(0.016f);
        c1.Poll(0.016f);
        c2.Poll(0.016f);
        if (server.GetConnectedPeerCount() == 2 && c1.GetConnectedPeerCount() == 1 && c2.GetConnectedPeerCount() == 1) {
            break;
        }
    }
    REQUIRE(server.GetConnectedPeerCount() == 2);
    REQUIRE(c1.GetConnectedPeerCount() == 1);
    REQUIRE(c2.GetConnectedPeerCount() == 1);

    // 清空握手连接事件
    (void)server.DrainEvents();
    (void)c1.DrainEvents();
    (void)c2.DrainEvents();

    // 1. 测试 UnreliableSequenced 广播
    ByteWriter bw;
    bw.WriteU32(42u);
    bw.WriteVec3(Vec3(12.5f, 3.0f, -8.25f));
    REQUIRE(server.Broadcast(NetChannel::UnreliableSequenced, bw.Data().data(), bw.Data().size()));

    // 2. 测试 24KB 大包分片/重组可靠传输（模拟体素 RLE 区块同步）
    std::vector<std::uint8_t> bigPayload(24576u);
    for (std::size_t i = 0; i < bigPayload.size(); ++i) {
        bigPayload[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xFFu);
    }
    REQUIRE(c1.SendToServer(NetChannel::ReliableOrdered, bigPayload.data(), bigPayload.size()));

    std::vector<std::uint8_t> c1Snap;
    std::vector<std::uint8_t> serverRxBig;
    for (int i = 0; i < 40; ++i) {
        server.Poll(0.02f);
        c1.Poll(0.02f);
        c2.Poll(0.02f);
        for (const auto& ev : c1.DrainEvents()) {
            if (ev.type == NetEventType::Packet && ev.channel == NetChannel::UnreliableSequenced) {
                c1Snap = ev.payload;
            }
        }
        for (const auto& ev : server.DrainEvents()) {
            if (ev.type == NetEventType::Packet && ev.channel == NetChannel::ReliableOrdered) {
                serverRxBig = ev.payload;
            }
        }
        if (!c1Snap.empty() && serverRxBig.size() == bigPayload.size()) break;
    }

    REQUIRE(!c1Snap.empty());
    ByteReader br(c1Snap.data(), c1Snap.size());
    std::uint32_t netId = 0;
    Vec3 rxPos{0.0f};
    REQUIRE(br.ReadU32(netId));
    REQUIRE(br.ReadVec3(rxPos));
    CHECK(netId == 42u);
    CHECK(rxPos.x == doctest::Approx(12.5f));
    CHECK(rxPos.z == doctest::Approx(-8.25f));

    REQUIRE(serverRxBig.size() == bigPayload.size());
    CHECK(serverRxBig == bigPayload);

    // 3. 测试 SnapshotInterpolator 平滑插值
    SnapshotInterpolator interp;
    interp.PushSnapshot(100u, {1.0, Vec3(0.0f, 0.0f, 0.0f), Quat(1, 0, 0, 0), Vec3(0)});
    interp.PushSnapshot(100u, {2.0, Vec3(10.0f, 0.0f, 0.0f), Quat(1, 0, 0, 0), Vec3(0)});
    Vec3 outP{0.0f};
    Quat outR{1, 0, 0, 0};
    REQUIRE(interp.Sample(100u, 1.25, outP, outR));
    CHECK(outP.x == doctest::Approx(2.5f));

    // 4. 测试 LagCompensator 服务端历史时间倒流命中
    LagCompensator lag;
    LagCompensator::FrameRecord recA{1.0, {{77u, {Vec3(-0.4f, 0.0f, -5.4f), Vec3(0.4f, 1.5f, -4.6f), true}, Vec3(0.0f, 1.65f, -5.0f), 0.16f}}};
    LagCompensator::FrameRecord recB{1.2, {{77u, {Vec3( 9.6f, 0.0f, -5.4f), Vec3(10.4f, 1.5f, -4.6f), true}, Vec3(10.0f, 1.65f, -5.0f), 0.16f}}};
    lag.RecordFrame(recA);
    lag.RecordFrame(recB);

    // 在 t=1.1 时目标应当回溯到 x=5.0m，从原点向 (5.0, 1.65, -5.0) 射击应精准爆头
    const auto rHit = lag.RewindRaycast(1.1, Vec3(5.0f, 1.65f, 2.0f), Vec3(0.0f, 0.0f, -1.0f), 50.0f);
    REQUIRE(rHit.hit);
    CHECK(rHit.networkId == 77u);
    CHECK(rHit.headshot);

    // 5. 回归校验（W-01 / W-11）：连续 2×64 KiB（120 分片）可靠传输、确认窗口完全清零与超时断线回收
    {
        std::vector<std::uint8_t> maxPayload(65536u);
        for (std::size_t i = 0; i < maxPayload.size(); ++i) {
            maxPayload[i] = static_cast<std::uint8_t>((i * 73u + 19u) & 0xFFu);
        }
        REQUIRE(c1.SendToServer(NetChannel::ReliableOrdered, maxPayload.data(), maxPayload.size()));
        REQUIRE(c1.SendToServer(NetChannel::ReliableOrdered, maxPayload.data(), maxPayload.size()));

        std::vector<std::vector<std::uint8_t>> rxPackets;
        for (int i = 0; i < 80; ++i) {
            server.Poll(0.016f);
            c1.Poll(0.016f);
            c2.Poll(0.016f);
            for (auto& ev : server.DrainEvents()) {
                if (ev.type == NetEventType::Packet && ev.channel == NetChannel::ReliableOrdered) {
                    rxPackets.push_back(std::move(ev.payload));
                }
            }
            if (rxPackets.size() == 2 && c1.GetUnackedCount(0) == 0) break;
        }
        REQUIRE(rxPackets.size() == 2);
        CHECK(rxPackets[0] == maxPayload);
        CHECK(rxPackets[1] == maxPayload);
        CHECK(c1.GetUnackedCount(0) == 0u);

        // 停止 c2 轮询并推进服务器超时，验证死连接被自动回收。
        // 超时阈值必须明显大于客户端 0.5s 心跳周期，否则静默客户端 c1 的心跳也会在边界处
        // 被一并判定掉线（macOS 调度抖动下会暴露该测试假设问题）。
        server.SetPeerTimeoutSeconds(1.0f);
        for (int i = 0; i < 80; ++i) {
            server.Poll(0.02f);
            c1.Poll(0.02f);
        }
        bool sawDisconnect = false;
        for (const auto& ev : server.DrainEvents()) {
            if (ev.type == NetEventType::Disconnected) sawDisconnect = true;
        }
        CHECK(sawDisconnect);
        CHECK(server.GetConnectedPeerCount() == 1u);
    }
}

TEST_CASE("NET-01: 背压限流、Challenge/Token 认证、ChaCha20-Poly1305 AEAD 与丢包乱序注入测试") {
    using namespace vipterra;
    const std::array<std::uint8_t, 32> kPsk = {
        0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
        0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F,
        0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78,
        0x89, 0x9A, 0xAB, 0xBC, 0xCD, 0xDE, 0xEF, 0xF0
    };

    // 1. ChaCha20-Poly1305 加密握手 + 32KB 分片可靠传输 + 错误密钥拒绝
    {
        NetworkManager srv, cli, badCli;
        srv.SetPreSharedKey(kPsk);
        cli.SetPreSharedKey(kPsk);
        std::array<std::uint8_t, 32> wrongKey = kPsk;
        wrongKey[0] ^= 0xFFu;
        badCli.SetPreSharedKey(wrongKey);

        REQUIRE(srv.StartServer(0, 8));
        REQUIRE(cli.Connect("127.0.0.1", srv.GetBoundPort()));
        REQUIRE(badCli.Connect("127.0.0.1", srv.GetBoundPort()));

        for (int i = 0; i < 40; ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            badCli.Poll(0.01f);
            if (srv.GetConnectedPeerCount() == 1 && cli.GetConnectedPeerCount() == 1 && i > 10) break;
        }
        CHECK(srv.GetConnectedPeerCount() == 1u);
        CHECK(cli.GetConnectedPeerCount() == 1u);
        CHECK(badCli.GetConnectedPeerCount() == 0u);
        CHECK(srv.GetStats().droppedAuthPackets > 0u);

        (void)srv.DrainEvents();
        (void)cli.DrainEvents();

        std::vector<std::uint8_t> bigMsg(32768u);
        for (std::size_t i = 0; i < bigMsg.size(); ++i) bigMsg[i] = static_cast<std::uint8_t>((i * 13u) & 0xFFu);
        CHECK(cli.SendToServer(NetChannel::ReliableOrdered, bigMsg.data(), bigMsg.size()));

        std::vector<std::uint8_t> got;
        for (int i = 0; i < 60; ++i) {
            srv.Poll(0.016f);
            cli.Poll(0.016f);
            for (auto& ev : srv.DrainEvents()) {
                if (ev.type == NetEventType::Packet) got = std::move(ev.payload);
            }
            if (!got.empty() && cli.GetUnackedCount(0) == 0u) break;
        }
        CHECK(got == bigMsg);
    }

    // 2. 背压上限：sendOverflow / maxPendingReliable 满时返回 false 且计入 droppedBackpressure
    {
        NetworkManager srv, cli;
        NetLimitsConfig lim;
        lim.maxPendingReliable = 8u;
        lim.maxSendOverflow = 4u;
        cli.SetLimits(lim);
        REQUIRE(srv.StartServer(0, 4));
        REQUIRE(cli.Connect("127.0.0.1", srv.GetBoundPort()));
        for (int i = 0; i < 25; ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            if (cli.GetConnectedPeerCount() == 1u) break;
        }
        REQUIRE(cli.GetConnectedPeerCount() == 1u);

        // 不轮询 srv 让窗口积压直至触发背压
        bool rejected = false;
        std::vector<std::uint8_t> small(64u, 0xAAu);
        for (int i = 0; i < 32; ++i) {
            if (!cli.SendToServer(NetChannel::ReliableOrdered, small.data(), small.size())) {
                rejected = true;
                break;
            }
        }
        CHECK(rejected);
        CHECK(cli.GetStats().droppedBackpressure > 0u);
    }

    // 3. 确定性故障注入（15% 丢包 + 15% 乱序 + 10% 重复）下 80 条有序可靠消息 100% 顺序到达
    {
        NetworkManager srv, cli;
        srv.SetPreSharedKey(kPsk);
        cli.SetPreSharedKey(kPsk);
        REQUIRE(srv.StartServer(0, 4));
        REQUIRE(cli.Connect("127.0.0.1", srv.GetBoundPort()));
        for (int i = 0; i < 25; ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            if (cli.GetConnectedPeerCount() == 1u && srv.GetConnectedPeerCount() == 1u) break;
        }
        (void)srv.DrainEvents();

        NetFaultConfig fc;
        fc.enabled = true;
        fc.dropRate = 0.15f;
        fc.reorderRate = 0.15f;
        fc.duplicateRate = 0.10f;
        fc.delayMs = 5.0f;
        fc.seed = 2026u;
        cli.SetFaultSimulation(fc);

        for (std::uint32_t m = 0; m < 80u; ++m) {
            ByteWriter w;
            w.WriteU32(m);
            const auto bytes = w.Take();
            CHECK(cli.SendToServer(NetChannel::ReliableOrdered, bytes.data(), bytes.size()));
            if ((m % 8u) == 7u) {
                cli.Poll(0.016f);
                srv.Poll(0.016f);
            }
        }

        std::vector<std::uint32_t> receivedIds;
        for (int i = 0; i < 500; ++i) {
            cli.Poll(0.02f);
            srv.Poll(0.02f);
            for (const auto& ev : srv.DrainEvents()) {
                if (ev.type == NetEventType::Packet) {
                    ByteReader r(ev.payload.data(), ev.payload.size());
                    std::uint32_t id = 0;
                    if (r.ReadU32(id)) receivedIds.push_back(id);
                }
            }
            if (receivedIds.size() == 80u && cli.GetUnackedCount(0) == 0u) break;
        }
        INFO("received=", receivedIds.size(),
             " cliUnacked=", cli.GetUnackedCount(0),
             " srvPeers=", srv.GetConnectedPeerCount(),
             " cliPeers=", cli.GetConnectedPeerCount(),
             " srvRx=", srv.GetStats().rxPackets,
             " srvAuthDrop=", srv.GetStats().droppedAuthPackets,
             " srvReplayDrop=", srv.GetStats().droppedReplay,
             " srvMalDrop=", srv.GetStats().droppedMalformed);
        REQUIRE(receivedIds.size() == 80u);
        for (std::uint32_t m = 0; m < 80u; ++m) {
            CHECK(receivedIds[m] == m);
        }
    }
}

TEST_CASE("T3-08: 16 客户端权威复制、空间 AOI、带宽预算、预测和解与延迟补偿回溯") {
    using namespace vipterra;

    const std::array<std::uint8_t, 32> kRepPsk{
        9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22
    };

    NetworkManager srvNet;
    srvNet.SetPreSharedKey(kRepPsk);
    NetLimitsConfig srvLim = srvNet.GetLimits();
    srvLim.maxConnectsPerIpPerSec = 128u;
    srvNet.SetLimits(srvLim);
    REQUIRE(srvNet.StartServer(0, 32));
    const std::uint16_t port = srvNet.GetBoundPort();

    constexpr int kClients = 16;
    std::vector<std::unique_ptr<NetworkManager>> cliNets(kClients);
    std::vector<ReplicationClient> repClients(kClients);

    ReplicationConfig repCfg;
    repCfg.tickRateHz = 30.0f;
    repCfg.aoiRadius = 40.0f;
    repCfg.spatialCellSize = 20.0f;
    repCfg.maxBytesPerClientPerTick = 512u;
    repCfg.moveSpeed = 6.0f;

    ReplicationServer repServer;
    repServer.Configure(repCfg);

    for (int i = 0; i < kClients; ++i) {
        cliNets[i] = std::make_unique<NetworkManager>();
        cliNets[i]->SetPreSharedKey(kRepPsk);
        REQUIRE(cliNets[i]->Connect("127.0.0.1", port));
        repClients[i].Configure(repCfg);
        // 在客户端 0 上注入轻微丢包/乱序/延迟故障模拟
        if (i == 0) {
            NetFaultConfig fc;
            fc.enabled = true;
            fc.dropRate = 0.05f;
            fc.reorderRate = 0.05f;
            fc.delayMs = 15.0f;
            fc.seed = 2026u;
            cliNets[i]->SetFaultSimulation(fc);
        }
    }

    // 等待全部 16 客户端完成加密挑战握手：服务端在收到 ConnectChallengeResp 后立即标记 connected，
    // 而客户端只有收到 ConnectAccept 才会写入 localClientId；必须两端都就绪后才能继续，
    // 不能仅以服务端计数为准（macOS 上调度差异会令 Accept 尚未被客户端处理）。
    auto allClientsReady = [&]() {
        if (srvNet.GetConnectedPeerCount() != static_cast<std::size_t>(kClients)) return false;
        for (int i = 0; i < kClients; ++i) {
            if (cliNets[i]->GetLocalClientId() == 0u) return false;
        }
        return true;
    };
    for (int step = 0; step < 240 && !allClientsReady(); ++step) {
        srvNet.Poll(0.016f);
        for (int i = 0; i < kClients; ++i) cliNets[i]->Poll(0.016f);
        if (!allClientsReady()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(srvNet.GetConnectedPeerCount() == static_cast<std::size_t>(kClients));
    for (int i = 0; i < kClients; ++i) {
        CHECK(cliNets[i]->GetLocalClientId() != 0u);
    }

    // 注册 16 个玩家实体（前 15 个在原点附近相互可见，第 16 个在 200m 外超出 AOI）以及 30 个额外实体测试带宽预算
    for (int i = 0; i < kClients; ++i) {
        ReplicatedEntityState st;
        st.netId = static_cast<std::uint32_t>(100 + i);
        st.position = (i == 15) ? Vec3(200.0f, 0.0f, 0.0f) : Vec3(static_cast<float>(i) * 1.5f, 0.0f, 0.0f);
        repServer.RegisterEntity(st);
        const std::uint32_t cid = cliNets[i]->GetLocalClientId();
        REQUIRE(cid != 0u);
        repServer.BindClientAvatar(cid, st.netId);
    }
    for (int k = 0; k < 30; ++k) {
        ReplicatedEntityState prop;
        prop.netId = static_cast<std::uint32_t>(500 + k);
        prop.position = Vec3(5.0f, 0.0f, static_cast<float>(k) * 0.5f);
        repServer.RegisterEntity(prop);
    }

    // 客户端 0 发送连续移动输入（预测+和解），其余客户端轮询同步
    for (std::uint32_t seq = 1; seq <= 30; ++seq) {
        ClientInputCmd cmd;
        cmd.seq = seq;
        cmd.dt = 1.0f / 30.0f;
        cmd.moveDir = Vec3(0.0f, 0.0f, 1.0f);
        repClients[0].SendInput(*cliNets[0], cmd);

        srvNet.Poll(1.0f / 30.0f);
        repServer.Step(srvNet, 1.0f / 30.0f);
        // 校验每个客户端单 tick 下发字节严格不超 maxBytesPerClientPerTick
        for (int i = 0; i < kClients; ++i) {
            CHECK(repServer.GetLastTickBytesSent(cliNets[i]->GetLocalClientId()) <= repCfg.maxBytesPerClientPerTick);
        }
        for (int i = 0; i < kClients; ++i) {
            cliNets[i]->Poll(1.0f / 30.0f);
            repClients[i].Step(*cliNets[i], 1.0f / 30.0f);
        }
    }
    // 冲刷在途延迟包并完成最终和解
    cliNets[0]->SetFaultSimulation(NetFaultConfig{});
    for (int s = 0; s < 15; ++s) {
        srvNet.Poll(1.0f / 30.0f);
        repServer.Step(srvNet, 1.0f / 30.0f);
        for (int i = 0; i < kClients; ++i) {
            cliNets[i]->Poll(1.0f / 30.0f);
            repClients[i].Step(*cliNets[i], 1.0f / 30.0f);
        }
    }

    // 验证空间 AOI：客户端 0 可见近处实体，绝不可见 200m 外的 netId=115
    CHECK(!repClients[0].HasRemoteEntity(115u));
    CHECK(repClients[0].GetRemoteEntityCount() >= 5u);

    // 验证客户端 0 本地预测/和解位置与服务端权威位置精确收敛
    const auto* auth0 = repServer.GetEntityState(100u);
    REQUIRE(auth0 != nullptr);
    CHECK(auth0->position.z > 4.0f);
    CHECK(glm::distance(repClients[0].GetLocalState().position, auth0->position) < 0.05f);

    // 验证延迟补偿命中回溯：客户端 1（位于 (1.5, 0, 0)）朝客户端 0 历史位置射出射线应精确命中
    const auto rewindHit = repServer.ValidateHitRewind(
        30.0f,
        Vec3(0.0f, 1.0f, auth0->position.z - 5.0f),
        Vec3(0.0f, 0.0f, 1.0f),
        20.0f,
        101u
    );
    CHECK(rewindHit.hit);
    CHECK(rewindHit.networkId == 100u);

    for (auto& cn : cliNets) cn->Disconnect();
    srvNet.Disconnect();
}

TEST_CASE("Net Regression: AEAD anti-reflection, oversized Unreliable rejection, and ACK baseline reconciliation") {
    using namespace vipterra;

    const std::array<std::uint8_t, 32> kPsk{
        21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,
        37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52
    };

    // 1. 双向加密信道隔离（无 nonce 冲突/重放误杀）+ 超大 Unreliable 包拒绝分片
    {
        NetworkManager srv, cli;
        srv.SetPreSharedKey(kPsk);
        cli.SetPreSharedKey(kPsk);
        REQUIRE(srv.StartServer(0, 4));
        REQUIRE(cli.Connect("127.0.0.1", srv.GetBoundPort()));
        for (int i = 0; i < 40; ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            if (srv.GetConnectedPeerCount() == 1u && cli.GetConnectedPeerCount() == 1u) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(srv.GetConnectedPeerCount() == 1u);
        const std::uint32_t cid = cli.GetLocalClientId();
        (void)srv.DrainEvents();
        (void)cli.DrainEvents();

        std::vector<std::uint8_t> oversized(2048u, 0xABu);
        CHECK_FALSE(cli.SendToServer(NetChannel::UnreliableSequenced, oversized.data(), oversized.size()));

        for (std::uint8_t k = 0; k < 10u; ++k) {
            const std::uint8_t cMsg[4] = {'C', 'L', 'I', k};
            const std::uint8_t sMsg[4] = {'S', 'R', 'V', k};
            CHECK(cli.SendToServer(NetChannel::UnreliableSequenced, cMsg, sizeof(cMsg)));
            CHECK(srv.SendToClient(cid, NetChannel::UnreliableSequenced, sMsg, sizeof(sMsg)));
        }
        int srvRx = 0, cliRx = 0;
        for (int i = 0; i < 30 && (srvRx < 10 || cliRx < 10); ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            for (const auto& ev : srv.DrainEvents()) {
                if (ev.type == NetEventType::Packet) ++srvRx;
            }
            for (const auto& ev : cli.DrainEvents()) {
                if (ev.type == NetEventType::Packet) ++cliRx;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(srvRx == 10);
        CHECK(cliRx == 10);
        CHECK(srv.GetStats().droppedAuthPackets == 0u);
        CHECK(cli.GetStats().droppedAuthPackets == 0u);
        cli.Disconnect();
        srv.Disconnect();
    }

    // 2. 紧带宽预算 + 丢包下快照 ACK 基线保持与客户端和解防双重步进
    {
        NetworkManager srvNet, cliNet;
        srvNet.SetPreSharedKey(kPsk);
        cliNet.SetPreSharedKey(kPsk);
        REQUIRE(srvNet.StartServer(0, 4));
        REQUIRE(cliNet.Connect("127.0.0.1", srvNet.GetBoundPort()));
        for (int i = 0; i < 40; ++i) {
            srvNet.Poll(0.01f);
            cliNet.Poll(0.01f);
            if (srvNet.GetConnectedPeerCount() == 1u && cliNet.GetConnectedPeerCount() == 1u) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(srvNet.GetConnectedPeerCount() == 1u);

        ReplicationConfig cfg;
        cfg.tickRateHz = 30.0f;
        cfg.aoiRadius = 60.0f;
        cfg.maxBytesPerClientPerTick = 128u;
        cfg.moveSpeed = 6.0f;

        ReplicationServer repServer;
        ReplicationClient repClient;
        repServer.Configure(cfg);
        repClient.Configure(cfg);

        ReplicatedEntityState avatar;
        avatar.netId = 1u;
        repServer.RegisterEntity(avatar);
        repServer.BindClientAvatar(cliNet.GetLocalClientId(), 1u);
        for (std::uint32_t k = 2u; k <= 20u; ++k) {
            ReplicatedEntityState prop;
            prop.netId = k;
            prop.position = Vec3(static_cast<float>(k), 0.0f, 0.0f);
            repServer.RegisterEntity(prop);
        }

        NetFaultConfig fc;
        fc.enabled = true;
        fc.dropRate = 0.25f;
        fc.seed = 9001u;
        cliNet.SetFaultSimulation(fc);

        for (std::uint32_t seq = 1u; seq <= 15u; ++seq) {
            ClientInputCmd cmd;
            cmd.seq = seq;
            cmd.dt = 1.0f / 30.0f;
            cmd.moveDir = Vec3(1.0f, 0.0f, 0.0f);
            repClient.SendInput(cliNet, cmd);
            srvNet.Poll(1.0f / 30.0f);
            repServer.Step(srvNet, 1.0f / 30.0f);
            cliNet.Poll(1.0f / 30.0f);
            repClient.Step(cliNet, 1.0f / 30.0f);
        }

        cliNet.SetFaultSimulation(NetFaultConfig{});
        for (int s = 0; s < 25; ++s) {
            srvNet.Poll(1.0f / 30.0f);
            repServer.Step(srvNet, 1.0f / 30.0f);
            cliNet.Poll(1.0f / 30.0f);
            repClient.Step(cliNet, 1.0f / 30.0f);
        }

        const auto* auth = repServer.GetEntityState(1u);
        REQUIRE(auth != nullptr);
        CHECK(auth->position.x > 1.0f);
        CHECK(glm::distance(repClient.GetLocalState().position, auth->position) < 0.05f);
        cliNet.Disconnect();
        srvNet.Disconnect();
    }
}

TEST_CASE("Net Regression: per-peer nonce isolation, SnapshotInterpolator RemoveEntity & Replication AOI/despawn/tick guards") {
    using namespace vipterra;

    const std::array<std::uint8_t, 32> kPsk{
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
        17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    };

    // 1. 同服双客户端独立加密 Nonce 计数（互不干扰且 0 鉴权丢包），以及服务端按客户端并发收发
    {
        NetworkManager srv, cA, cB;
        srv.SetPreSharedKey(kPsk);
        cA.SetPreSharedKey(kPsk);
        cB.SetPreSharedKey(kPsk);
        REQUIRE(srv.StartServer(0, 8));
        REQUIRE(cA.Connect("127.0.0.1", srv.GetBoundPort()));
        REQUIRE(cB.Connect("127.0.0.1", srv.GetBoundPort()));
        for (int i = 0; i < 40; ++i) {
            srv.Poll(0.01f);
            cA.Poll(0.01f);
            cB.Poll(0.01f);
            if (srv.GetConnectedPeerCount() == 2u && cA.GetConnectedPeerCount() == 1u && cB.GetConnectedPeerCount() == 1u) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(srv.GetConnectedPeerCount() == 2u);
        (void)srv.DrainEvents();
        (void)cA.DrainEvents();
        (void)cB.DrainEvents();

        for (int m = 0; m < 8; ++m) {
            const std::vector<std::uint8_t> msgA = {0xAAu, static_cast<std::uint8_t>(m)};
            const std::vector<std::uint8_t> msgB = {0xBBu, static_cast<std::uint8_t>(m)};
            CHECK(srv.SendToClient(cA.GetLocalClientId(), NetChannel::ReliableOrdered, msgA.data(), msgA.size()));
            CHECK(srv.SendToClient(cB.GetLocalClientId(), NetChannel::ReliableOrdered, msgB.data(), msgB.size()));
            CHECK(cA.SendToServer(NetChannel::ReliableOrdered, msgA.data(), msgA.size()));
            CHECK(cB.SendToServer(NetChannel::ReliableOrdered, msgB.data(), msgB.size()));
        }
        int rxA = 0, rxB = 0, srvRx = 0;
        for (int step = 0; step < 30; ++step) {
            srv.Poll(0.01f);
            cA.Poll(0.01f);
            cB.Poll(0.01f);
            for (const auto& ev : srv.DrainEvents()) if (ev.type == NetEventType::Packet) ++srvRx;
            for (const auto& ev : cA.DrainEvents()) if (ev.type == NetEventType::Packet) ++rxA;
            for (const auto& ev : cB.DrainEvents()) if (ev.type == NetEventType::Packet) ++rxB;
            if (srvRx == 16 && rxA == 8 && rxB == 8) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(srvRx == 16);
        CHECK(rxA == 8);
        CHECK(rxB == 8);
        CHECK(srv.GetStats().droppedAuthPackets == 0u);
        CHECK(cA.GetStats().droppedAuthPackets == 0u);
        CHECK(cB.GetStats().droppedAuthPackets == 0u);
        cA.Disconnect();
        cB.Disconnect();
        srv.Disconnect();
    }

    // 2. SnapshotInterpolator RemoveEntity 立即清除历史，且 ReplicationServer UnregisterEntity 正确清理远端 Despawn
    {
        SnapshotInterpolator interp;
        interp.PushSnapshot(55u, {1.0, Vec3(1, 2, 3), Quat(1, 0, 0, 0), Vec3(0)});
        interp.PushSnapshot(55u, {2.0, Vec3(4, 5, 6), Quat(1, 0, 0, 0), Vec3(0)});
        Vec3 posOut(0.0f);
        Quat rotOut(1, 0, 0, 0);
        CHECK(interp.Sample(55u, 1.5, posOut, rotOut));
        interp.RemoveEntity(55u);
        CHECK_FALSE(interp.Sample(55u, 1.5, posOut, rotOut));

        NetworkManager srv, cli;
        srv.SetPreSharedKey(kPsk);
        cli.SetPreSharedKey(kPsk);
        REQUIRE(srv.StartServer(0, 4));
        REQUIRE(cli.Connect("127.0.0.1", srv.GetBoundPort()));
        for (int i = 0; i < 40; ++i) {
            srv.Poll(0.01f);
            cli.Poll(0.01f);
            if (srv.GetConnectedPeerCount() == 1u && cli.GetConnectedPeerCount() == 1u) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(srv.GetConnectedPeerCount() == 1u);

        ReplicationConfig cfg;
        cfg.tickRateHz = 30.0f;
        cfg.aoiRadius = 50.0f;
        ReplicationServer repSrv;
        ReplicationClient repCli;
        repSrv.Configure(cfg);
        repCli.Configure(cfg);

        ReplicatedEntityState avatar;
        avatar.netId = 1u;
        repSrv.RegisterEntity(avatar);
        repSrv.BindClientAvatar(cli.GetLocalClientId(), 1u);

        ReplicatedEntityState npc;
        npc.netId = 2u;
        npc.position = Vec3(5.0f, 0.0f, 0.0f);
        repSrv.RegisterEntity(npc);

        for (int s = 0; s < 10; ++s) {
            srv.Poll(1.0f / 30.0f);
            repSrv.Step(srv, 1.0f / 30.0f);
            cli.Poll(1.0f / 30.0f);
            repCli.Step(cli, 1.0f / 30.0f);
        }
        CHECK(repCli.HasRemoteEntity(2u));

        // 服务端销毁实体 2 -> 下发的 Despawn 应使客户端立刻清除远端实体与插值记录
        repSrv.UnregisterEntity(2u);
        for (int s = 0; s < 10; ++s) {
            srv.Poll(1.0f / 30.0f);
            repSrv.Step(srv, 1.0f / 30.0f);
            cli.Poll(1.0f / 30.0f);
            repCli.Step(cli, 1.0f / 30.0f);
        }
        CHECK_FALSE(repCli.HasRemoteEntity(2u));
        cli.Disconnect();
        srv.Disconnect();
    }
}
