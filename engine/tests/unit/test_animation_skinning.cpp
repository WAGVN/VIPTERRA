/**
 * @file test_animation_skinning.cpp
 * @brief Blender 规范骨骼蒙皮、Morph Target、交叉淡入融合、上下半身分层混合与骨骼挂点单元测试
 */

#include <doctest/doctest.h>

#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/GltfLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"

#include <cmath>
#include <filesystem>

using namespace vipterra;
namespace fs = std::filesystem;

TEST_CASE("Animation - Blender 骨骼蒙皮加载、交叉融合、上下半身遮罩与挂点同步") {
    const std::string skinnedGlb = "test_output/skinned_actor.glb";
    REQUIRE(GltfLoader::WriteProceduralSkinnedGlb(skinnedGlb));
    REQUIRE(FileSystem::Exists(skinnedGlb));

    AssetManager assets;
    const auto gltf = assets.LoadGltf(skinnedGlb);
    REQUIRE(gltf != nullptr);
    REQUIRE(gltf->skeletons.size() == 1);
    CHECK(gltf->skeletons[0].bones.size() == 3);
    REQUIRE(gltf->animations.size() == 2);
    CHECK(gltf->animations[0].name == "Idle");
    CHECK(gltf->animations[1].name == "Action");
    REQUIRE(gltf->primitives.size() == 1);
    CHECK(gltf->primitives[0].mesh.morphTargets.size() == 1);

    World world;
    const Entity actor = assets.ImportGltfIntoWorld(world, skinnedGlb, "Soldier");
    REQUIRE(world.IsAlive(actor));
    Entity rigNode = world.FindEntityByName("SkinnedRig");
    REQUIRE(world.IsAlive(rigNode));
    auto* anim = world.GetComponent<AnimatorComponent>(rigNode);
    REQUIRE(anim != nullptr);

    // 挂载一把长剑或步枪到 Arm 骨骼
    Entity weapon = world.CreateEntity("AttachedRifle");
    auto& att = world.AddComponent<BoneAttachmentComponent>(weapon);
    att.targetEntity = rigNode;
    att.boneName = "Arm";
    att.localPosition = Vec3(0.0f, 0.25f, 0.0f);

    AnimationSystem animSys;
    animSys.Update(world, assets, 0.2f);
    CHECK(anim->boneMatrices.size() == 3);
    CHECK(anim->boneModelMatrices.size() == 3);

    Mat4 armWorld{1.0f};
    REQUIRE(AnimationSystem::GetBoneWorldMatrix(world, rigNode, "Arm", armWorld));
    const Vec3 wPos = world.GetComponent<TransformComponent>(weapon)->GetWorldPosition();
    CHECK(glm::distance(wPos, Vec3(armWorld * Vec4(0.0f, 0.25f, 0.0f, 1.0f))) < 0.01f);

    // 交叉淡入融合至 Action + 上半身独立混合层 + Morph Target
    anim->CrossFade("Action", 0.3f, true);
    anim->upperBodyClip = "Action";
    anim->upperBodyRootBone = "Torso";
    anim->upperBodyWeight = 0.85f;
    anim->morphWeights = { 0.75f };
    for (int i = 0; i < 20; ++i) {
        animSys.Update(world, assets, 0.02f);
    }
    CHECK(anim->currentClip == "Action");
    CHECK(anim->nextClip.empty());

    // 验证 LOD 组件 + GPU 蒙皮渲染无 Vulkan 验证错误
    VulkanContext vk;
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    REQUIRE(vk.Initialize(nullptr, cfg));

    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&vk, &assets, 320, 180));

    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 1.2f, 4.0f);
    world.AddComponent<CameraComponent>(cam).isPrimary = true;
    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-45.0f, 30.0f, 0.0f));
    auto& lt = world.AddComponent<LightComponent>(sun);
    lt.type = LightType::Directional;
    lt.castShadows = true;

    renderer.RenderScene(world);
    ImageDataRGBA8 img;
    REQUIRE(renderer.ReadbackOutputRGBA8(img));
    CHECK(img.IsValid());
    CHECK(vk.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    vk.Shutdown();
    std::error_code ec;
    fs::remove_all("test_output", ec);
}

TEST_CASE("SKN-01 - 多 primitive glTF 蒙皮、非单位缩放与 Root/MeshNode 骨骼挂点统一解析") {
    const std::string multiGlb = "test_output/multi_prim_skinned.glb";
    REQUIRE(GltfLoader::WriteProceduralMultiPrimSkinnedGlb(multiGlb));

    AssetManager assets;
    const auto gltf = assets.LoadGltf(multiGlb);
    REQUIRE(gltf != nullptr);
    REQUIRE(gltf->primitives.size() == 2);
    REQUIRE(gltf->skeletons.size() == 1);

    World world;
    const Entity root = assets.ImportGltfIntoWorld(world, multiGlb, "MultiSoldier");
    REQUIRE(world.IsAlive(root));

    const Entity rigNode = AnimationSystem::FindFirstAnimator(world, root);
    REQUIRE(world.IsAlive(rigNode));
    CHECK(world.GetComponent<TransformComponent>(rigNode)->scale.x == doctest::Approx(1.2f));

    // 多 primitive 子实体必须通过 SkeletonLinkComponent 关联到同一 AnimatorComponent
    const auto& children = world.GetChildrenRaw(rigNode);
    REQUIRE(children.size() == 2);
    for (Entity sub : children) {
        CHECK(world.HasComponent<MeshRendererComponent>(sub));
        CHECK(world.HasComponent<SkeletonLinkComponent>(sub));
        CHECK(AnimationSystem::ResolveAnimatorEntity(world, sub, false) == rigNode);
    }

    // 挂点 1 指向 glTF root，挂点 2 指向子 primitive
    Entity attRoot = world.CreateEntity("AttachViaRoot");
    auto& ba1 = world.AddComponent<BoneAttachmentComponent>(attRoot);
    ba1.targetEntity = root;
    ba1.boneName = "Arm";
    ba1.localPosition = Vec3(0.0f, 0.3f, 0.0f);

    Entity attSub = world.CreateEntity("AttachViaSub");
    auto& ba2 = world.AddComponent<BoneAttachmentComponent>(attSub);
    ba2.targetEntity = children[0];
    ba2.boneName = "Arm";
    ba2.localPosition = Vec3(0.0f, 0.3f, 0.0f);

    VulkanContext vk;
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    REQUIRE(vk.Initialize(nullptr, cfg));

    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&vk, &assets, 320, 180));

    Entity cam = world.CreateEntity("Cam");
    world.GetComponent<TransformComponent>(cam)->position = Vec3(0.0f, 1.4f, 4.5f);
    world.AddComponent<CameraComponent>(cam).isPrimary = true;
    Entity sun = world.CreateEntity("Sun");
    world.GetComponent<TransformComponent>(sun)->SetEulerDegrees(Vec3(-45.0f, 30.0f, 0.0f));
    auto& lt = world.AddComponent<LightComponent>(sun);
    lt.type = LightType::Directional;
    lt.castShadows = true;

    AnimationSystem animSys;
    TransformSystem::UpdateAll(world);
    animSys.Update(world, assets, 0.0f);
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().skinnedMeshCount == 2u);
    CHECK(renderer.GetStats().skinnedDrawCalls >= 2u);

    ImageDataRGBA8 imgT0;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgT0));

    // 推进动作片段 + 非零 Morph，验证两个 primitive 蒙皮变形且双挂点一致跟随
    if (auto* anim = world.GetComponent<AnimatorComponent>(rigNode)) {
        anim->morphWeights = { 0.8f };
    }
    animSys.Update(world, assets, 0.3f);
    TransformSystem::UpdateAll(world);
    renderer.RenderScene(world);
    CHECK(renderer.GetStats().skinnedMeshCount == 2u);
    CHECK(renderer.GetStats().skinnedDrawCalls >= 2u);

    const Vec3 p1 = world.GetComponent<TransformComponent>(attRoot)->GetWorldPosition();
    const Vec3 p2 = world.GetComponent<TransformComponent>(attSub)->GetWorldPosition();
    CHECK(glm::distance(p1, p2) < 1e-4f);

    ImageDataRGBA8 imgT1;
    REQUIRE(renderer.ReadbackOutputRGBA8(imgT1));
    double diff = 0.0;
    for (std::size_t i = 0; i < imgT0.pixels.size(); i += 4) {
        diff += std::abs(static_cast<int>(imgT1.pixels[i + 0]) - static_cast<int>(imgT0.pixels[i + 0]));
        diff += std::abs(static_cast<int>(imgT1.pixels[i + 1]) - static_cast<int>(imgT0.pixels[i + 1]));
        diff += std::abs(static_cast<int>(imgT1.pixels[i + 2]) - static_cast<int>(imgT0.pixels[i + 2]));
    }
    diff /= static_cast<double>((imgT0.pixels.size() / 4) * 3);
    CHECK(diff > 0.2);
    CHECK(vk.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    vk.Shutdown();
    std::error_code ec;
    fs::remove_all("test_output", ec);
}
