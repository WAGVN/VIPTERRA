/**
 * @file test_voxel_noise.cpp
 * @brief 程序化噪声（Perlin/Simplex/fBm/Ridged/Cellular）与体素世界系统单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/asset/AssetManager.h"
#include "vipterra/ecs/World.h"
#include "vipterra/math/Noise.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <cmath>
#include <unordered_set>

TEST_CASE("Deterministic Noise functions produce valid repeatable values") {
    using namespace vipterra::Noise;

    const float p1 = Perlin2D(12.34f, -56.78f, 42u);
    const float p2 = Perlin2D(12.34f, -56.78f, 42u);
    const float p3 = Perlin2D(12.34f, -56.78f, 99u);
    CHECK(p1 == doctest::Approx(p2));
    CHECK(p1 >= -1.0f);
    CHECK(p1 <= 1.0f);
    CHECK(p1 != p3);

    const float s2 = Simplex2D(-3.5f, 9.25f, 123u);
    const float s3 = Simplex3D(1.5f, 2.25f, -4.75f, 123u);
    CHECK(s2 >= -1.0f);
    CHECK(s2 <= 1.0f);
    CHECK(s3 >= -1.0f);
    CHECK(s3 <= 1.0f);

    const float f2 = Fbm2D(4.2f, 8.7f, 5, 2.0f, 0.5f, 77u);
    const float f3 = Fbm3D(4.2f, 1.1f, 8.7f, 4, 2.0f, 0.5f, 77u);
    const float r3 = Ridged3D(4.2f, 1.1f, 8.7f, 4, 2.0f, 0.5f, 77u);
    CHECK(f2 >= -1.0f);
    CHECK(f2 <= 1.0f);
    CHECK(f3 >= -1.0f);
    CHECK(f3 <= 1.0f);
    CHECK(r3 >= 0.0f);
    CHECK(r3 <= 1.0f);

    float d2 = 0.0f;
    const float d1 = Cellular2D(2.3f, 7.1f, 555u, &d2);
    CHECK(d1 >= 0.0f);
    CHECK(d2 >= d1);
}

TEST_CASE("VoxelWorld BFS dual-channel lighting, AO culling, DDA raycast, and RLE") {
    using namespace vipterra;

    VoxelWorld voxels;
    AssetManager assets;
    World world;
    voxels.BuildDefaultAtlas(assets);

    // 创建一个无天光阻挡的测试区块 (0,0)，铺设不透光石顶板以隔离日光测试火把热光
    voxels.GetOrCreateChunk(0, 0);
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            voxels.SetBlock(x, 10, z, 3); // 地面
            voxels.SetBlock(x, 20, z, 3); // 封闭石屋顶（完全隔绝天光）
        }
    }
    voxels.RecomputeAllLighting();

    // 封闭石屋顶下应为 0 日光与 0 方块光
    CHECK(voxels.GetSunLight(8, 12, 8) == 0);
    CHECK(voxels.GetBlockLight(8, 12, 8) == 0);
    CHECK(voxels.GetSunLight(8, 25, 8) == 15);

    // 放置 12 号荧光石（lightEmission = 15）验证 6 邻域衰减传播
    CHECK(voxels.SetBlock(8, 12, 8, 12));
    CHECK(voxels.GetBlockLight(8, 12, 8) == 15);
    CHECK(voxels.GetBlockLight(9, 12, 8) == 14);
    CHECK(voxels.GetBlockLight(10, 12, 8) == 13);
    CHECK(voxels.GetBlockLight(8, 15, 8) == 12);

    // 敲掉火把后，内部区域应通过 BFS 熄灭清零
    CHECK(voxels.SetBlock(8, 12, 8, kBlockAir));
    CHECK(voxels.GetBlockLight(8, 12, 8) == 0);
    CHECK(voxels.GetBlockLight(10, 12, 8) == 0);

    // 在石屋顶凿开天窗，天光应垂直灌入下层
    CHECK(voxels.SetBlock(8, 20, 8, kBlockAir));
    CHECK(voxels.GetSunLight(8, 12, 8) == 15);
    CHECK(voxels.GetSunLight(9, 12, 8) == 14);

    // 单独验证 2x2x2 实心立方体隐藏面剔除与 4 采样平滑 AO
    VoxelWorld cullingWorld;
    cullingWorld.GetOrCreateChunk(0, 0);
    for (int y = 4; y <= 5; ++y) {
        for (int z = 4; z <= 5; ++z) {
            for (int x = 4; x <= 5; ++x) {
                cullingWorld.SetBlock(x, y, z, 3);
            }
        }
    }
    // 额外在角落上方放置一个遮挡块以形成凹角 AO 暗化
    cullingWorld.SetBlock(4, 6, 4, 3);
    cullingWorld.RecomputeAllLighting();

    MeshData opaque, liquid;
    cullingWorld.RebuildChunkMeshes(0, 0, opaque, liquid);
    // 2x2x2 (外露 24 面) + 1 个顶部方块 (5 个外露面，底面与下方合并遮挡再减 1 个顶面) = 28 个外露面 = 56 个三角形
    CHECK(opaque.indices.size() == 28u * 6u);
    CHECK(liquid.indices.empty());

    // 检查是否存在被凹角 AO 压暗的顶点颜色
    bool foundDarkenedAo = false;
    for (const auto& v : opaque.vertices) {
        if (v.color.r < 0.9f) {
            foundDarkenedAo = true;
            break;
        }
    }
    CHECK(foundDarkenedAo);

    // DDA 射线检测应准确命中 (4, 5, 4) 的 +Y 顶面相邻或 -X 侧面
    const VoxelRaycastHit hit = cullingWorld.Raycast(Vec3(0.5f, 4.5f, 4.5f), Vec3(1.0f, 0.0f, 0.0f), 20.0f);
    REQUIRE(hit.hit);
    CHECK(hit.blockPos == IVec3(4, 4, 4));
    CHECK(hit.faceNormal == IVec3(-1, 0, 0));
    CHECK(hit.placePos == IVec3(3, 4, 4));
    CHECK(hit.blockId == 3);

    // 区块流式地形生成 + SyncToWorld + RLE 往返
    VoxelWorld streamWorld;
    streamWorld.BuildDefaultAtlas(assets);
    streamWorld.UpdateStreaming(Vec3(8.0f, 40.0f, 8.0f), 1, 3, 2026u, &world);
    CHECK(streamWorld.GetChunkCount() == 9);
    streamWorld.SyncToWorld(world, assets);

    const std::vector<std::uint8_t> rle = streamWorld.SerializeChunkRle(0, 0);
    REQUIRE(rle.size() > 16);
    CHECK(rle.size() < 4096); // 游程压缩率远小于未压缩 64KB

    VoxelWorld restored;
    int rx = 999, rz = 999;
    REQUIRE(restored.DeserializeChunkRle(rle.data(), rle.size(), &rx, &rz));
    CHECK(rx == 0);
    CHECK(rz == 0);
    const VoxelChunk* origCh = streamWorld.GetChunk(0, 0);
    const VoxelChunk* restCh = restored.GetChunk(0, 0);
    REQUIRE(origCh != nullptr);
    REQUIRE(restCh != nullptr);
    CHECK(origCh->blocks == restCh->blocks);
}
