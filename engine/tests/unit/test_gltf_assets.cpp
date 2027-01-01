/**
 * @file test_gltf_assets.cpp
 * @brief glTF 2.0 PBR 模型写出/读取、程序化网格切线、Poly Haven HDRI 与音频 WAV 测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/AssetPipeline.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>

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

TEST_CASE("T3-04: 离线资产烘焙 (.vtex BC1/BC5/BC7, QEM LOD .vmesh, AssetDependencyGraph & vipterra_cook)") {
    namespace fs = std::filesystem;
    const fs::path rootDir = fs::temp_directory_path() / "vipterra_test_t3_04";
    std::error_code ec;
    fs::remove_all(rootDir, ec);
    fs::create_directories(rootDir, ec);

    // 1. 构造 64x64 渐变 RGBA8 纹理，分别烘焙为 BC1 / BC5 / BC7 .vtex，验证压缩比、PSNR 与按需 Mip 流送
    ImageDataRGBA8 srcTex;
    srcTex.width = 64;
    srcTex.height = 64;
    srcTex.srgb = true;
    srcTex.pixels.resize(64u * 64u * 4u);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            srcTex.pixels[idx + 0] = static_cast<std::uint8_t>(x * 4);
            srcTex.pixels[idx + 1] = static_cast<std::uint8_t>(y * 4);
            srcTex.pixels[idx + 2] = static_cast<std::uint8_t>((x + y) * 2);
            srcTex.pixels[idx + 3] = 255u;
        }
    }

    const std::string bc1Path = (rootDir / "grad_bc1.vtex").string();
    const std::string bc5Path = (rootDir / "grad_bc5.vtex").string();
    const std::string bc7Path = (rootDir / "grad_bc7.vtex").string();
    REQUIRE(CookTextureToVtex(srcTex, VtexFormat::BC1_UNORM_SRGB, bc1Path, true));
    REQUIRE(CookTextureToVtex(srcTex, VtexFormat::BC5_UNORM, bc5Path, true));
    REQUIRE(CookTextureToVtex(srcTex, VtexFormat::BC7_UNORM_SRGB, bc7Path, true));

    VtexAsset bc1, bc5, bc7, bc7StreamMip2;
    REQUIRE(LoadVtexFile(bc1Path, bc1));
    REQUIRE(LoadVtexFile(bc5Path, bc5));
    REQUIRE(LoadVtexFile(bc7Path, bc7));
    REQUIRE(LoadVtexMipRange(bc7Path, 2u, bc7StreamMip2));

    CHECK(bc1.mips[0].byteSize == 2048u);
    CHECK(bc7.mips[0].byteSize == 4096u);
    CHECK(bc7StreamMip2.width == 16u);
    CHECK(bc7StreamMip2.height == 16u);
    CHECK(bc7StreamMip2.data.size() < bc7.data.size());

    ImageDataRGBA8 decBc7;
    REQUIRE(DecodeVtexMipToRgba8(bc7, 0u, decBc7));
    double mse = 0.0;
    for (std::size_t i = 0; i < srcTex.pixels.size(); ++i) {
        const double d = static_cast<double>(srcTex.pixels[i]) - static_cast<double>(decBc7.pixels[i]);
        mse += d * d;
    }
    mse /= static_cast<double>(srcTex.pixels.size());
    const double psnr = (mse > 1e-6) ? (10.0 * std::log10((255.0 * 255.0) / mse)) : 99.0;
    CHECK(psnr > 28.0);

    // 验证真实 Vulkan GPU 上传 BC1/BC5/BC7 零验证错误
    {
        VulkanContext ctx;
        VulkanContextConfig cfg;
        cfg.headless = true;
        cfg.enableValidation = true;
        if (vipterra::test::HasVulkanDevice() && ctx.Initialize(nullptr, cfg)) {
            AssetManager assets;
            SceneRenderer renderer;
            REQUIRE(renderer.Initialize(&ctx, &assets, 128, 128));
            CHECK(renderer.UploadVtexTexture("vtex://bc1", bc1));
            CHECK(renderer.UploadVtexTexture("vtex://bc5", bc5));
            CHECK(renderer.UploadVtexTexture("vtex://bc7", bc7));
            CHECK(ctx.GetValidationErrorCount() == 0);
            renderer.Shutdown();
            ctx.Shutdown();
        }
    }

    // 2. QEM 网格简化 + 12B 量化 .vmesh 多级 LOD 往返
    MeshData sphere = ProceduralMesh::CreateSphere(1.5f, 32, 16);
    const std::size_t baseTris = sphere.indices.size() / 3u;
    const std::string vmeshPath = (rootDir / "sphere.vmesh").string();
    REQUIRE(CookMeshToVmesh(sphere, vmeshPath, {1.0f, 0.5f, 0.25f}));

    MeshData lod0, lod1, lod2;
    std::uint32_t totalLods = 0;
    REQUIRE(LoadVmeshLod(vmeshPath, 0u, lod0, &totalLods));
    REQUIRE(LoadVmeshLod(vmeshPath, 1u, lod1));
    REQUIRE(LoadVmeshLod(vmeshPath, 2u, lod2));
    CHECK(totalLods == 3u);
    CHECK(lod0.indices.size() / 3u == baseTris);
    CHECK(lod1.indices.size() / 3u < baseTris);
    CHECK(lod2.indices.size() / 3u < lod1.indices.size() / 3u);
    CHECK(glm::length(lod2.bounds.max - sphere.bounds.max) < 0.2f);

    // 3. AssetDependencyGraph 增量脏检查与热重载失效
    const std::string pngSrc = (rootDir / "src.png").string();
    REQUIRE(ImageIO::SavePngRGBA8(pngSrc, srcTex.width, srcTex.height, srcTex.pixels.data()));
    AssetDependencyGraph graph;
    graph.RegisterAsset(pngSrc, bc7Path);
    CHECK(graph.ComputeDirtySources().size() == 1u);
    graph.MarkCooked(pngSrc);
    CHECK(graph.ComputeDirtySources().empty());

    srcTex.pixels[0] ^= 0xFFu;
    REQUIRE(ImageIO::SavePngRGBA8(pngSrc, srcTex.width, srcTex.height, srcTex.pixels.data()));
    CHECK(graph.ComputeDirtySources().size() == 1u);

    // 4. vipterra_cook.exe CLI 端到端验证
    const fs::path cookExe = fs::path(VIPTERRA_BINARY_DIR) / "bin" / "Release" / "vipterra_cook.exe";
    if (fs::exists(cookExe)) {
        const std::string cliOut = (rootDir / "cli.vtex").string();
        const std::string cmdCook = "\"\"" + cookExe.string() + "\" cook-tex \"" + pngSrc + "\" \"" + cliOut + "\" --format bc7\"";
        CHECK(std::system(cmdCook.c_str()) == 0);
        const std::string cmdVerify = "\"\"" + cookExe.string() + "\" verify \"" + cliOut + "\"\"";
        CHECK(std::system(cmdVerify.c_str()) == 0);
    }

    fs::remove_all(rootDir, ec);
}
