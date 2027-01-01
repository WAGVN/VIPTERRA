/**
 * @file test_voxel_mc1144.cpp
 * @brief Minecraft 1.14.4 级体素引擎单元测试（256 高度、非立方体几何、物理碰撞即时失效重建、流体反应、红石信号、多维度、结构旋转落盘、V2 RLE）
 */

#include <doctest/doctest.h>

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/ecs/World.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

using namespace vipterra;

TEST_CASE("VoxelWorld MC 1.14.4 - 256 高度、8 种方块几何与物理碰撞即时刷新") {
    VoxelWorld voxels;
    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));
    voxels.BuildDefaultAtlas(assets);
    voxels.GetOrCreateChunk(0, 0);

    // 1. 256 高度与状态读写
    CHECK(voxels.SetBlockState(4, 220, 4, 3, 2));
    CHECK(voxels.GetBlock(4, 220, 4) == 3);
    CHECK(voxels.GetBlockMeta(4, 220, 4) == 2);

    // 2. 放置非立方体方块：半砖 (16)、楼梯 (17)、火把 (18)、十字植物 (19)、栅栏 (20)、雪层 (24)
    CHECK(voxels.SetBlockState(2, 10, 2, 16, 0)); // 下半砖
    CHECK(voxels.SetBlockState(3, 10, 2, 17, 1)); // 楼梯朝向 1
    CHECK(voxels.SetBlockState(4, 10, 2, 18, 0)); // 火把 (cutout + 自发光 14)
    CHECK(voxels.SetBlockState(5, 10, 2, 19, 0)); // 十字草 (cutout + 非实心)
    CHECK(voxels.SetBlockState(6, 10, 2, 20, 0)); // 栅栏
    CHECK(voxels.SetBlockState(7, 10, 2, 20, 0)); // 相邻栅栏自动连接横梁
    CHECK(voxels.SetBlockState(8, 10, 2, 24, 3)); // 4 层厚雪

    MeshData opaque, liquid, cutout, collision;
    voxels.RebuildChunkMeshes(0, 0, opaque, liquid, &cutout, &collision);
    CHECK(!opaque.indices.empty());
    CHECK(!cutout.indices.empty());
    CHECK(!collision.indices.empty());

    // 3. 验证物理碰撞同步及挖掉方块后即时失效重建（Bug 修复验证）
    voxels.SetBlock(10, 5, 10, 3);
    voxels.SyncToWorld(world, assets, nullptr, &physics);
    const RaycastHit hitBefore = physics.Raycast(Vec3(10.5f, 8.0f, 10.5f), Vec3(0.0f, -1.0f, 0.0f), 10.0f);
    CHECK(hitBefore.hit);

    // 挖掉 (10, 5, 10) 后立即 SyncToWorld，射线必须穿透不再命中该位置
    voxels.SetBlock(10, 5, 10, kBlockAir);
    voxels.SyncToWorld(world, assets, nullptr, &physics);
    const RaycastHit hitAfter = physics.Raycast(Vec3(10.5f, 8.0f, 10.5f), Vec3(0.0f, -1.0f, 0.0f), 10.0f);
    CHECK(!hitAfter.hit);

    physics.Shutdown();
}

TEST_CASE("VoxelWorld MC 1.14.4 - 流体扩散/无限水/黑曜石反应、红石信号、多维度、生物群系、方块实体、结构模板与 V2 RLE") {
    VoxelWorld voxels;
    AssetManager assets;
    World world;
    voxels.BuildDefaultAtlas(assets);
    voxels.GetOrCreateChunk(0, 0);

    // 1. 生物群系与方块实体 JSON 存储
    voxels.SetBiome(5, 5, 7);
    CHECK(voxels.GetBiome(5, 5) == 7);
    voxels.SetBlockState(5, 12, 5, 15, 0);
    voxels.SetBlockEntityData(5, 12, 5, R"({"type":"chest","items":[{"id":"diamond","count":3}]})");
    CHECK(voxels.GetBlockEntityData(5, 12, 5).find("diamond") != std::string::npos);

    // 2. 搭建石槽测试水扩散、无限水与水+岩浆反应
    for (int x = 1; x <= 9; ++x) {
        for (int z = 1; z <= 5; ++z) {
            voxels.SetBlock(x, 1, z, 3); // 石底
        }
    }
    // 无限水测试：(2,2,2) 与 (4,2,2) 放水源，(3,2,2) 应被生成新水源 (meta == 0)
    voxels.SetBlockState(2, 2, 2, 8, 0);
    voxels.SetBlockState(4, 2, 2, 8, 0);
    CHECK(voxels.StepFluidAt(2, 2, 2));
    CHECK(voxels.GetBlock(3, 2, 2) == 8);
    CHECK(voxels.GetBlockMeta(3, 2, 2) == 0);

    // 水 + 岩浆反应：水源旁边放岩浆源 -> 应生成黑曜石 (14)
    voxels.SetBlockState(7, 2, 4, 8, 0);  // 水源
    voxels.SetBlockState(8, 2, 4, 13, 0); // 岩浆源
    voxels.StepFluidAt(7, 2, 4);
    CHECK(voxels.GetBlock(8, 2, 4) == 14); // 黑曜石

    // 流动岩浆与水接触 -> 圆石 (4)
    voxels.SetBlockState(6, 2, 4, 13, 1); // 流动岩浆
    voxels.StepFluidAt(7, 2, 4);
    CHECK(voxels.GetBlock(6, 2, 4) == 4); // 圆石

    // 3. 红石信号网络（红石火把 22 -> 红石线 21 -> 中继器 23 -> 红石线 21）
    voxels.SetBlockState(2, 2, 8, 22, 0);  // 信号源 15
    voxels.SetBlockState(3, 2, 8, 21, 0);  // 线 -> 15
    voxels.SetBlockState(4, 2, 8, 21, 0);  // 线 -> 14
    voxels.SetBlockState(5, 2, 8, 23, 3);  // 中继器朝向 +X (3)
    voxels.SetBlockState(6, 2, 8, 21, 0);  // 中继器输出 -> 15
    voxels.UpdateRedstoneNetwork(2, 2, 8);
    CHECK(voxels.GetRedstonePower(3, 2, 8) == 15);
    CHECK(voxels.GetRedstonePower(4, 2, 8) == 14);
    CHECK(voxels.GetRedstonePower(5, 2, 8) == 15);
    CHECK(voxels.GetRedstonePower(6, 2, 8) == 15);

    // 4. 计划刻与随机刻（填充足量方块并采样随机刻，验证确定性触发）
    for (int x = 0; x < 16; ++x) {
        for (int z = 0; z < 16; ++z) {
            voxels.SetBlock(x, 0, z, 3);
        }
    }
    voxels.ScheduleBlockTick(IVec3(2, 2, 8), 2, 0, "redstone");
    const auto t1 = voxels.StepSimulationTick(256);
    CHECK(t1.scheduledEvents.empty());
    const auto t2 = voxels.StepSimulationTick(256);
    CHECK(t2.scheduledEvents.size() == 1);
    CHECK(t2.randomEvents.size() > 0);

    // 5. 结构模板抓取与旋转落盘
    voxels.SetBlockState(12, 2, 12, 15, 0);
    voxels.SetBlockState(13, 2, 12, 17, 0); // 楼梯朝向 0
    const VoxelStructure st = voxels.CaptureStructure(IVec3(12, 2, 12), IVec3(13, 2, 12), "MiniStair");
    voxels.StampStructure(IVec3(12, 5, 12), st, 1, false, false, true);
    CHECK(voxels.GetBlock(12, 5, 12) == 15);
    CHECK(voxels.GetBlock(12, 5, 13) == 17);
    CHECK(voxels.GetBlockMeta(12, 5, 13) == 1);

    // 6. 跨区块光照边界标脏修复 + 昼夜天光倍率
    voxels.GetOrCreateChunk(1, 0);
    voxels.SetBlock(15, 15, 8, 12); // 放在 chunk(0,0) 边界 x=15
    CHECK(voxels.GetBlockLight(16, 15, 8) == 14);
    CHECK(voxels.GetChunk(1, 0)->meshDirty);
    voxels.SetSkyLightMultiplier(0.25f);
    CHECK(voxels.GetSkyLightMultiplier() == doctest::Approx(0.25f));

    // 7. V2 RLE 序列化往返（含方块、meta、生物群系与方块实体）
    const auto rle = voxels.SerializeChunkRle(0, 0);
    REQUIRE(!rle.empty());
    VoxelWorld restored;
    int rx = 0, rz = 0;
    REQUIRE(restored.DeserializeChunkRle(rle.data(), rle.size(), &rx, &rz));
    CHECK(rx == 0);
    CHECK(rz == 0);
    CHECK(restored.GetBiome(5, 5) == 7);
    CHECK(restored.GetBlockMeta(13, 2, 12) == 0);
    CHECK(restored.GetBlockEntityData(5, 12, 5).find("diamond") != std::string::npos);

    // 8. 多维度隔离（主世界 0 vs 下界 -1）
    voxels.SetDimension(-1, &world);
    CHECK(voxels.GetDimension() == -1);
    CHECK(voxels.GetChunkCount() == 0);
    voxels.SetBlock(0, 10, 0, 14);
    voxels.SetDimension(0, &world);
    CHECK(voxels.GetBlock(0, 10, 0) != 14);
    voxels.SetDimension(-1, &world);
    CHECK(voxels.GetBlock(0, 10, 0) == 14);
}

TEST_CASE("VoxelWorld Performance - 零昼夜重建、渲染物理脏分离、贪心碰撞合面与 36 区块并行构建") {
    VoxelWorld voxels;
    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));
    voxels.BuildDefaultAtlas(assets);

    // 1. 构造 16x16 平坦地面区块，验证 2D 贪心合面将碰撞网格压缩至 <= 12 个三角形（<= 36 索引）
    voxels.GetOrCreateChunk(0, 0);
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            voxels.SetBlock(x, 4, z, 3);
        }
    }
    voxels.RecomputeAllLighting();

    MeshData opaque, liquid, cutout, collision;
    voxels.RebuildChunkMeshes(0, 0, opaque, liquid, &cutout, &collision);
    CHECK(collision.indices.size() <= 36u);

    voxels.SyncToWorld(world, assets, nullptr, &physics);
    CHECK(!voxels.GetChunk(0, 0)->meshDirty);
    CHECK(!voxels.GetChunk(0, 0)->collisionDirty);

    // 验证物理射线对贪心合并碰撞网格依然 100% 命中，挖掉一格后立即穿透
    CHECK(physics.Raycast(Vec3(8.5f, 10.0f, 8.5f), Vec3(0.0f, -1.0f, 0.0f), 20.0f).hit);
    voxels.SetBlock(8, 4, 8, kBlockAir);
    CHECK(voxels.GetChunk(0, 0)->collisionDirty);
    voxels.SyncToWorld(world, assets, nullptr, &physics);
    CHECK(!physics.Raycast(Vec3(8.5f, 10.0f, 8.5f), Vec3(0.0f, -1.0f, 0.0f), 20.0f).hit);

    // 2. 动态天光倍率与季节植被色更新不得标脏任何区块的渲染或碰撞网格
    voxels.SetSkyLightMultiplier(0.35f);
    voxels.SetFoliageTints(Vec3(0.9f, 0.5f, 0.2f), Vec3(0.95f, 0.4f, 0.15f));
    CHECK(!voxels.GetChunk(0, 0)->meshDirty);
    CHECK(!voxels.GetChunk(0, 0)->collisionDirty);

    // 3. 36 区块（6x6）全图生成 + 全图光照重算 + 多线程并行 SyncToWorld
    VoxelWorld benchWorld;
    AssetManager benchAssets;
    World benchEcs;
    benchWorld.BuildDefaultAtlas(benchAssets);
    for (int cz = -3; cz <= 2; ++cz) {
        for (int cx = -3; cx <= 2; ++cx) {
            benchWorld.GenerateChunkTerrain(cx, cz, 1234u);
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    benchWorld.RecomputeAllLighting();
    benchWorld.SyncToWorld(benchEcs, benchAssets, nullptr, nullptr);
    const auto t1 = std::chrono::steady_clock::now();
    const double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    CHECK(benchWorld.GetChunkCount() == 36);
    CHECK(totalMs < 4000.0);

    // 验证分帧预算参数：全标脏后限流每帧只提交 4 个区块
    benchWorld.GetChunk(0, 0)->meshDirty = true;
    benchWorld.GetChunk(1, 0)->meshDirty = true;
    benchWorld.GetChunk(-1, 0)->meshDirty = true;
    benchWorld.GetChunk(0, 1)->meshDirty = true;
    benchWorld.GetChunk(0, -1)->meshDirty = true;
    const Vec3 origin(0.0f);
    benchWorld.SyncToWorld(benchEcs, benchAssets, nullptr, nullptr, 2, &origin);
    int remainingDirty = 0;
    for (int cz = -3; cz <= 2; ++cz) {
        for (int cx = -3; cx <= 2; ++cx) {
            if (benchWorld.GetChunk(cx, cz)->meshDirty) ++remainingDirty;
        }
    }
    CHECK(remainingDirty == 3);

    // 4. 回归校验：区块完全挖空后 SyncToWorld 销毁实体，绝不在区块原点留下 1x1x1 幽灵物理碰撞盒
    {
        VoxelWorld emptyWorld;
        AssetManager emptyAssets;
        World emptyEcs;
        PhysicsWorld emptyPhys;
        REQUIRE(emptyPhys.Initialize(nullptr, &emptyAssets));
        emptyWorld.BuildDefaultAtlas(emptyAssets);
        emptyWorld.GetOrCreateChunk(0, 0);
        emptyWorld.SetBlock(0, 0, 0, 3);
        emptyWorld.SyncToWorld(emptyEcs, emptyAssets, nullptr, &emptyPhys);
        CHECK(emptyPhys.Raycast(Vec3(0.5f, 5.0f, 0.5f), Vec3(0.0f, -1.0f, 0.0f), 10.0f).hit);

        emptyWorld.SetBlock(0, 0, 0, kBlockAir);
        emptyWorld.SyncToWorld(emptyEcs, emptyAssets, nullptr, &emptyPhys);
        CHECK(!emptyPhys.Raycast(Vec3(0.5f, 5.0f, 0.5f), Vec3(0.0f, -1.0f, 0.0f), 10.0f).hit);
        emptyPhys.Shutdown();
    }

    // 5. Wave 5 回归：边界邻居自动标脏、BulkEdit + FillColumn、V2 CRC32 坏包拒收
    {
        VoxelWorld bw;
        AssetManager ba;
        World be;
        bw.BuildDefaultAtlas(ba);
        bw.GetOrCreateChunk(0, 0);
        bw.SetBlock(15, 10, 8, 3);
        bw.SyncToWorld(be, ba);
        CHECK(!bw.GetChunk(0, 0)->meshDirty);

        // 在邻区块 (1,0) 加载并填充后，(0,0) 边界自动标脏
        bw.GenerateChunkTerrain(1, 0, 42u);
        CHECK(bw.GetChunk(0, 0)->meshDirty);
        bw.SyncToWorld(be, ba);
        CHECK(!bw.GetChunk(0, 0)->meshDirty);

        // 卸载邻区块 (1,0) 后，存活的 (0,0) 必须被自动标脏更新暴露边界面
        bw.UpdateStreaming(Vec3(-16.0f, 40.0f, 8.0f), 0, 1, 42u, &be);
        CHECK(bw.GetChunk(1, 0) == nullptr);
        REQUIRE(bw.GetChunk(0, 0) != nullptr);
        CHECK(bw.GetChunk(0, 0)->meshDirty);

        VoxelWorld bulkW;
        bulkW.BeginBulkEdit();
        CHECK(bulkW.FillColumn(4, 4, 0, 20, 3));
        bulkW.EndBulkEdit(true);
        CHECK(bulkW.GetTopSolidY(4, 4) == 20);
        CHECK(bulkW.GetSunLight(4, 21, 4) == 15);

        std::vector<std::uint8_t> rle = bulkW.SerializeChunkRle(0, 0);
        REQUIRE(rle.size() > 18);
        rle[rle.size() - 5] ^= 0xFFu; // 篡改荷载字节破坏 CRC32
        VoxelWorld corruptCheck;
        CHECK_FALSE(corruptCheck.DeserializeChunkRle(rle.data(), rle.size()));
        CHECK(corruptCheck.GetChunkCount() == 0u);
    }

    physics.Shutdown();
}

TEST_CASE("VOX-01 & VOX-02 - Section 竖直边界标脏与 4 参/7 参 RebuildChunkMeshes 缓存隔离") {
    auto countNormalVerts = [](const MeshData& m, const Vec3& dir) {
        int c = 0;
        for (const auto& v : m.vertices) {
            if (glm::dot(v.normal, dir) > 0.9f) ++c;
        }
        return c;
    };

    // 1. y=15 (Section 0) 与 y=16 (Section 1) 边界删除/添加不透明方块
    {
        VoxelWorld voxels;
        AssetManager assets;
        World world;
        voxels.BuildDefaultAtlas(assets);
        voxels.SetBlock(5, 15, 5, 1);
        voxels.SetBlock(5, 16, 5, 1);
        voxels.SyncToWorld(world, assets);

        VoxelChunk* ch = voxels.GetChunk(0, 0);
        REQUIRE(ch != nullptr);
        CHECK(ch->sectionCache[1].opaqueVerts.size() == 20u);

        // 删除 y=15 后，Section 0 与 Section 1 都应标脏，y=16 露出底面 (24 verts, 4 downVerts)
        voxels.SetBlock(5, 15, 5, kBlockAir);
        CHECK((ch->sectionDirtyMask & 0x03u) == 0x03u);
        voxels.SyncToWorld(world, assets);

        MeshData opaque, liquid, cutout, collision, emissive;
        voxels.RebuildChunkMeshes(0, 0, opaque, liquid, &cutout, &collision, &emissive);
        CHECK(opaque.vertices.size() == 24u);
        CHECK(opaque.indices.size() == 36u);
        CHECK(countNormalVerts(opaque, Vec3(0.0f, -1.0f, 0.0f)) == 4);

        // 与强制 MarkAllSectionsDirty 结果完全一致
        ch->MarkAllSectionsDirty();
        MeshData forcedOp, forcedLiq, forcedCut, forcedCol, forcedEm;
        voxels.RebuildChunkMeshes(0, 0, forcedOp, forcedLiq, &forcedCut, &forcedCol, &forcedEm);
        CHECK(opaque.vertices.size() == forcedOp.vertices.size());
        CHECK(countNormalVerts(opaque, Vec3(0.0f, -1.0f, 0.0f)) == countNormalVerts(forcedOp, Vec3(0.0f, -1.0f, 0.0f)));
    }

    // 2. y=31 (Section 1) 与 y=32 (Section 2) 边界：液体 + 透明玻璃 + 跨 4 参调用不污染缓存
    {
        VoxelWorld voxels;
        AssetManager assets;
        World world;
        voxels.BuildDefaultAtlas(assets);
        voxels.SetBlock(6, 31, 6, 1); // 石头在 y=31
        voxels.SetBlock(6, 32, 6, 1); // 石头在 y=32
        voxels.SetBlock(8, 31, 8, 8); // 水在 y=31
        voxels.SetBlock(8, 32, 8, 8); // 水在 y=32
        voxels.SetBlock(10, 31, 10, 19); // 十字草 (cutout) 在 y=31
        voxels.SyncToWorld(world, assets);

        VoxelChunk* ch = voxels.GetChunk(0, 0);
        REQUIRE(ch != nullptr);

        // 4 参数重载调用后，sectionCache 标志仍保持规范 true，不触发隐性全重建
        MeshData op4, liq4;
        voxels.RebuildChunkMeshes(0, 0, op4, liq4);
        CHECK(ch->sectionCache[1].builtWithCutout);
        CHECK(ch->sectionCache[1].builtWithEmissive);
        CHECK(op4.vertices.size() > 20u); // 包含并入的 cutout 十字草

        // 删除 y=32 的石头与水，Section 1 必须标脏并露出 y=31 的顶面
        voxels.SetBlock(6, 32, 6, kBlockAir);
        voxels.SetBlock(8, 32, 8, kBlockAir);
        CHECK((ch->sectionDirtyMask & (1u << 1)) != 0u);
        CHECK((ch->sectionDirtyMask & (1u << 2)) != 0u);
        voxels.SyncToWorld(world, assets);

        MeshData op7, liq7, cut7, col7, em7;
        voxels.RebuildChunkMeshes(0, 0, op7, liq7, &cut7, &col7, &em7);
        CHECK(countNormalVerts(op7, Vec3(0.0f, 1.0f, 0.0f)) == 4);
        CHECK(countNormalVerts(liq7, Vec3(0.0f, 1.0f, 0.0f)) == 4);
        CHECK(!cut7.vertices.empty());
    }
}

namespace {
double GetProcessRssMbMem01() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
#endif
    return 0.0;
}
} // namespace

TEST_CASE("MEM-01: 体素 36 区块 RSS <= 50MB 及 100/400 区块卸载清理验证") {
    // 1. 36 区块完整同步（含 Jolt 碰撞）RSS 增量 <= 50 MB 且卸载后 AssetManager 零残留
    {
        VoxelWorld voxels;
        AssetManager assets;
        World world;
        PhysicsWorld physics;
        REQUIRE(physics.Initialize(nullptr, &assets));
        voxels.BuildDefaultAtlas(assets);
        voxels.SetCleanupTargets(&assets, nullptr);
        const std::size_t baselineAssetBytes = assets.GetTotalCpuBytes();

        const double rssBefore = GetProcessRssMbMem01();
        for (int cz = -3; cz <= 2; ++cz) {
            for (int cx = -3; cx <= 2; ++cx) {
                voxels.GenerateChunkTerrain(cx, cz, 4242u);
            }
        }
        voxels.RecomputeAllLighting();
        voxels.SyncToWorld(world, assets, nullptr, &physics);
        const double rssAfter36 = GetProcessRssMbMem01();
        const double rssDelta36 = std::max(0.0, rssAfter36 - rssBefore);
        CHECK(voxels.GetChunkCount() == 36u);
        CHECK(rssDelta36 <= 50.0);

        // 卸载全部区块后，AssetManager 中体素区块网格必须被彻底释放
        voxels.Clear(&world);
        CHECK(voxels.GetChunkCount() == 0u);
        CHECK(assets.GetTotalCpuBytes() <= baselineAssetBytes + 65536u);
        physics.Shutdown();
    }

    // 2. 100 区块流式生成与缩圈卸载
    {
        VoxelWorld voxels;
        AssetManager assets;
        World world;
        voxels.BuildDefaultAtlas(assets);
        voxels.SetCleanupTargets(&assets, nullptr);
        const std::size_t baselineAssetBytes = assets.GetTotalCpuBytes();

        voxels.UpdateStreaming(Vec3(0.0f), 5, 5, 99u, &world, 160, false);
        CHECK(voxels.GetChunkCount() >= 81u);
        voxels.SyncToWorld(world, assets, nullptr, nullptr);

        // 缩圈并远移中心，触发旧区块卸载与清理
        voxels.UpdateStreaming(Vec3(2048.0f, 0.0f, 2048.0f), 1, 1, 99u, &world, 16, true);
        voxels.Clear(&world);
        CHECK(assets.GetTotalCpuBytes() <= baselineAssetBytes + 65536u);
    }

    // 3. 400 区块（20x20）生成与清理稳定性
    {
        VoxelWorld voxels;
        AssetManager assets;
        World world;
        voxels.BuildDefaultAtlas(assets);
        voxels.SetCleanupTargets(&assets, nullptr);
        const std::size_t baselineAssetBytes = assets.GetTotalCpuBytes();

        for (int cz = -10; cz < 10; ++cz) {
            for (int cx = -10; cx < 10; ++cx) {
                voxels.GenerateChunkTerrain(cx, cz, 777u);
            }
        }
        CHECK(voxels.GetChunkCount() == 400u);
        voxels.SyncToWorld(world, assets, nullptr, nullptr);
        voxels.Clear(&world);
        CHECK(voxels.GetChunkCount() == 0u);
        CHECK(assets.GetTotalCpuBytes() <= baselineAssetBytes + 65536u);
    }
}

TEST_CASE("SAVE-02: 存档 64MB 上限防 OOM、截断/篡改 CRC32 校验、V1 兼容与 Schema 版本迁移") {
    namespace fs = std::filesystem;
    const std::string dir = "test_output/save02";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    // 1. 伪造 3GB payload 长度头不得崩溃或 OOM
    {
        const std::string forgedPath = dir + "/forged_3gb.bin";
        std::ofstream ofs(forgedPath, std::ios::binary);
        const std::uint32_t magicV2 = 0x32565456u;
        const std::uint32_t ver = 1u;
        const std::uint32_t crc = 0u;
        const std::uint32_t hugeSize = 0xC0000000u; // 3 GB
        ofs.write(reinterpret_cast<const char*>(&magicV2), 4);
        ofs.write(reinterpret_cast<const char*>(&ver), 4);
        ofs.write(reinterpret_cast<const char*>(&crc), 4);
        ofs.write(reinterpret_cast<const char*>(&hugeSize), 4);
        ofs.close();

        std::uint32_t outVer = 0;
        std::vector<std::uint8_t> outPayload;
        const Result r = SaveSystem::LoadBinary(forgedPath, outVer, outPayload);
        CHECK(!r.ok);
        CHECK(outPayload.empty());
    }

    // 2. V2 CRC32 正常读写 + 1-bit 篡改拒绝 + 截断拒绝
    {
        const std::string v2Path = dir + "/slot_v2.bin";
        const std::vector<std::uint8_t> data = {10, 20, 30, 40, 50, 60, 70, 80};
        REQUIRE(SaveSystem::SaveBinary(v2Path, 2u, data).ok);

        std::uint32_t outVer = 0;
        std::vector<std::uint8_t> loaded;
        REQUIRE(SaveSystem::LoadBinary(v2Path, outVer, loaded).ok);
        CHECK(outVer == 2u);
        CHECK(loaded == data);

        // 翻转负载最后 1 bit
        {
            std::fstream fsMod(v2Path, std::ios::in | std::ios::out | std::ios::binary);
            fsMod.seekg(20, std::ios::beg);
            char b = 0;
            fsMod.read(&b, 1);
            b ^= 0x01;
            fsMod.seekp(20, std::ios::beg);
            fsMod.write(&b, 1);
        }
        CHECK(!SaveSystem::LoadBinary(v2Path, outVer, loaded).ok);
    }

    // 3. 向后兼容 V1 ('VTSV' + FNV-1a) 与 1->2 JSON Schema 迁移
    {
        const std::string v1JsonPath = dir + "/legacy_v1.json";
        const nlohmann::json j1 = {{"playerName", "Explorer"}, {"gold", 42}};
        const std::string text = j1.dump();
        const std::uint32_t fnv = SaveSystem::ComputeChecksum(
            reinterpret_cast<const std::uint8_t*>(text.data()), text.size()
        );
        const std::uint32_t magicV1 = 0x56545356u;
        const std::uint32_t ver1 = 1u;
        const std::uint32_t sz = static_cast<std::uint32_t>(text.size());
        std::ofstream ofs(v1JsonPath, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(&magicV1), 4);
        ofs.write(reinterpret_cast<const char*>(&ver1), 4);
        ofs.write(reinterpret_cast<const char*>(&fnv), 4);
        ofs.write(reinterpret_cast<const char*>(&sz), 4);
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.close();

        nlohmann::json migrated;
        std::uint32_t srcVer = 0;
        REQUIRE(SaveSystem::LoadJsonMigrated(v1JsonPath, "vipterra.save", 2u, migrated, &srcVer).ok);
        CHECK(srcVer == 1u);
        CHECK(migrated.value("schemaVersion", 0u) == 2u);
        CHECK(migrated.value("gold", 0) == 42);
        CHECK(migrated.contains("metadata"));
    }

    fs::remove_all(dir, ec);
}

TEST_CASE("VOX-COLLISION: 非碰撞重网格化(火把/水/光照)不得清除区块 Jolt CompoundShape 碰撞体") {
    using namespace vipterra;

    VoxelWorld voxels;
    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));
    voxels.BuildDefaultAtlas(assets, nullptr);

    // 1. 构造实心石质平台（y=10）并同步至物理世界（走 CompoundShape 路径）
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            voxels.SetBlock(x, 10, z, 1); // Stone
        }
    }
    voxels.RecomputeAllLighting();
    voxels.SyncToWorld(world, assets, nullptr, &physics);

    Entity player = world.CreateEntity("Player");
    world.GetComponent<TransformComponent>(player)->position = Vec3(8.0f, 11.2f, 8.0f);
    auto& cc = world.AddComponent<CharacterControllerComponent>(player);
    cc.radius = 0.32f;
    cc.standingHeight = 1.75f;
    physics.SyncBodies(world);
    REQUIRE(physics.TeleportCharacter(world, player, Vec3(8.0f, 11.2f, 8.0f)));

    for (int i = 0; i < 30; ++i) {
        physics.Step(world, 1.0f / 60.0f);
    }
    const float yBefore = world.GetComponent<TransformComponent>(player)->position.y;
    CHECK(yBefore >= 10.95f);
    CHECK(yBefore <= 11.5f);
    CHECK(cc.isGrounded);

    // 2. 在平台表面放置非碰撞方块（或触发仅 meshDirty=true、collisionDirty=false 的重网格化）
    //    此前 SyncToWorld 因 CompoundShape 未注册 collisionKey 资产而误判 hasCollision=false，导致清除区块碰撞体
    voxels.SetBlock(4, 11, 4, 8); // Water（非实心流体，不产生实心碰撞）
    voxels.SyncToWorld(world, assets, nullptr, &physics);
    physics.SyncBodies(world);

    for (int i = 0; i < 60; ++i) {
        physics.Step(world, 1.0f / 60.0f);
    }

    const RaycastHit floorHit = physics.Raycast(Vec3(2.0f, 14.0f, 2.0f), Vec3(0.0f, -1.0f, 0.0f), 10.0f);
    CHECK(floorHit.hit);
    CHECK(floorHit.point.y == doctest::Approx(11.0f).epsilon(0.05f));

    const float yAfter = world.GetComponent<TransformComponent>(player)->position.y;
    CHECK(yAfter >= 10.95f);
    CHECK(cc.isGrounded);

    physics.Shutdown();
}

TEST_CASE("VOX-FLUID-STREAM: 水/岩浆多步流动与断源排空 + 无限流式卸块持久化恢复") {
    using namespace vipterra;

    AssetManager assets;
    VoxelWorld voxels;
    voxels.BuildDefaultAtlas(assets, nullptr); // 仅注册标准方块定义
    // 在实体平台 (y=4) 上方放置水源 (8,5,8) 与岩浆源 (20,5,8)
    for (int z = 0; z < 32; ++z) {
        for (int x = 0; x < 32; ++x) {
            voxels.SetBlock(x, 4, z, 1); // Stone
        }
    }
    voxels.SetBlockState(8, 5, 8, 8, 0);   // Water source
    voxels.SetBlockState(20, 5, 8, 13, 0); // Lava source
    voxels.ScheduleBlockTick(IVec3(8, 5, 8), 1, 0, "fluid");
    voxels.ScheduleBlockTick(IVec3(20, 5, 8), 1, 0, "fluid");

    for (int t = 0; t < 16; ++t) {
        voxels.StepSimulationTick(0);
    }
    // 水与岩浆均应向四周扩散
    CHECK(voxels.GetBlock(9, 5, 8) == 8);
    CHECK(voxels.GetBlock(10, 5, 8) == 8);
    CHECK(voxels.GetBlock(21, 5, 8) == 13);

    // 抽走水源并唤醒邻格，应逐步排空回退为空气
    voxels.SetBlock(8, 5, 8, 0);
    voxels.ScheduleBlockTick(IVec3(9, 5, 8), 1, 0, "fluid");
    for (int t = 0; t < 20; ++t) {
        voxels.StepSimulationTick(0);
    }
    CHECK(voxels.GetBlock(9, 5, 8) == 0);
    CHECK(voxels.GetBlock(10, 5, 8) == 0);

    // 1. 平地超远扩散校验（单源头水 16 格、主世界岩浆 8 格）
    voxels.GetOrCreateChunk(1, 0);
    for (int x = 0; x <= 20; ++x) {
        voxels.SetBlock(x, 30, 0, 3);
        voxels.SetBlock(x, 30, 6, 3);
    }
    voxels.SetBlockState(0, 31, 0, 8, 0);  // 平地水源
    voxels.SetBlockState(0, 31, 6, 13, 0); // 平地岩浆源
    voxels.ScheduleBlockTick(IVec3(0, 31, 0), 1, 0, "fluid");
    voxels.ScheduleBlockTick(IVec3(0, 31, 6), 1, 0, "fluid");

    // 2. 下坡无限流动校验：12 级下降台阶上水与岩浆均应顺着斜坡一直流到底部 (x=11, y=10)
    for (int x = 0; x <= 11; ++x) {
        voxels.SetBlock(x, 20 - x, 2, 3);
        voxels.SetBlock(x, 20 - x, 8, 3);
    }
    voxels.SetBlockState(0, 21, 2, 8, 0);  // 台阶水源
    voxels.SetBlockState(0, 21, 8, 13, 0); // 台阶岩浆源
    voxels.ScheduleBlockTick(IVec3(0, 21, 2), 1, 0, "fluid");
    voxels.ScheduleBlockTick(IVec3(0, 21, 8), 1, 0, "fluid");

    // 3. 半空瀑布柱不横向炸开校验：y=15 水源在空中垂直下落到 y=4 地面，空中 y=10 不应向邻格横向扩散
    for (int x = 2; x <= 6; ++x) {
        for (int z = 10; z <= 14; ++z) {
            voxels.SetBlock(x, 4, z, 3);
        }
    }
    voxels.SetBlockState(4, 15, 12, 8, 0);
    voxels.ScheduleBlockTick(IVec3(4, 15, 12), 1, 0, "fluid");

    for (int t = 0; t < 120; ++t) {
        voxels.StepSimulationTick(0);
    }
    CHECK(voxels.GetBlock(16, 31, 0) == 8);
    CHECK(voxels.GetBlock(17, 31, 0) == 0);
    CHECK(voxels.GetBlock(8, 31, 6) == 13);
    CHECK(voxels.GetBlock(9, 31, 6) == 0);
    CHECK(voxels.GetBlock(11, 10, 2) == 8);
    CHECK(voxels.GetBlock(11, 10, 8) == 13);
    CHECK(voxels.GetBlock(4, 10, 12) == 8);
    CHECK(voxels.GetBlock(5, 10, 12) == 0);
    CHECK(voxels.GetBlock(3, 10, 12) == 0);
    CHECK(voxels.GetBlock(4, 5, 12) == 8);

    // 4. 无缝海洋贪心合面校验：相邻 16×16 深海区块的整个水面应合并为 1 个 Quad (6 个索引)，无内墙/外墙接缝
    VoxelWorld oceanVoxels;
    oceanVoxels.BuildDefaultAtlas(assets, nullptr);
    oceanVoxels.GetOrCreateChunk(0, 0);
    oceanVoxels.GetOrCreateChunk(1, 0);
    for (int x = 0; x < 32; ++x) {
        for (int z = 0; z < 16; ++z) {
            for (int y = 0; y <= 20; ++y) oceanVoxels.SetBlock(x, y, z, 3);
            for (int y = 21; y <= 36; ++y) oceanVoxels.SetBlockState(x, y, z, 8, 0);
        }
    }
    oceanVoxels.RecomputeAllLighting();
    MeshData oceanOp, oceanLiq;
    oceanVoxels.RebuildChunkMeshes(0, 0, oceanOp, oceanLiq);
    CHECK(oceanLiq.indices.size() == 6u);

    // 无限世界卸载与恢复测试
    const std::string persistDir = "test_output/vox_fluid_stream";
    std::error_code ec;
    std::filesystem::remove_all(persistDir, ec);
    voxels.SetPersistenceDirectory(persistDir);
    voxels.SetBlock(2, 10, 2, 15); // 用户修改 chunk (0,0)
    CHECK(voxels.HasChunk(0, 0));
    const int unloaded = voxels.UnloadDistantChunks(Vec3(200.0f, 20.0f, 200.0f), 2, nullptr);
    CHECK(unloaded >= 1);
    CHECK(!voxels.HasChunk(0, 0));
    CHECK(voxels.TryRestoreChunk(0, 0));
    CHECK(voxels.HasChunk(0, 0));
    CHECK(voxels.GetBlock(2, 10, 2) == 15);
    std::filesystem::remove_all(persistDir, ec);
}

TEST_CASE("VOX-ASYNC-STREAM: 后台异步流式生成与单帧限流同步无掉帧、不穿地且析构安全") {
    using namespace vipterra;

    AssetManager assets;
    World world;
    PhysicsWorld physics;
    REQUIRE(physics.Initialize(nullptr, &assets));

    VoxelWorld voxels;
    voxels.BuildDefaultAtlas(assets, nullptr);
    VoxelTerrainProfile prof;
    prof.enabled = true;
    voxels.SetTerrainProfile(prof);

    voxels.UpdateStreaming(Vec3(0.5f, 42.5f, 12.5f), 3, 6, 2026u, &world, 0, false);
    const Vec3 spawnPos(0.5f, static_cast<float>(voxels.GetTopSolidY(0, 12)) + 1.5f, 12.5f);
    voxels.SyncToWorld(world, assets, nullptr, &physics);

    // 校验多群系地形包含深海盆地与高耸山地
    int minSurfY = 255;
    int maxSurfY = 0;
    for (int z = -72; z <= 48; z += 12) {
        for (int x = -72; x <= 72; x += 12) {
            const Vec3 probe(static_cast<float>(x), 42.0f, static_cast<float>(z));
            const IVec2 ccIdx = VoxelWorld::WorldToChunk(x, z);
            if (!voxels.HasChunk(ccIdx.x, ccIdx.y)) {
                voxels.GenerateChunkTerrain(ccIdx.x, ccIdx.y, 2026u);
            }
            for (int y = 200; y >= 1; --y) {
                const BlockId bid = voxels.GetBlock(x, y, z);
                if (bid != kBlockAir && bid != prof.water && bid != prof.glacierIce) {
                    minSurfY = std::min(minSurfY, y);
                    maxSurfY = std::max(maxSurfY, y);
                    break;
                }
            }
        }
    }
    CHECK(minSurfY <= prof.seaLevel - 8);
    CHECK(maxSurfY >= prof.seaLevel + 28);

    Entity player = world.CreateEntity("Player");
    world.GetComponent<TransformComponent>(player)->position = spawnPos;
    auto& cc = world.AddComponent<CharacterControllerComponent>(player);
    cc.radius = 0.32f;
    cc.standingHeight = 1.75f;
    physics.SyncBodies(world);
    REQUIRE(physics.TeleportCharacter(world, player, spawnPos));

    std::vector<double> frameMs;
    frameMs.reserve(180);
    for (int f = 0; f < 180; ++f) {
        const Vec3 pos = world.GetComponent<TransformComponent>(player)->position;
        const auto t0 = std::chrono::steady_clock::now();
        voxels.UpdateStreamingAsync(pos, 4, 6, 2026u, &world, 1, false);
        voxels.SyncToWorld(world, assets, nullptr, &physics, 1, &pos);
        const auto t1 = std::chrono::steady_clock::now();
        frameMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());

        physics.MoveCharacter(world, player, Vec3(8.2f, 0.0f, -4.0f), false);
        physics.Step(world, 1.0f / 60.0f);

        const IVec2 pChunk = VoxelWorld::WorldToChunk(
            static_cast<int>(std::floor(pos.x)), static_cast<int>(std::floor(pos.z))
        );
        const VoxelChunk* ch = voxels.GetChunk(pChunk.x, pChunk.y);
        REQUIRE(ch != nullptr);
        CHECK(!ch->modifiedByUser);
        CHECK(pos.y >= 4.0f);
    }

    std::sort(frameMs.begin(), frameMs.end());
    const double p95 = frameMs[static_cast<std::size_t>(0.95 * static_cast<double>(frameMs.size() - 1))];
    const double maxMs = frameMs.back();
    MESSAGE("VOX-ASYNC-STREAM p95=", p95, " ms, max=", maxMs, " ms");
    // ASan/UBSan 插桩会带来约 2~4 倍运行开销，性能阈值仅在常规 Release 构建下生效；
    // 消毒器作业仍会完整执行功能与越界检查，但不对墙钟耗时做硬性门禁。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr double kP95BudgetMs = 25.0;
    constexpr double kMaxBudgetMs = 60.0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    constexpr double kP95BudgetMs = 25.0;
    constexpr double kMaxBudgetMs = 60.0;
#else
    constexpr double kP95BudgetMs = 5.0;
    constexpr double kMaxBudgetMs = 20.0;
#endif
#else
    constexpr double kP95BudgetMs = 5.0;
    constexpr double kMaxBudgetMs = 20.0;
#endif
    CHECK(p95 < kP95BudgetMs);
    CHECK(maxMs < kMaxBudgetMs);

    // 校验流体四角平滑斜面网格（流动水侧面顶点不突兀伸出至 y+1）
    voxels.SetBlockState(4, 52, 4, prof.water, 0u);
    voxels.SetBlockState(5, 52, 4, prof.water, 3u);
    MeshData testOp, testLiq;
    voxels.RebuildChunkMeshes(0, 0, testOp, testLiq);
    float maxFlowY = 0.0f;
    for (const auto& v : testLiq.vertices) {
        if (v.position.x >= 5.0f && v.position.x <= 6.0f && v.position.z >= 4.0f && v.position.z <= 5.0f &&
            v.position.y >= 52.0f && v.position.y <= 53.05f) {
            maxFlowY = std::max(maxFlowY, v.position.y);
        }
    }
    CHECK(maxFlowY <= 52.89f);

    // 校验干脆紧凑的地球/MC 跳跃重力（gravityScale=2.85, jumpSpeed=8.45 -> 跳高 1.05~1.50m，<=45 步落地）
    auto* ccTest = world.GetComponent<CharacterControllerComponent>(player);
    REQUIRE(ccTest != nullptr);
    ccTest->gravityScale = 2.85f;
    ccTest->jumpSpeed = 8.45f;
    for (int settle = 0; settle < 30; ++settle) {
        physics.MoveCharacter(world, player, Vec3(0.0f), false);
        physics.Step(world, 1.0f / 60.0f);
    }
    const float startY = world.GetComponent<TransformComponent>(player)->position.y;
    float maxJumpRise = 0.0f;
    int airSteps = 0;
    bool landed = false;
    for (int step = 0; step < 60; ++step) {
        physics.MoveCharacter(world, player, Vec3(0.0f), step == 0);
        physics.Step(world, 1.0f / 60.0f);
        const float curY = world.GetComponent<TransformComponent>(player)->position.y;
        maxJumpRise = std::max(maxJumpRise, curY - startY);
        if (step > 2 && ccTest->isGrounded) {
            airSteps = step + 1;
            landed = true;
            break;
        }
    }
    CHECK(landed);
    CHECK(maxJumpRise >= 1.05f);
    CHECK(maxJumpRise <= 1.50f);
    CHECK(airSteps <= 45);

    // 校验冰/玻璃顶棚下游泳胶囊体不穿透上方顶棚，且禁止在 1 格高矮洞内强行站立
    for (int dx = -1; dx <= 1; ++dx) {
        for (int dz = -1; dz <= 1; ++dz) {
            voxels.SetBlock(dx, 53, 12 + dz, 3); // 实心石底（顶面 y=54）
            voxels.SetBlock(dx, 54, 12 + dz, 8); // 水体（y=54..55）
            voxels.SetBlock(dx, 55, 12 + dz, 9); // 透明固体玻璃/冰顶棚（底面 y=55）
        }
    }
    voxels.SyncToWorld(world, assets, nullptr, &physics);
    REQUIRE(physics.TeleportCharacter(world, player, Vec3(0.5f, 54.05f, 12.5f)));
    REQUIRE(physics.SetCharacterStance(world, player, CharacterStance::Swimming));
    ccTest->movementMode = CharacterMovementMode::Swimming;
    ccTest->desiredVerticalVelocity = 3.8f;
    for (int step = 0; step < 30; ++step) {
        physics.MoveCharacter(world, player, Vec3(0.0f), false);
        physics.Step(world, 1.0f / 60.0f);
    }
    const Vec3 swimPos = world.GetComponent<TransformComponent>(player)->position;
    CHECK(swimPos.y + 0.48f < 55.0f);
    CHECK(!physics.SetCharacterStance(world, player, CharacterStance::Standing));

    physics.Shutdown();
}

TEST_CASE("VoxelWorld Regression: light carve weak emitter preservation, corner dirtying, redstone facing & negative Raycast") {
    VoxelWorld voxels;
    AssetManager assets;
    voxels.BuildDefaultAtlas(assets);
    voxels.GetOrCreateChunk(0, 0);
    voxels.GetOrCreateChunk(-1, -1);

    // 1. 强/弱相邻光源拆墙雕刻：拆除相邻不透明方块后较弱光源照度应完整保留而非清零
    // 区块内放置主发光块 (12, lvl=15) 与相邻荧光块/火把 (18, lvl=14) 隔墙相望
    voxels.SetBlock(6, 10, 8, 12);
    voxels.SetBlock(8, 10, 8, 3);
    voxels.SetBlock(10, 10, 8, 18); // 火把（blockLight=14）
    voxels.RecomputeAllLighting();
    CHECK(voxels.GetBlockLight(10, 10, 8) == 14);
    CHECK(voxels.GetBlockLight(9, 10, 8) == 13);
    // 拆除隔墙后再移除强光源，火把周围衰减光应扩散并保留自身与邻格照明
    voxels.SetBlock(8, 10, 8, 0);
    voxels.SetBlock(6, 10, 8, 0);
    CHECK(voxels.GetBlockLight(10, 10, 8) == 14);
    CHECK(voxels.GetBlockLight(9, 10, 8) == 13);

    // 2. 区块角点 (0, 10, 0) 修改应同时标脏对角邻接区块 (-1, -1) 以重建平滑 AO 网格
    voxels.GetChunk(-1, -1)->meshDirty = false;
    voxels.SetBlock(0, 10, 0, 3);
    CHECK(voxels.GetChunk(-1, -1)->meshDirty);

    // 3. 红石中继器朝向过滤与连通性：朝向 +X(3) 的中继器只向前 (+X) 传输，不向侧方泄露
    voxels.SetBlock(2, 2, 8, 22);     // 电源 (15)
    voxels.SetBlockState(3, 2, 8, 21, 0); // 线
    voxels.SetBlockState(4, 2, 8, 23, 3); // 中继器朝向 +X (meta=3)
    voxels.SetBlockState(5, 2, 8, 21, 0); // 前方输出线
    voxels.SetBlockState(4, 2, 7, 21, 0); // 侧方粉线（不应被中继器直接驱动）
    voxels.UpdateRedstoneNetwork(2, 2, 8);
    CHECK(voxels.GetRedstonePower(5, 2, 8) == 15);
    CHECK(voxels.GetRedstonePower(4, 2, 7) == 0);

    // 4. StampStructure 镜像 + 旋转及负坐标与 FlatLayer 射线拾取
    VoxelWorld src;
    src.BuildDefaultAtlas(assets);
    src.GetOrCreateChunk(0, 0);
    src.SetBlockState(1, 2, 1, 17, 0); // 楼梯朝向 0
    src.SetBlockState(2, 2, 1, 3, 0);
    const VoxelStructure st = src.CaptureStructure(IVec3(1, 2, 1), IVec3(2, 2, 1), "MirrorRot");
    voxels.StampStructure(IVec3(-6, 4, -6), st, 1, true, false, true);
    CHECK(voxels.GetBlock(-6, 4, -6) != 0);

    // 负坐标上的雪层 FlatLayer (ID 24, meta=2) 射线命中不误判
    voxels.SetBlockState(-4, 8, -4, 24, 2);
    const VoxelRaycastHit flatHit = voxels.Raycast(Vec3(-3.5f, 11.0f, -3.5f), Vec3(0.0f, -1.0f, 0.0f), 8.0f);
    CHECK(flatHit.hit);
    CHECK(flatHit.blockPos == IVec3(-4, 8, -4));
    CHECK(flatHit.blockId == 24);
}
