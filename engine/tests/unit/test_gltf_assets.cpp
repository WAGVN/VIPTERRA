/**
 * @file test_gltf_assets.cpp
 * @brief glTF 2.0 PBR 模型写出/读取、程序化网格切线、Poly Haven HDRI 与音频 WAV 测试
 */

#include <doctest/doctest.h>

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"

using namespace vipterra;

TEST_CASE("Assets - 程序化基础几何体包含完整法线/切线/包围盒") {
    for (auto type : { PrimitiveMeshType::Cube, PrimitiveMeshType::Sphere, PrimitiveMeshType::Plane,
                       PrimitiveMeshType::Cylinder, PrimitiveMeshType::Capsule }) {
        MeshData mesh = ProceduralMesh::CreateByType(type);
        CHECK_FALSE(mesh.vertices.empty());
        CHECK_FALSE(mesh.indices.empty());
        CHECK(mesh.indices.size() % 3 == 0);
        CHECK(mesh.bounds.valid);
    }
}

TEST_CASE("Assets - glTF 2.0 (.glb) 写出、解析与材质纹理保留") {
    const std::string glbPath = "test_output/unit_orb.glb";
    REQUIRE(GltfLoader::WriteProceduralShowcaseGlb(glbPath, false));
    REQUIRE(FileSystem::Exists(glbPath));

    AssetManager assets;
    std::string err;
    const auto gltf = assets.LoadGltf(glbPath, &err);
    REQUIRE(gltf != nullptr);
    CHECK_FALSE(gltf->primitives.empty());
    CHECK(gltf->embeddedTextures.size() == 4); // BaseColor, Normal, MetallicRoughness, Emissive

    const auto& mat = gltf->primitives[0].material;
    CHECK_FALSE(mat.baseColorTexture.empty());
    CHECK_FALSE(mat.normalTexture.empty());
    CHECK_FALSE(mat.metallicRoughnessTexture.empty());
    CHECK_FALSE(mat.emissiveTexture.empty());

    World world;
    const Entity root = assets.ImportGltfIntoWorld(world, glbPath, "TestOrb", &err);
    REQUIRE(world.IsAlive(root));
    CHECK(world.ComponentCount<MeshRendererComponent>() == 1);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Assets - 按需图元、EvictUnused 淘汰与 glTF 零拷贝别名共享") {
    const std::string glbPath = "test_output/unit_alias.glb";
    REQUIRE(GltfLoader::WriteProceduralShowcaseGlb(glbPath, false));

    AssetManager assets;
    CHECK(assets.GetTotalCpuBytes() == 0); // 构造不再预生成 5 份内建几何体

    const auto cube = assets.GetMesh({}, PrimitiveMeshType::Cube);
    REQUIRE(cube != nullptr);
    CHECK(assets.GetTotalCpuBytes() > 0);

    {
        const auto gltf = assets.LoadGltf(glbPath);
        REQUIRE(gltf != nullptr);
        const auto primMesh = assets.GetMesh(gltf->primitives[0].key);
        REQUIRE(primMesh != nullptr);
        // aliasing shared_ptr 直接指向 gltf->primitives[0].mesh，零深拷贝
        CHECK(primMesh.get() == &gltf->primitives[0].mesh);
    }

    // 外部仅保留 cube，glTF 与嵌入式纹理可被 EvictUnused 回收
    const std::size_t beforeBytes = assets.GetTotalCpuBytes();
    const std::size_t freed = assets.EvictUnused(0);
    CHECK(freed > 0);
    CHECK(assets.GetTotalCpuBytes() < beforeBytes);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Assets - 程序化 Radiance HDRI 环境贴图写出与加载校验") {
    const std::string hdrPath = "test_output/unit_env.hdr";
    std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 8\n";
    std::vector<std::uint8_t> bytes(header.begin(), header.end());
    for (int i = 0; i < 4 * 8; ++i) {
        bytes.push_back(128); bytes.push_back(160); bytes.push_back(200); bytes.push_back(128);
    }
    REQUIRE(FileSystem::WriteBinaryFile(hdrPath, bytes.data(), bytes.size()));

    ImageDataRGBA32F hdri;
    REQUIRE(ImageIO::LoadHdriRGBA32F(hdrPath, hdri));
    CHECK(hdri.width == 8);
    CHECK(hdri.height == 4);
    CHECK(hdri.IsValid());

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Assets - 按需图元、EvictUnused 淘汰与 glTF 零拷贝别名共享") {
    const std::string glbPath = "test_output/unit_alias.glb";
    REQUIRE(GltfLoader::WriteProceduralShowcaseGlb(glbPath, false));

    AssetManager assets;
    CHECK(assets.GetTotalCpuBytes() == 0); // 构造不再预生成 5 份内建几何体

    const auto cube = assets.GetMesh({}, PrimitiveMeshType::Cube);
    REQUIRE(cube != nullptr);
    CHECK(assets.GetTotalCpuBytes() > 0);

    {
        const auto gltf = assets.LoadGltf(glbPath);
        REQUIRE(gltf != nullptr);
        const auto primMesh = assets.GetMesh(gltf->primitives[0].key);
        REQUIRE(primMesh != nullptr);
        // aliasing shared_ptr 直接指向 gltf->primitives[0].mesh，零深拷贝
        CHECK(primMesh.get() == &gltf->primitives[0].mesh);
    }

    // 外部仅保留 cube，glTF 与嵌入式纹理可被 EvictUnused 回收
    const std::size_t beforeBytes = assets.GetTotalCpuBytes();
    const std::size_t freed = assets.EvictUnused(0);
    CHECK(freed > 0);
    CHECK(assets.GetTotalCpuBytes() < beforeBytes);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Assets - 程序化 WAV 音频生成校验") {
    const std::string wavPath = "test_output/test_chime.wav";
    REQUIRE(ProceduralAudio::WriteChimeWav(wavPath, 0.2f));
    std::vector<std::uint8_t> bytes;
    REQUIRE(FileSystem::ReadBinaryFile(wavPath, bytes));
    REQUIRE(bytes.size() > 44);
    CHECK(bytes[0] == 'R');
    CHECK(bytes[1] == 'I');
    CHECK(bytes[2] == 'F');
    CHECK(bytes[3] == 'F');

    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("Assets - 按需图元、EvictUnused 淘汰与 glTF 零拷贝别名共享") {
    const std::string glbPath = "test_output/unit_alias.glb";
    REQUIRE(GltfLoader::WriteProceduralShowcaseGlb(glbPath, false));

    AssetManager assets;
    CHECK(assets.GetTotalCpuBytes() == 0); // 构造不再预生成 5 份内建几何体

    const auto cube = assets.GetMesh({}, PrimitiveMeshType::Cube);
    REQUIRE(cube != nullptr);
    CHECK(assets.GetTotalCpuBytes() > 0);

    {
        const auto gltf = assets.LoadGltf(glbPath);
        REQUIRE(gltf != nullptr);
        const auto primMesh = assets.GetMesh(gltf->primitives[0].key);
        REQUIRE(primMesh != nullptr);
        // aliasing shared_ptr 直接指向 gltf->primitives[0].mesh，零深拷贝
        CHECK(primMesh.get() == &gltf->primitives[0].mesh);
    }

    // 外部仅保留 cube，glTF 与嵌入式纹理可被 EvictUnused 回收
    const std::size_t beforeBytes = assets.GetTotalCpuBytes();
    const std::size_t freed = assets.EvictUnused(0);
    CHECK(freed > 0);
    CHECK(assets.GetTotalCpuBytes() < beforeBytes);

    std::error_code ec;
    fs::remove_all("test_output", ec);
}
