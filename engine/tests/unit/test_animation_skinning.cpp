/**
 * @file test_animation_skinning.cpp
 * @brief Blender 规范骨骼蒙皮、Morph Target、交叉淡入融合、上下半身分层混合与骨骼挂点单元测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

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
    VIPTERRA_REQUIRE_VULKAN(vk.Initialize(nullptr, cfg));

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
