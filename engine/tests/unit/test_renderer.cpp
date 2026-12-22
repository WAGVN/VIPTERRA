/**
 * @file test_renderer.cpp
 * @brief 3D PBR 渲染管线单元测试（IBL 烘焙、软阴影、SSAO、HDR 色调映射对比与视觉截帧）
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"

#include <cmath>
#include <numeric>

using namespace vipterra;

namespace {
double ComputeMeanLuma(const ImageDataRGBA8& img) {
    if (!img.IsValid()) return 0.0;
    double sum = 0.0;
    const std::size_t count = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < count; ++i) {
        const double r = img.pixels[i * 4 + 0];
        const double g = img.pixels[i * 4 + 1];
        const double b = img.pixels[i * 4 + 2];
        sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
    }
    return sum / static_cast<double>(count);
}

double ComputeMeanAbsDiff(const ImageDataRGBA8& a, const ImageDataRGBA8& b) {
    if (!a.IsValid() || !b.IsValid() || a.width != b.width || a.height != b.height) return 0.0;
    double diff = 0.0;
    const std::size_t n = a.pixels.size();
    for (std::size_t i = 0; i < n; ++i) {
        diff += std::abs(static_cast<int>(a.pixels[i]) - static_cast<int>(b.pixels[i]));
    }
    return diff / static_cast<double>(n);
}
} // namespace

TEST_CASE("Renderer - PBR + Poly Haven IBL + 软阴影 + SSAO + ToneMap 完整离屏验证") {
    VulkanContext ctx;
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 640, 360));

    // 生成临时 glTF 测试模型确保独立运行
    const std::string orbGlb = "test_output/render_test_orb.glb";
    REQUIRE(GltfLoader::WriteProceduralShowcaseGlb(orbGlb, false));

    World world;
    Entity env = world.CreateEntity("Env");
    auto& envComp = world.AddComponent<EnvironmentComponent>(env);
    envComp.hdriPath.clear();
    envComp.intensity = 0.9f;
    envComp.skyboxExposure = 0.55f;

    Entity cam = world.CreateEntity("MainCamera");
    auto* camTf = world.GetComponent<TransformComponent>(cam);
    camTf->position = Vec3(0.0f, 2.2f, 5.8f);
    camTf->rotation = glm::quatLookAt(glm::normalize(Vec3(0.0f, 0.7f, 0.0f) - camTf->position), Vec3(0, 1, 0));
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity sun = world.CreateEntity("SunLight");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-48.0f, 35.0f, 0.0f));
    auto& sunL = world.AddComponent<LightComponent>(sun);
    sunL.type = LightType::Directional;
    sunL.color = Vec3(1.0f, 0.96f, 0.88f);
    sunL.intensity = 5.5f;
    sunL.castShadows = true;

    Entity floor = world.CreateEntity("Floor");
    world.GetComponent<TransformComponent>(floor)->position = Vec3(0.0f, 0.0f, 0.0f);
    auto& floorMr = world.AddComponent<MeshRendererComponent>(floor);
    floorMr.primitive = PrimitiveMeshType::Plane;
    floorMr.castShadows = false;
    floorMr.receiveShadows = true;
    floorMr.material.baseColorFactor = Vec4(0.45f, 0.46f, 0.50f, 1.0f);
    floorMr.material.roughnessFactor = 0.75f;

    Entity orb = assets.ImportGltfIntoWorld(world, orbGlb, "HeroOrb");
    world.GetComponent<TransformComponent>(orb)->position = Vec3(0.0f, 0.85f, 0.0f);

    // 侧方金属/粗糙对比球
    Entity goldBall = world.CreateEntity("GoldSphere");
    world.GetComponent<TransformComponent>(goldBall)->position = Vec3(-1.9f, 0.55f, -0.3f);
    auto& goldMr = world.AddComponent<MeshRendererComponent>(goldBall);
    goldMr.primitive = PrimitiveMeshType::Sphere;
    goldMr.material.baseColorFactor = Vec4(0.95f, 0.76f, 0.34f, 1.0f);
    goldMr.material.metallicFactor = 1.0f;
    goldMr.material.roughnessFactor = 0.18f;

    Entity matteBox = world.CreateEntity("MatteCube");
    world.GetComponent<TransformComponent>(matteBox)->position = Vec3(1.85f, 0.5f, -0.2f);
    auto& boxMr = world.AddComponent<MeshRendererComponent>(matteBox);
    boxMr.primitive = PrimitiveMeshType::Cube;
    boxMr.material.baseColorFactor = Vec4(0.82f, 0.25f, 0.22f, 1.0f);
    boxMr.material.metallicFactor = 0.05f;
    boxMr.material.roughnessFactor = 0.65f;

    // 1. 完整特性渲染（ACES + Shadow + SSAO + IBL）
    renderer.GetSettings().enableShadows = true;
    renderer.GetSettings().enableSSAO = true;
    renderer.GetSettings().tonemapMode = TonemapMode::ACES;
    renderer.RenderScene(world);

    ImageDataRGBA8 imgFull;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgFull));
    CHECK(ComputeMeanLuma(imgFull) > 15.0); // 确认非黑屏且光照能量充足
    CHECK(renderer.GetStats().drawCalls >= 4);
    REQUIRE(renderer.CaptureViewportToPng("test_output/pbr_full_aces.png"));

    // 2. 关闭 SSAO 对比像素差异
    renderer.GetSettings().enableSSAO = false;
    renderer.RenderScene(world);
    ImageDataRGBA8 imgNoSsao;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgNoSsao));
    CHECK(ComputeMeanAbsDiff(imgFull, imgNoSsao) > 0.25);

    // 3. 关闭软阴影对比像素差异（验证地面投影区域产生显著亮度变化）
    renderer.GetSettings().enableSSAO = true;
    renderer.GetSettings().enableShadows = false;
    renderer.RenderScene(world);
    ImageDataRGBA8 imgNoShadow;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgNoShadow));
    CHECK(ComputeMeanAbsDiff(imgFull, imgNoShadow) > 0.1);
    std::size_t shadowChangedPixels = 0;
    for (std::size_t i = 0; i + 3 < imgFull.pixels.size(); i += 4) {
        if (std::abs(static_cast<int>(imgFull.pixels[i]) - static_cast<int>(imgNoShadow.pixels[i])) >= 10) {
            ++shadowChangedPixels;
        }
    }
    CHECK(shadowChangedPixels > 200);

    // 4. 切换 Reinhard 色调映射对比
    renderer.GetSettings().enableShadows = true;
    renderer.GetSettings().tonemapMode = TonemapMode::Reinhard;
    renderer.RenderScene(world);
    ImageDataRGBA8 imgReinhard;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgReinhard));
    CHECK(ComputeMeanAbsDiff(imgFull, imgReinhard) > 0.5);

    CHECK(ctx.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    ctx.Shutdown();
}
