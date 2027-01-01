/**
 * @file test_renderer.cpp
 * @brief 3D PBR 渲染管线单元测试（IBL 烘焙、软阴影、SSAO、HDR 色调映射对比与视觉截帧）
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/ecs/TransformSystem.h"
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

double ComputeLumaStdDev(const ImageDataRGBA8& img) {
    if (!img.IsValid()) return 0.0;
    const double mean = ComputeMeanLuma(img);
    const std::size_t count = static_cast<std::size_t>(img.width) * img.height;
    double varSum = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double y = 0.2126 * img.pixels[i * 4 + 0]
                       + 0.7152 * img.pixels[i * 4 + 1]
                       + 0.0722 * img.pixels[i * 4 + 2];
        const double d = y - mean;
        varSum += d * d;
    }
    return std::sqrt(varSum / static_cast<double>(count));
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

    // 2. 关闭 SSAO 对比像素差异（验证接触阴影与缝隙产生有效 AO 遮蔽）
    renderer.GetSettings().enableSSAO = false;
    renderer.RenderScene(world);
    ImageDataRGBA8 imgNoSsao;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgNoSsao));
    CHECK(ComputeMeanAbsDiff(imgFull, imgNoSsao) > 0.03);
    std::size_t ssaoChangedPixels = 0;
    for (std::size_t i = 0; i + 3 < imgFull.pixels.size(); i += 4) {
        if (std::abs(static_cast<int>(imgFull.pixels[i]) - static_cast<int>(imgNoSsao.pixels[i])) >= 3) {
            ++ssaoChangedPixels;
        }
    }
    CHECK(ssaoChangedPixels > 500);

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

    // 5. 回归校验：模拟 Windows 交换链 BGRA8 格式下的 CopyToBackBuffer（确保屏幕图像与天空不上下倒立）
    {
        nvrhi::TextureDesc bgraDesc;
        bgraDesc.width = static_cast<std::uint32_t>(imgReinhard.width);
        bgraDesc.height = static_cast<std::uint32_t>(imgReinhard.height);
        bgraDesc.format = nvrhi::Format::BGRA8_UNORM;
        bgraDesc.isRenderTarget = true;
        bgraDesc.initialState = nvrhi::ResourceStates::RenderTarget;
        bgraDesc.keepInitialState = true;
        bgraDesc.debugName = "MockSwapChainBGRA8";
        nvrhi::TextureHandle bgraRt = ctx.GetDevice()->createTexture(bgraDesc);
        REQUIRE(bgraRt);

        renderer.CopyToBackBuffer(bgraRt);
        ctx.WaitIdle();

        ImageDataRGBA8 imgBlit;
        REQUIRE(ctx.ReadbackTextureRGBA8(bgraRt, imgBlit));
        CHECK(imgBlit.width == imgReinhard.width);
        CHECK(imgBlit.height == imgReinhard.height);
        CHECK(ComputeMeanAbsDiff(imgReinhard, imgBlit) < 2.5);
    }

    // 6. 回归校验：运行期 InvalidateMesh 不阻塞 GPU (waitForIdle)，且延迟回收多帧后保持 0 验证错误
    {
        for (int iter = 0; iter < 5; ++iter) {
            renderer.InvalidateMesh("primitive://cube");
            renderer.RenderScene(world);
        }
        for (int flush = 0; flush < 4; ++flush) {
            renderer.RenderScene(world);
        }
        CHECK(renderer.GetStats().pendingRetiredResources == 0);
        ImageDataRGBA8 imgAfterInvalidate;
        REQUIRE(renderer.ReadbackOutputRGBA8(imgAfterInvalidate));
        CHECK(ComputeMeanLuma(imgAfterInvalidate) > 15.0);
    }

    CHECK(ctx.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("SceneRenderer Wave6 SSBO Growth, AutoInstancing, ShadingModels & RenderScale") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 320, 180));

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 3.0f, 14.0f};
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees({-10.0f, 0.0f, 0.0f});
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees({-45.0f, 35.0f, 0.0f});
    auto& sl = world.AddComponent<LightComponent>(sun);
    sl.type = LightType::Directional;
    sl.intensity = 4.5f;
    sl.castShadows = true;

    // 1. 60 个蒙皮实体（每个 16 根骨骼，共 960 骨骼 > 初始 BoneSSBO 容量 256，校验动态扩容 + PushConstants 偏移）
    MeshData skinnedCube = ProceduralMesh::CreateCube(1.0f);
    for (auto& v : skinnedCube.vertices) {
        v.joints = UVec4(0u, 15u, 0u, 0u);
        v.weights = Vec4(0.5f, 0.5f, 0.0f, 0.0f);
    }
    assets.RegisterMesh("test://skinned_cube", std::move(skinnedCube));

    for (int i = 0; i < 60; ++i) {
        Entity e = world.CreateEntity("Skin_" + std::to_string(i));
        auto* tf = world.GetComponent<TransformComponent>(e);
        tf->position = {static_cast<float>((i % 10) - 5) * 1.4f, 0.5f, static_cast<float>(i / 10) * -1.4f};
        tf->scale = Vec3(0.45f);
        auto& mr = world.AddComponent<MeshRendererComponent>(e);
        mr.meshPath = "test://skinned_cube";
        mr.material.baseColorFactor = Vec4(0.8f, 0.45f, 0.3f, 1.0f);
        auto& anim = world.AddComponent<AnimatorComponent>(e);
        anim.boneMatrices.assign(16, Mat4(1.0f));
    }

    // 2. 12 个完全同材质静态不透明网格（应触发自动静态合批：mainDrawCalls 远小于 60+12）
    for (int i = 0; i < 12; ++i) {
        Entity e = world.CreateEntity("InstCube_" + std::to_string(i));
        auto* tf = world.GetComponent<TransformComponent>(e);
        tf->position = {static_cast<float>(i - 6) * 1.1f, 2.2f, 2.0f};
        tf->scale = Vec3(0.4f);
        auto& mr = world.AddComponent<MeshRendererComponent>(e);
        mr.primitive = PrimitiveMeshType::Sphere;
        mr.material.baseColorFactor = Vec4(0.25f, 0.65f, 0.9f, 1.0f);
        mr.material.roughnessFactor = 0.35f;
    }

    // 3. 覆盖 Toon (+ Outline)、Unlit、Water 着色模型惰性编译，并校验 64x64 多级 Mipmap 上传路径
    {
        ImageDataRGBA8 checker;
        checker.width = 64;
        checker.height = 64;
        checker.srgb = true;
        checker.pixels.resize(64u * 64u * 4u);
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 64; ++x) {
                const bool odd = (((x / 8) + (y / 8)) & 1) != 0;
                const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
                checker.pixels[idx + 0] = odd ? 220u : 45u;
                checker.pixels[idx + 1] = odd ? 180u : 110u;
                checker.pixels[idx + 2] = odd ? 60u : 210u;
                checker.pixels[idx + 3] = 255u;
            }
        }
        assets.RegisterTexture("test://checker_64", std::move(checker));

        Entity toonE = world.CreateEntity("Toon");
        world.GetComponent<TransformComponent>(toonE)->position = {-2.5f, 1.0f, 5.0f};
        auto& tmr = world.AddComponent<MeshRendererComponent>(toonE);
        tmr.primitive = PrimitiveMeshType::Sphere;
        tmr.material.shadingModel = ShadingModel::Toon;
        tmr.material.outlineWidth = 0.03f;
        tmr.material.baseColorTexture = "test://checker_64";
        tmr.material.nearestFilter = false; // 触发 7 级 Mipmap 上传

        Entity unlitE = world.CreateEntity("Unlit");
        world.GetComponent<TransformComponent>(unlitE)->position = {0.0f, 1.0f, 5.0f};
        auto& umr = world.AddComponent<MeshRendererComponent>(unlitE);
        umr.primitive = PrimitiveMeshType::Cube;
        umr.material.shadingModel = ShadingModel::Unlit;
        umr.material.emissiveFactor = Vec3(0.6f, 0.9f, 0.4f);

        Entity waterE = world.CreateEntity("Water");
        world.GetComponent<TransformComponent>(waterE)->position = {2.5f, 0.2f, 5.0f};
        auto& wmr = world.AddComponent<MeshRendererComponent>(waterE);
        wmr.primitive = PrimitiveMeshType::Plane;
        wmr.material.shadingModel = ShadingModel::Water;
    }

    // 4. 校验 renderScale + CAS + csmCascadeCount=2 以及多帧延迟资源回收
    renderer.GetSettings().renderScale = 0.75f;
    renderer.GetSettings().sharpenStrength = 0.5f;
    renderer.GetSettings().csmCascadeCount = 2;

    renderer.RenderScene(world);
    const std::uint32_t firstMainDraws = renderer.GetStats().mainDrawCalls;
    CHECK(renderer.GetStats().skinnedMeshCount == 60u);
    CHECK(renderer.GetStats().skinnedDrawCalls >= 60u);
    CHECK(renderer.GetStats().autoInstancedDrawCalls >= 1u);
    // 12 个合批为 1 次 DrawCall，总 mainDrawCalls 应低于未合批数量（60 + 12 + 3 + outline + sky = 77）
    CHECK(firstMainDraws < 70u);

    ImageDataRGBA8 imgIdentity;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgIdentity));

    // 对 60 个蒙皮实体施加非单位骨骼变换，验证 GPU 蒙皮矩阵真实生效且改变渲染结果
    const Mat4 posedMat = glm::translate(Mat4(1.0f), Vec3(0.0f, 1.5f, 0.0f))
                        * glm::rotate(Mat4(1.0f), glm::radians(35.0f), Vec3(0.0f, 0.0f, 1.0f));
    if (auto* animPool = world.GetPool<AnimatorComponent>()) {
        for (auto& anim : animPool->Data()) {
            std::fill(anim.boneMatrices.begin(), anim.boneMatrices.end(), posedMat);
        }
    }

    // 3 帧 SSBO/VB 环缓冲在第 1..3 帧逐槽扩容并用 4 帧淘汰窗口回收，需运行 8 帧清空全部待淘汰槽位
    for (int f = 0; f < 8; ++f) {
        renderer.RenderScene(world);
    }
    CHECK(renderer.GetStats().pendingRetiredResources == 0);

    ImageDataRGBA8 img;
    REQUIRE(renderer.ReadbackOutputRGBA8(img));
    CHECK(img.width == 320);
    CHECK(img.height == 180);
    CHECK(ComputeMeanLuma(img) > 10.0);
    CHECK(ComputeLumaStdDev(img) > 5.0);

    double meanAbsDiff = 0.0;
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        meanAbsDiff += std::abs(static_cast<int>(img.pixels[i + 0]) - static_cast<int>(imgIdentity.pixels[i + 0]));
        meanAbsDiff += std::abs(static_cast<int>(img.pixels[i + 1]) - static_cast<int>(imgIdentity.pixels[i + 1]));
        meanAbsDiff += std::abs(static_cast<int>(img.pixels[i + 2]) - static_cast<int>(imgIdentity.pixels[i + 2]));
    }
    meanAbsDiff /= static_cast<double>((img.pixels.size() / 4) * 3);
    CHECK(meanAbsDiff > 0.2);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-01 - CSM 远景级联在修改 FOV、分割距离或移动投射体时同帧立即失效重绘") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 320, 180));
    renderer.GetSettings().csmCascadeCount = 4;
    renderer.GetSettings().csmSplitDistances = Vec4(8.0f, 20.0f, 60.0f, 180.0f);

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 8.0f, 0.0f};
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees({-15.0f, 0.0f, 0.0f});
    auto& camComp = world.AddComponent<CameraComponent>(cam);
    camComp.isPrimary = true;
    camComp.fovDegrees = 60.0f;

    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees({-55.0f, 25.0f, 0.0f});
    auto& sl = world.AddComponent<LightComponent>(sun);
    sl.type = LightType::Directional;
    sl.intensity = 4.0f;
    sl.castShadows = true;

    // 地面与远处（z=-85m，位于级联 2/3 内）的阴影投射物
    Entity floor = world.CreateEntity("Floor");
    world.GetComponent<TransformComponent>(floor)->position = {0.0f, 0.0f, -85.0f};
    world.GetComponent<TransformComponent>(floor)->scale = {60.0f, 1.0f, 60.0f};
    auto& fmr = world.AddComponent<MeshRendererComponent>(floor);
    fmr.primitive = PrimitiveMeshType::Plane;
    fmr.castShadows = false;

    Entity farCaster = world.CreateEntity("FarCaster");
    world.GetComponent<TransformComponent>(farCaster)->position = {-12.0f, 4.0f, -85.0f};
    world.GetComponent<TransformComponent>(farCaster)->scale = {6.0f, 8.0f, 6.0f};
    auto& cmr = world.AddComponent<MeshRendererComponent>(farCaster);
    cmr.primitive = PrimitiveMeshType::Cube;
    cmr.castShadows = true;

    // 第 1 帧全绘制，第 2 帧静止应当复用级联 2/3（shadowDrawCalls 显著下降）
    renderer.RenderScene(world);
    const std::uint32_t frame1ShadowDraws = renderer.GetStats().shadowDrawCalls;
    renderer.RenderScene(world);
    const std::uint32_t frame2ShadowDraws = renderer.GetStats().shadowDrawCalls;
    CHECK(frame1ShadowDraws > frame2ShadowDraws);

    // 移动远景投射体，必须同帧触发重绘，且渲染画面产生变化
    ImageDataRGBA8 beforeMove;
    REQUIRE(renderer.ReadbackOutputRGBA8(beforeMove));

    world.GetComponent<TransformComponent>(farCaster)->position.x = 12.0f;
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().shadowDrawCalls == frame1ShadowDraws);

    ImageDataRGBA8 afterMove;
    REQUIRE(renderer.ReadbackOutputRGBA8(afterMove));
    double moveDiff = 0.0;
    for (std::size_t i = 0; i < beforeMove.pixels.size(); i += 4) {
        moveDiff += std::abs(static_cast<int>(afterMove.pixels[i]) - static_cast<int>(beforeMove.pixels[i]));
    }
    moveDiff /= static_cast<double>(beforeMove.pixels.size() / 4);
    CHECK(moveDiff > 0.1);

    // 先静止一帧让级联再次缓存，然后修改 FOV 与 csmSplitDistances，必须同帧立即失效重绘
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().shadowDrawCalls < frame1ShadowDraws);

    world.GetComponent<CameraComponent>(cam)->fovDegrees = 35.0f;
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().shadowDrawCalls == frame1ShadowDraws);

    renderer.RenderScene(world);
    CHECK(renderer.GetStats().shadowDrawCalls < frame1ShadowDraws);
    renderer.GetSettings().csmSplitDistances = Vec4(10.0f, 30.0f, 90.0f, 200.0f);
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().shadowDrawCalls == frame1ShadowDraws);

    CHECK(ctx.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-03 - 蒙皮网格骨骼大幅位移超出绑定姿态包围盒时主通道与阴影仍正常绘制") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 320, 180));

    MeshData skinnedBox = ProceduralMesh::CreateCube(1.5f);
    for (auto& v : skinnedBox.vertices) {
        v.joints = UVec4(0u, 0u, 0u, 0u);
        v.weights = Vec4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    skinnedBox.RecomputeBounds();
    REQUIRE(skinnedBox.boneLocalBounds.size() == 1);
    assets.RegisterMesh("test://ren03_skinned_box", std::move(skinnedBox));

    World world;
    // 相机只观察 (40, 0, 0) 附近，绑定原点 (0, 0, 0) 完全在视锥之外
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {40.0f, 1.5f, 5.0f};
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees({-10.0f, 0.0f, 0.0f});
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees({-45.0f, 30.0f, 0.0f});
    auto& sl = world.AddComponent<LightComponent>(sun);
    sl.type = LightType::Directional;
    sl.intensity = 4.0f;
    sl.castShadows = true;

    Entity actor = world.CreateEntity("RemoteSkinnedActor");
    auto& mr = world.AddComponent<MeshRendererComponent>(actor);
    mr.meshPath = "test://ren03_skinned_box";
    mr.material.baseColorFactor = Vec4(0.95f, 0.25f, 0.15f, 1.0f);
    mr.castShadows = true;
    auto& anim = world.AddComponent<AnimatorComponent>(actor);
    anim.boneMatrices = { glm::translate(Mat4(1.0f), Vec3(40.0f, 0.5f, 0.0f)) };

    renderer.RenderScene(world);
    CHECK(renderer.GetStats().skinnedMeshCount == 1u);
    CHECK(renderer.GetStats().skinnedVisibleCount == 1u);
    CHECK(renderer.GetStats().skinnedMainDrawCalls >= 1u);
    CHECK(renderer.GetStats().skinnedShadowDrawCalls >= 1u);
    CHECK(renderer.GetStats().triangleCount >= 12u);

    ImageDataRGBA8 img;
    REQUIRE(renderer.ReadbackOutputRGBA8(img));
    // 屏幕中心像素必须呈现红色盒子而非深蓝背景
    const std::size_t centerIdx = ((90u * 320u) + 160u) * 4u;
    CHECK(img.pixels[centerIdx + 0] > img.pixels[centerIdx + 2]);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("MEM-01: GPU Morph/Instance 销毁清理、纹理预算 LRU 逐出与 200 轮加载卸载浸泡测试") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 256, 144));

    // 1. Morph 网格与显式实例化缓冲在实体销毁后必须自动回收
    {
        World world;
        Entity cam = world.CreateEntity("Cam");
        world.GetComponent<TransformComponent>(cam)->position = {0.0f, 1.0f, 5.0f};
        world.AddComponent<CameraComponent>(cam).isPrimary = true;

        MeshData morphBase = ProceduralMesh::CreateCube(1.0f);
        MorphTargetDelta mt;
        mt.name = "Expand";
        mt.positionDeltas.assign(morphBase.vertices.size(), Vec3(0.0f, 0.25f, 0.0f));
        morphBase.morphTargets.push_back(std::move(mt));
        assets.RegisterMesh("test://mem01_morph_cube", std::move(morphBase));

        Entity morphEnt = world.CreateEntity("MorphActor");
        auto& mmr = world.AddComponent<MeshRendererComponent>(morphEnt);
        mmr.meshPath = "test://mem01_morph_cube";
        auto& anim = world.AddComponent<AnimatorComponent>(morphEnt);
        anim.morphWeights = {0.5f};

        Entity instEnt = world.CreateEntity("InstActor");
        auto& ic = world.AddComponent<InstancedMeshComponent>(instEnt);
        ic.primitive = PrimitiveMeshType::Cube;
        ic.transforms = {Mat4(1.0f), glm::translate(Mat4(1.0f), Vec3(2.0f, 0.0f, 0.0f))};

        renderer.RenderScene(world);
        CHECK(renderer.GetCachedMorphMeshCount() == 1u);
        CHECK(renderer.GetCachedInstanceBufferCount() == 1u);

        world.DestroyEntity(morphEnt);
        world.DestroyEntity(instEnt);
        renderer.RenderScene(world);
        CHECK(renderer.GetCachedMorphMeshCount() == 0u);
        CHECK(renderer.GetCachedInstanceBufferCount() == 0u);
    }

    // 2. 纹理显存硬上限 LRU 逐出（逐帧销毁旧实体以保护当前帧纹理不被中途逐出）
    {
        renderer.SetTextureMemoryBudgetBytes(512ull * 1024ull); // 512 KB 预算
        World world;
        Entity cam = world.CreateEntity("Cam");
        world.GetComponent<TransformComponent>(cam)->position = {0.0f, 0.0f, 6.0f};
        world.AddComponent<CameraComponent>(cam).isPrimary = true;

        Entity prevQuad = Entity::Null();
        for (int i = 0; i < 6; ++i) {
            if (!prevQuad.IsNull()) {
                world.DestroyEntity(prevQuad);
            }
            ImageDataRGBA8 tex;
            tex.width = 256;
            tex.height = 256;
            tex.pixels.assign(256u * 256u * 4u, static_cast<std::uint8_t>(40 + i * 30));
            const std::string tkey = "mem01://tex_" + std::to_string(i);
            assets.RegisterTexture(tkey, std::move(tex));

            Entity e = world.CreateEntity("Quad_" + std::to_string(i));
            world.GetComponent<TransformComponent>(e)->position = {0.0f, 0.0f, 0.0f};
            auto& mr = world.AddComponent<MeshRendererComponent>(e);
            mr.primitive = PrimitiveMeshType::Cube;
            mr.material.baseColorTexture = tkey;
            prevQuad = e;
            renderer.RenderScene(world);
        }
        // 每张 256x256 RGBA8+Mip 约 349 KB，6 帧后仅保留最近使用且不超 512 KB 硬上限
        CHECK(renderer.GetTotalTextureBytes() <= 512ull * 1024ull);
        CHECK(renderer.GetCachedTextureCount() <= 2u);
    }

    // 3. 200 轮加载/渲染/卸载浸泡测试（CPU 与 GPU 缓存有界且零 Vulkan 验证错误）
    {
        renderer.SetTextureMemoryBudgetBytes(4ull * 1024ull * 1024ull);
        renderer.SetMeshMemoryBudgetBytes(4ull * 1024ull * 1024ull);

        World world;
        Entity cam = world.CreateEntity("Cam");
        world.GetComponent<TransformComponent>(cam)->position = {0.0f, 1.0f, 5.0f};
        world.AddComponent<CameraComponent>(cam).isPrimary = true;

        for (int round = 0; round < 200; ++round) {
            const std::string mKey = "mem01://soak_mesh_" + std::to_string(round);
            const std::string tKey = "mem01://soak_tex_" + std::to_string(round);
            assets.RegisterMesh(mKey, ProceduralMesh::CreateCube(1.0f));
            ImageDataRGBA8 tex;
            tex.width = 64;
            tex.height = 64;
            tex.pixels.assign(64u * 64u * 4u, static_cast<std::uint8_t>((round * 7) & 0xFF));
            assets.RegisterTexture(tKey, std::move(tex));

            Entity e = world.CreateEntity("Soak");
            auto& mr = world.AddComponent<MeshRendererComponent>(e);
            mr.meshPath = mKey;
            mr.material.baseColorTexture = tKey;

            renderer.RenderScene(world);

            world.DestroyEntity(e);
            renderer.InvalidateMesh(mKey);
            renderer.InvalidateTexture(tKey);
            assets.UnregisterMesh(mKey);
            assets.UnregisterTexture(tKey);
            if ((round % 20) == 19) {
                assets.EvictUnused(0);
            }
            if ((round % 32) == 31) {
                ctx.WaitIdle();
            }
        }
        for (int f = 0; f < 5; ++f) {
            renderer.RenderScene(world);
        }
        CHECK(renderer.GetTotalMeshBytes() < 2ull * 1024ull * 1024ull);
        CHECK(renderer.GetTotalTextureBytes() < 2ull * 1024ull * 1024ull);
        CHECK(renderer.GetStats().pendingRetiredResources == 0u);
    }

    CHECK(ctx.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-06: 实体渲染句柄缓存与持久静态合批稳态零 SSBO 重传") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 320, 180));

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 8.0f, 58.0f};
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees({-18.0f, 0.0f, 0.0f});
    auto& cc = world.AddComponent<CameraComponent>(cam);
    cc.isPrimary = true;
    cc.farPlane = 500.0f;

    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees({-45.0f, 25.0f, 0.0f});
    auto& sl = world.AddComponent<LightComponent>(sun);
    sl.type = LightType::Directional;
    sl.intensity = 2.0f;

    std::vector<Entity> cubes;
    cubes.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        const int gx = i % 40;
        const int gz = i / 40;
        Entity e = world.CreateEntity("StaticCube");
        world.GetComponent<TransformComponent>(e)->position = {
            static_cast<float>(gx - 20) * 1.4f,
            0.0f,
            static_cast<float>(gz) * 1.4f - 5.0f
        };
        auto& mr = world.AddComponent<MeshRendererComponent>(e);
        mr.primitive = PrimitiveMeshType::Cube;
        mr.material.baseColorFactor = Vec4(0.3f, 0.7f, 0.9f, 1.0f);
        cubes.push_back(e);
    }
    TransformSystem::UpdateAll(world);

    // 3 帧环缓冲首轮分别填充全部 3 个 GPU 槽位，第 4 帧起稳态 SSBO 上传字节必须归零
    for (std::uint32_t f = 0; f < VulkanContext::kMaxFramesInFlight; ++f) {
        renderer.RenderScene(world);
        if (f == 0) {
            CHECK(renderer.GetStats().ssboUploadBytesThisFrame > 0u);
        }
        CHECK(renderer.GetStats().autoInstancedInstances == 1000u);
    }

    renderer.RenderScene(world);
    CHECK(renderer.GetStats().ssboUploadBytesThisFrame == 0u);
    CHECK(renderer.GetStats().autoInstancedInstances == 1000u);

    ImageDataRGBA8 imgBefore;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgBefore));

    // 修改其中一个可见立方体的位置并刷新 Transform，必须触发增量重传并改变画面
    world.GetComponent<TransformComponent>(cubes[120])->position = {0.0f, 6.2f, 50.0f};
    world.GetComponent<TransformComponent>(cubes[120])->dirty = true;
    TransformSystem::UpdateAll(world);

    renderer.RenderScene(world);
    CHECK(renderer.GetStats().ssboUploadBytesThisFrame > 0u);
    ImageDataRGBA8 imgAfter;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgAfter));

    double meanDiff = 0.0;
    for (std::size_t i = 0; i < imgBefore.pixels.size(); i += 4) {
        meanDiff += std::abs(static_cast<int>(imgBefore.pixels[i]) - static_cast<int>(imgAfter.pixels[i]));
    }
    meanDiff /= static_cast<double>(imgBefore.pixels.size() / 4);
    CHECK(meanDiff > 0.05);

    // 同步剩余环槽位后，下一稳态帧再次归零
    for (std::uint32_t f = 1; f < VulkanContext::kMaxFramesInFlight; ++f) {
        renderer.RenderScene(world);
    }
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().ssboUploadBytesThisFrame == 0u);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-02: 自动合批按 castShadows 分组，非投影实例不得被同组投影实例传染") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 320, 180));

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 9.0f, 12.0f};
    world.GetComponent<TransformComponent>(cam)->SetEulerDegrees({-38.0f, 0.0f, 0.0f});
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees({-75.0f, 0.0f, 0.0f});
    auto& sl = world.AddComponent<LightComponent>(sun);
    sl.type = LightType::Directional;
    sl.intensity = 4.5f;
    sl.castShadows = true;

    Entity ground = world.CreateEntity("Ground");
    world.GetComponent<TransformComponent>(ground)->scale = {24.0f, 1.0f, 24.0f};
    auto& gmr = world.AddComponent<MeshRendererComponent>(ground);
    gmr.primitive = PrimitiveMeshType::Plane;
    gmr.material.baseColorFactor = Vec4(0.85f, 0.85f, 0.85f, 1.0f);
    gmr.castShadows = false;
    gmr.receiveShadows = true;

    // 仅 1 个投射阴影的立方体，先测基线 shadowDrawCalls
    Entity caster = world.CreateEntity("CubeCaster");
    world.GetComponent<TransformComponent>(caster)->position = {-3.5f, 2.0f, 0.0f};
    auto& cmr = world.AddComponent<MeshRendererComponent>(caster);
    cmr.primitive = PrimitiveMeshType::Cube;
    cmr.material.baseColorFactor = Vec4(0.8f, 0.3f, 0.2f, 1.0f);
    cmr.castShadows = true;

    TransformSystem::UpdateAll(world);
    renderer.InvalidateShadowCascades();
    renderer.RenderScene(world);
    const std::uint32_t baseShadowDraws = renderer.GetStats().shadowDrawCalls;
    CHECK(baseShadowDraws > 0u);

    // 再添加 5 个同网格同材质但 castShadows=false 的立方体
    for (int i = 0; i < 5; ++i) {
        Entity nc = world.CreateEntity("NonCaster_" + std::to_string(i));
        world.GetComponent<TransformComponent>(nc)->position = {-1.0f + static_cast<float>(i) * 1.5f, 2.0f, 0.0f};
        auto& nmr = world.AddComponent<MeshRendererComponent>(nc);
        nmr.primitive = PrimitiveMeshType::Cube;
        nmr.material.baseColorFactor = Vec4(0.8f, 0.3f, 0.2f, 1.0f);
        nmr.castShadows = false;
    }
    TransformSystem::UpdateAll(world);
    renderer.InvalidateShadowCascades();
    renderer.RenderScene(world);

    // 5 个非投影实例独立合批且不增加任何阴影 DrawCall
    CHECK(renderer.GetStats().autoInstancedInstances == 5u);
    CHECK(renderer.GetStats().shadowDrawCalls == baseShadowDraws);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-04: 精确 IEC sRGB LUT、零 Mip0 拷贝与 Worker 预生成 Mip 链") {
    // 1. 验证精确 IEC sRGB LUT：纯色 0 / 188 / 255 下采样不漂移
    ImageDataRGBA8 img;
    img.width = 64;
    img.height = 64;
    img.srgb = true;
    img.pixels.assign(64u * 64u * 4u, 188u);
    img.GeneratePrebuiltMips(false);
    REQUIRE(img.prebuiltMips.size() == 6u); // 32, 16, 8, 4, 2, 1
    CHECK(img.prebuiltMips[0].width == 32);
    CHECK(img.prebuiltMips[0].pixels[0] == 188);
    CHECK(img.prebuiltMips.back().width == 1);
    CHECK(img.prebuiltMips.back().pixels[0] == 188);

    // 2. 验证带 prebuiltMips 纹理以及 ui:///voxel:// 无 Mip 规则在渲染器中正常上传
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 256, 144));

    assets.RegisterTexture("ren04://prebuilt_srgb", std::move(img));

    ImageDataRGBA8 uiImg;
    uiImg.width = 32;
    uiImg.height = 32;
    uiImg.srgb = true;
    uiImg.pixels.assign(32u * 32u * 4u, 220u);
    assets.RegisterTexture("ui://ren04_panel", std::move(uiImg));

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 0.0f, 4.0f};
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    Entity e1 = world.CreateEntity("PrebuiltObj");
    auto& mr1 = world.AddComponent<MeshRendererComponent>(e1);
    mr1.primitive = PrimitiveMeshType::Cube;
    mr1.material.baseColorTexture = "ren04://prebuilt_srgb";

    Entity e2 = world.CreateEntity("UiObj");
    world.GetComponent<TransformComponent>(e2)->position = {1.5f, 0.0f, 0.0f};
    auto& mr2 = world.AddComponent<MeshRendererComponent>(e2);
    mr2.primitive = PrimitiveMeshType::Cube;
    mr2.material.baseColorTexture = "ui://ren04_panel";

    TransformSystem::UpdateAll(world);
    renderer.RenderScene(world);

    CHECK(renderer.GetCachedTextureCount() >= 2u);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("REN-05: 完整帧耗时驱动动态分辨率滞回与最小驻留帧数防抖") {
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VulkanContext ctx;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 640, 360));

    renderer.GetSettings().enableDynamicResolution = true;
    renderer.GetSettings().targetFrameMs = 16.67f;

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = {0.0f, 0.0f, 5.0f};
    world.AddComponent<CameraComponent>(cam).isPrimary = true;
    Entity cube = world.CreateEntity("Cube");
    world.AddComponent<MeshRendererComponent>(cube).primitive = PrimitiveMeshType::Cube;
    TransformSystem::UpdateAll(world);

    // 1. 持续高墙钟耗时（模拟脚本/CPU 瓶颈）：24 帧内受 8 帧最小驻留限制，最多降档/重建 <= 3 次
    for (int f = 0; f < 24; ++f) {
        renderer.NotifyFrameTimeMs(30.0f);
        renderer.RenderScene(world);
    }
    const float loweredScale = renderer.GetStats().effectiveRenderScale;
    const std::uint32_t rebuildsAfterDrop = renderer.GetStats().dynamicResRebuildCount;
    CHECK(loweredScale < 1.0f);
    CHECK(rebuildsAfterDrop >= 1u);
    CHECK(rebuildsAfterDrop <= 3u);

    // 2. 先喂入 6 帧目标帧时 16.0ms 使 EMA 回到死区，再连续 16 帧死区 (17.0ms) 不得触发任何重建
    for (int f = 0; f < 6; ++f) {
        renderer.NotifyFrameTimeMs(16.0f);
        renderer.RenderScene(world);
    }
    const float deadbandScale = renderer.GetStats().effectiveRenderScale;
    const std::uint32_t deadbandRebuilds = renderer.GetStats().dynamicResRebuildCount;
    for (int f = 0; f < 16; ++f) {
        renderer.NotifyFrameTimeMs(17.0f);
        renderer.RenderScene(world);
    }
    CHECK(renderer.GetStats().dynamicResRebuildCount == deadbandRebuilds);
    CHECK(renderer.GetStats().effectiveRenderScale == doctest::Approx(deadbandScale));

    // 3. 持续低耗时 (8.0ms) 24 帧：分辨率逐步回升
    for (int f = 0; f < 24; ++f) {
        renderer.NotifyFrameTimeMs(8.0f);
        renderer.RenderScene(world);
    }
    CHECK(renderer.GetStats().effectiveRenderScale > loweredScale);

    // 多帧后延迟退休队列必须清空，且零 Vulkan 验证错误
    for (int f = 0; f < 5; ++f) {
        renderer.RenderScene(world);
    }
    CHECK(renderer.GetStats().pendingRetiredResources == 0u);
    CHECK(ctx.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    ctx.Shutdown();
}

TEST_CASE("T3-03: Clustered Forward+ 64 光源、CPU Hi-Z 遮挡剔除、Indirect Draw 与 TAA 验证") {
    VulkanContext ctx;
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&ctx, &assets, 256, 144));
    renderer.GetSettings().enableIBL = false;
    renderer.GetSettings().drawSkybox = false;
    renderer.GetSettings().enableSSAO = false;
    renderer.GetSettings().enableShadows = false;

    auto meanLuma = [](const ImageDataRGBA8& img) {
        double sum = 0.0;
        const std::size_t n = img.pixels.size() / 4u;
        for (std::size_t i = 0; i < n; ++i) {
            sum += 0.2126 * img.pixels[i * 4u + 0] + 0.7152 * img.pixels[i * 4u + 1] + 0.0722 * img.pixels[i * 4u + 2];
        }
        return n > 0 ? (sum / static_cast<double>(n)) : 0.0;
    };

    // 1. Clustered Forward+：创建 64 盏点光源（前 20 盏放在远处低强度，后 44 盏放在物体正前方高强度），
    //    关闭分簇时 16 灯上限只会选中高分的前 16 盏，若故意把 20 盏低范围灯放到靠近相机、或全部 64 盏点亮视野内物体，
    //    分簇光照应能点亮全部 64 盏并显著高于 16 灯上限下的亮度
    {
        World w;
        Entity cam = w.CreateEntity("Cam");
        w.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 0.0f, 18.0f);
        w.AddComponent<CameraComponent>(cam).isPrimary = true;

        Entity wall = w.CreateEntity("LitWall");
        auto* wtf = w.GetComponent<TransformComponent>(wall);
        wtf->position = Vec3(0.0f, 0.0f, 0.0f);
        wtf->scale = Vec3(24.0f, 14.0f, 1.0f);
        auto& wmr = w.AddComponent<MeshRendererComponent>(wall);
        wmr.primitive = PrimitiveMeshType::Cube;
        wmr.material.baseColorFactor = Vec4(0.9f, 0.9f, 0.9f, 1.0f);
        wmr.material.roughnessFactor = 0.8f;

        // 在相机附近放 16 盏离墙较远、几乎照不到墙面的“相机近光”（在 score 排序时排前 16），
        // 再在墙面正前方放 48 盏高亮度小范围点光（总计 64 盏）
        for (int i = 0; i < 16; ++i) {
            Entity l = w.CreateEntity("NearCamLight_" + std::to_string(i));
            w.GetComponent<TransformComponent>(l)->position = Vec3(static_cast<float>(i - 8) * 0.2f, 0.0f, 16.5f);
            auto& lc = w.AddComponent<LightComponent>(l);
            lc.type = LightType::Point;
            lc.intensity = 200.0f;
            lc.range = 2.0f; // 够不到 z=0 的墙面
            lc.color = Vec3(1.0f, 1.0f, 1.0f);
        }
        for (int i = 0; i < 48; ++i) {
            Entity l = w.CreateEntity("WallLight_" + std::to_string(i));
            const float lx = static_cast<float>((i % 8) - 4) * 2.5f;
            const float ly = static_cast<float>((i / 8) - 3) * 1.8f;
            w.GetComponent<TransformComponent>(l)->position = Vec3(lx, ly, 1.5f);
            auto& lc = w.AddComponent<LightComponent>(l);
            lc.type = LightType::Point;
            lc.intensity = 40.0f;
            lc.range = 5.0f;
            lc.color = Vec3(1.0f, 0.85f, 0.6f);
        }
        TransformSystem::UpdateAll(w);

        renderer.GetSettings().enableClusteredLighting = false;
        renderer.RenderScene(w);
        ImageDataRGBA8 imgLegacy;
        REQUIRE(renderer.ReadbackOutputRGBA8(imgLegacy));

        renderer.GetSettings().enableClusteredLighting = true;
        renderer.RenderScene(w);
        ImageDataRGBA8 imgClustered;
        REQUIRE(renderer.ReadbackOutputRGBA8(imgClustered));

        CHECK(renderer.GetStats().lightCount == 64u);
        CHECK(meanLuma(imgClustered) > meanLuma(imgLegacy) + 15.0);
        renderer.GetSettings().enableClusteredLighting = false;
    }

    // 2. CPU Hi-Z 遮挡剔除：大墙前方 4 个可见立方体 + 大墙后方 28 个完全被遮挡立方体
    {
        World w;
        Entity cam = w.CreateEntity("Cam");
        w.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 0.0f, 14.0f);
        w.AddComponent<CameraComponent>(cam).isPrimary = true;

        Entity dir = w.CreateEntity("Sun");
        w.GetComponent<TransformComponent>(dir)->SetEulerDegrees(Vec3(-45.0f, 20.0f, 0.0f));
        w.AddComponent<LightComponent>(dir).type = LightType::Directional;

        Entity occluder = w.CreateEntity("BigWall");
        auto* otf = w.GetComponent<TransformComponent>(occluder);
        otf->position = Vec3(0.0f, 0.0f, 4.0f);
        otf->scale = Vec3(24.0f, 16.0f, 1.0f);
        auto& omr = w.AddComponent<MeshRendererComponent>(occluder);
        omr.primitive = PrimitiveMeshType::Cube;
        omr.material.baseColorFactor = Vec4(0.3f, 0.5f, 0.7f, 1.0f);

        for (int i = 0; i < 4; ++i) {
            Entity front = w.CreateEntity("Front_" + std::to_string(i));
            w.GetComponent<TransformComponent>(front)->position = Vec3(static_cast<float>(i - 2) * 1.6f, 0.0f, 7.0f);
            auto& mr = w.AddComponent<MeshRendererComponent>(front);
            mr.primitive = PrimitiveMeshType::Cube;
            mr.material.baseColorFactor = Vec4(0.9f, 0.2f, 0.2f, 1.0f);
        }
        for (int i = 0; i < 28; ++i) {
            Entity back = w.CreateEntity("Back_" + std::to_string(i));
            w.GetComponent<TransformComponent>(back)->position = Vec3(
                static_cast<float>((i % 7) - 3) * 1.5f,
                static_cast<float>((i / 7) - 2) * 1.5f,
                -4.0f
            );
            auto& mr = w.AddComponent<MeshRendererComponent>(back);
            mr.primitive = PrimitiveMeshType::Cube;
            mr.material.baseColorFactor = Vec4(0.2f, 0.9f, 0.2f, 1.0f);
            mr.material.roughnessFactor = 0.15f + 0.025f * static_cast<float>(i);
        }
        TransformSystem::UpdateAll(w);

        renderer.GetSettings().enableOcclusionCulling = false;
        renderer.RenderScene(w);
        const auto statsNoCull = renderer.GetStats();
        ImageDataRGBA8 imgNoCull;
        REQUIRE(renderer.ReadbackOutputRGBA8(imgNoCull));

        renderer.GetSettings().enableOcclusionCulling = true;
        renderer.RenderScene(w);
        const auto statsCull = renderer.GetStats();
        ImageDataRGBA8 imgCull;
        REQUIRE(renderer.ReadbackOutputRGBA8(imgCull));

        CHECK(statsCull.occludedMeshCount >= 20u);
        CHECK(statsCull.mainDrawCalls < statsNoCull.mainDrawCalls);
        CHECK(statsCull.triangleCount < statsNoCull.triangleCount);
        CHECK(std::abs(meanLuma(imgCull) - meanLuma(imgNoCull)) < 1.0);
        renderer.GetSettings().enableOcclusionCulling = false;
    }

    // 3. Indirect Static Draw + TAA 时域抗锯齿与切镜历史重置
    {
        World w;
        Entity cam = w.CreateEntity("Cam");
        w.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 1.0f, 12.0f);
        w.AddComponent<CameraComponent>(cam).isPrimary = true;

        Entity dir = w.CreateEntity("Sun");
        w.GetComponent<TransformComponent>(dir)->SetEulerDegrees(Vec3(-40.0f, 15.0f, 0.0f));
        w.AddComponent<LightComponent>(dir).type = LightType::Directional;

        for (int i = 0; i < 8; ++i) {
            Entity c = w.CreateEntity("InstCube_" + std::to_string(i));
            w.GetComponent<TransformComponent>(c)->position = Vec3(static_cast<float>(i - 4) * 1.8f, 0.0f, 0.0f);
            auto& mr = w.AddComponent<MeshRendererComponent>(c);
            mr.primitive = PrimitiveMeshType::Cube;
            mr.material.baseColorFactor = Vec4(0.8f, 0.6f, 0.3f, 1.0f);
        }
        TransformSystem::UpdateAll(w);

        renderer.GetSettings().enableIndirectDraw = true;
        renderer.GetSettings().enableTAA = true;
        for (int f = 0; f < 6; ++f) {
            renderer.RenderScene(w);
        }
        ImageDataRGBA8 taaImg;
        REQUIRE(renderer.ReadbackOutputRGBA8(taaImg));
        CHECK(meanLuma(taaImg) > 5.0);

        // 切镜传送 100m 触发 TAA 历史自动重置
        w.GetComponent<TransformComponent>(cam)->position = Vec3(100.0f, 1.0f, 12.0f);
        TransformSystem::UpdateAll(w);
        renderer.RenderScene(w);
        renderer.GetSettings().enableIndirectDraw = false;
        renderer.GetSettings().enableTAA = false;
    }

    CHECK(ctx.GetValidationErrorCount() == 0);
    renderer.Shutdown();
    ctx.Shutdown();
}
