/**
 * @file test_rendering_genshin_openworld.cpp
 * @brief 原神级开放世界渲染升级单元测试（4 级 CSM + 正午光防 NaN + Toon 着色与描边 + 程序化天空 + GPU 实例化 + 水体 + 刀光拖尾 + 环形 UI）
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/ui/UiCanvas.h"

#include <cmath>

using namespace vipterra;

namespace {

double ComputeMeanLuma(const ImageDataRGBA8& img) {
    double sum = 0.0;
    const std::size_t count = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < count; ++i) {
        sum += 0.2126 * img.pixels[i * 4 + 0] + 0.7152 * img.pixels[i * 4 + 1] + 0.0722 * img.pixels[i * 4 + 2];
    }
    return sum / static_cast<double>(count);
}

double ComputeMeanAbsDiff(const ImageDataRGBA8& a, const ImageDataRGBA8& b) {
    double diff = 0.0;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) {
        diff += std::abs(static_cast<int>(a.pixels[i]) - static_cast<int>(b.pixels[i]));
    }
    return diff / static_cast<double>(a.pixels.size());
}

} // namespace

TEST_CASE("Renderer - 4 级 CSM、正午光防 NaN、二次元 Toon/描边、程序化天空、GPU 实例化、水体、刀光拖尾与环形 HUD") {
    VulkanContext vk;
    VulkanContextConfig vkc;
    vkc.headless = true;
    vkc.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(vk.Initialize(nullptr, vkc));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&vk, &assets, 480, 270));

    World world;
    Entity cam = world.CreateEntity("MainCam");
    auto* camTf = world.GetComponent<TransformComponent>(cam);
    camTf->position = Vec3(200.0f, 3.0f, 208.0f); // 远距世界坐标验证 CSM 随相机跟随投影
    camTf->rotation = glm::quatLookAt(glm::normalize(Vec3(0.0f, -0.2f, -1.0f)), Vec3(0, 1, 0));
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    // 垂直正午太阳光 (0, -1, 0) 验证 lookAtRH 无 NaN
    Entity sun = world.CreateEntity("NoonSun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-90.0f, 0.0f, 0.0f));
    auto& sunL = world.AddComponent<LightComponent>(sun);
    sunL.type = LightType::Directional;
    sunL.intensity = 3.5f;
    sunL.castShadows = true;

    // 地面
    Entity ground = world.CreateEntity("Ground");
    world.GetComponent<TransformComponent>(ground)->position = Vec3(200.0f, 0.0f, 200.0f);
    world.GetComponent<TransformComponent>(ground)->scale = Vec3(4.0f, 1.0f, 4.0f);
    auto& gMr = world.AddComponent<MeshRendererComponent>(ground);
    gMr.primitive = PrimitiveMeshType::Plane;
    gMr.material.baseColorFactor = Vec4(0.35f, 0.65f, 0.30f, 1.0f);

    // 水面
    Entity lake = world.CreateEntity("WaterPlane");
    world.GetComponent<TransformComponent>(lake)->position = Vec3(203.0f, 0.15f, 198.0f);
    auto& wMr = world.AddComponent<MeshRendererComponent>(lake);
    wMr.primitive = PrimitiveMeshType::Plane;
    wMr.material.shadingModel = ShadingModel::Water;
    wMr.material.baseColorFactor = Vec4(0.12f, 0.45f, 0.68f, 0.85f);
    wMr.material.alphaMode = AlphaMode::Blend;

    // 二次元 Toon 角色球体 + 背面挤出描边
    Entity animeHero = world.CreateEntity("AnimeHero");
    world.GetComponent<TransformComponent>(animeHero)->position = Vec3(199.0f, 1.2f, 201.0f);
    auto& hMr = world.AddComponent<MeshRendererComponent>(animeHero);
    hMr.primitive = PrimitiveMeshType::Sphere;
    hMr.material.shadingModel = ShadingModel::Toon;
    hMr.material.baseColorFactor = Vec4(0.95f, 0.72f, 0.64f, 1.0f);
    hMr.material.rimIntensity = 0.65f;
    hMr.material.outlineWidth = 0.04f;

    // GPU 硬件实例化：单次 DrawCall 绘制 1000 个摆动草叶方块
    Entity grassField = world.CreateEntity("InstancedGrass");
    auto& im = world.AddComponent<InstancedMeshComponent>(grassField);
    im.primitive = PrimitiveMeshType::Cube;
    im.material.shadingModel = ShadingModel::Toon;
    im.material.windStrength = 0.12f;
    im.transforms.reserve(1000);
    im.colors.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        const float gx = 190.0f + static_cast<float>(i % 40) * 0.5f;
        const float gz = 190.0f + static_cast<float>(i / 40) * 0.5f;
        Mat4 m = glm::translate(Mat4(1.0f), Vec3(gx, 0.25f, gz)) * glm::scale(Mat4(1.0f), Vec3(0.08f, 0.5f, 0.08f));
        im.transforms.push_back(m);
        im.colors.emplace_back(0.25f, 0.78f, 0.28f, 1.0f);
    }

    // 武器刀光拖尾 Ribbon
    ParticleSystem particles;
    Entity bladeTip = world.CreateEntity("BladeTip");
    auto& tr = world.AddComponent<TrailRendererComponent>(bladeTip);
    tr.width = 0.35f;
    tr.lifetime = 0.4f;
    world.GetComponent<TransformComponent>(bladeTip)->position = Vec3(198.0f, 1.0f, 201.0f);
    TransformSystem::UpdateAll(world);
    particles.Update(world, 0.05f);
    world.GetComponent<TransformComponent>(bladeTip)->position = Vec3(199.5f, 1.5f, 200.5f);
    TransformSystem::UpdateAll(world);
    particles.Update(world, 0.05f);
    world.GetComponent<TransformComponent>(bladeTip)->position = Vec3(200.5f, 1.2f, 200.0f);
    TransformSystem::UpdateAll(world);
    particles.Update(world, 0.05f);
    CHECK(particles.GetActiveTrailNodeCount() >= 2);

    // 环形体力条 + 3D 世界坐标转屏幕投影
    UiCanvas ui;
    ui.BeginFrame(480.0f, 270.0f);
    ui.DrawRadialFill(Vec2(320.0f, 135.0f), 16.0f, 24.0f, 0.75f, -1.57f, Vec4(0.95f, 0.85f, 0.2f, 0.95f));
    ui.DrawCircleOutline(Vec2(320.0f, 135.0f), 25.0f, 2.0f, Vec4(1.0f, 1.0f, 1.0f, 0.9f));

    camTf = world.GetComponent<TransformComponent>(cam);
    REQUIRE(camTf != nullptr);
    const Mat4 view = glm::inverse(camTf->GetLocalMatrix());
    const Mat4 proj = SceneRenderer::BuildVulkanPerspective(60.0f, 480.0f / 270.0f, 0.1f, 500.0f);
    Vec2 heroScreen(0.0f);
    CHECK(UiCanvas::WorldToScreen(Vec3(199.0f, 1.2f, 201.0f), proj * view, 480.0f, 270.0f, heroScreen));
    CHECK(heroScreen.x > 0.0f);
    CHECK(heroScreen.x < 480.0f);

    // 1. 启用程序化大气白天天空渲染
    renderer.GetSettings().skyMode = SkyMode::ProceduralAtmosphere;
    renderer.GetSettings().sunDirection = Vec3(0.0f, 1.0f, 0.0f);
    renderer.SetElapsedTime(1.5);
    renderer.RenderScene(world, nullptr, nullptr, &particles, &ui);
    ImageDataRGBA8 dayImg;
    REQUIRE(renderer.ReadbackOutputRGBA8(dayImg));
    CHECK(ComputeMeanLuma(dayImg) > 15.0);

    // 2. 切换至夜晚天空 + 关闭描边对比，验证两者产生明显像素差异
    renderer.GetSettings().sunDirection = Vec3(0.0f, -0.6f, 0.8f);
    renderer.GetSettings().skyZenithColor = Vec3(0.02f, 0.03f, 0.09f);
    renderer.GetSettings().skyHorizonColor = Vec3(0.05f, 0.07f, 0.15f);
    hMr.material.outlineWidth = 0.0f;
    renderer.RenderScene(world, nullptr, nullptr, &particles, &ui);
    ImageDataRGBA8 nightImg;
    REQUIRE(renderer.ReadbackOutputRGBA8(nightImg));
    CHECK(ComputeMeanAbsDiff(dayImg, nightImg) > 5.0);

    CHECK(vk.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    vk.Shutdown();
}
