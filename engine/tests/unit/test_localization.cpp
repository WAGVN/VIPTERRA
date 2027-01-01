/**
 * @file test_localization.cpp
 * @brief 游戏多语言本地化（LocalizationSystem）、动态 TrueType 中文字体与 Lua API 单元测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/EventBus.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/localization/LocalizationSystem.h"
#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/script/ScriptEngine.h"
#include "vipterra/ui/UiCanvas.h"

#include <filesystem>

using namespace vipterra;

TEST_CASE("LocalizationSystem - 目录扫描、Mod 覆盖、四级回退、模板插值、EventBus 与偏好持久化") {
    const std::string tmpDir = "test_output/locales_unit";
    std::filesystem::remove_all(tmpDir);
    FileSystem::EnsureDirectory(tmpDir);

    REQUIRE(FileSystem::WriteTextFile(
        tmpDir + "/en-US.json",
        R"({"meta":{"code":"en-US","displayName":"English","fontId":"cjk","fallback":""},
            "strings":{"hello":"Hello {name}!","only_en":"Fallback Only"}})"
    ));
    REQUIRE(FileSystem::WriteTextFile(
        tmpDir + "/zh-CN.json",
        R"({"meta":{"code":"zh-CN","displayName":"简体中文","fontId":"cjk","fallback":"en-US"},
            "strings":{"hello":"你好，{name}！"}})"
    ));

    LocalizationSystem loc;
    CHECK(loc.LoadDirectory(tmpDir) == 2);

    const auto langs = loc.GetAvailableLanguages();
    REQUIRE(langs.size() == 2);
    CHECK(langs[0].code == "en-US");
    CHECK(langs[1].code == "zh-CN");
    CHECK(langs[1].displayName == "简体中文");

    EventBus bus;
    std::string eventLang;
    std::string eventPrev;
    bus.Subscribe<LocaleChangedEvent>([&](const LocaleChangedEvent& ev) {
        eventLang = ev.language;
        eventPrev = ev.previous;
    });

    CHECK(loc.SetLanguage("zh-CN", &bus));
    CHECK(eventLang == "zh-CN");
    CHECK(eventPrev == "en-US");
    CHECK(loc.Format("hello", {{"name", "旅行者"}}) == "你好，旅行者！");
    // 缺失词条自动回退到 en-US
    CHECK(loc.Translate("only_en") == "Fallback Only");
    // 未定义 Key 回退原 Key
    CHECK(loc.Translate("unknown.key") == "unknown.key");

    // Mod / 覆盖语言包增量覆盖单个词条而不破坏其它字段
    REQUIRE(FileSystem::WriteTextFile(
        tmpDir + "/mod_zh.json",
        R"({"meta":{"code":"zh-CN"},"strings":{"hello":"欢迎光临，{name}！"}})"
    ));
    CHECK(loc.LoadLanguageFile(tmpDir + "/mod_zh.json"));
    CHECK(loc.Format("hello", {{"name", "史蒂夫"}}) == "欢迎光临，史蒂夫！");
    CHECK(loc.GetLanguageInfo("zh-CN")->displayName == "简体中文");

    // 偏好保存与重加载
    const std::string prefPath = tmpDir + "/pref.json";
    CHECK(loc.SavePreference(prefPath));
    LocalizationSystem loc2;
    loc2.LoadDirectory(tmpDir);
    CHECK(loc2.LoadPreference(prefPath));
    CHECK(loc2.GetLanguage() == "zh-CN");

    // Lua Locale API 集成验证
    ScriptEngine scripts;
    ScriptContext sctx;
    sctx.localization = &loc;
    sctx.eventBus = &bus;
    REQUIRE(scripts.Initialize(sctx));
    CHECK(scripts.ExecuteString(R"(
        local langs = Locale.get_available_languages()
        assert(#langs == 2)
        Locale.set_language("en-US")
        g_en = Locale.format("hello", { name = "Alex" })
        Locale.set_language("zh-CN")
        g_zh = Locale.format("hello", { name = "Alex" })
    )").ok);
    CHECK(scripts.GetGlobalString("g_en") == "Hello Alex!");
    CHECK(scripts.GetGlobalString("g_zh") == "欢迎光临，Alex！");
    scripts.Shutdown();

    // 偏好保存与 project:// 写路径严格隔离校验（即使工作目录存在同名文件也不劫持）
    const std::string savedRoot = FileSystem::GetProjectRoot();
    const std::string projRootDir = tmpDir + "/sample_proj";
    const std::string cwdCollision = "test_output_cwd_collision_pref.json";
    FileSystem::EnsureDirectory(projRootDir);
    FileSystem::SetProjectRoot(projRootDir);
    REQUIRE(FileSystem::WriteTextFile(cwdCollision, R"({"language":"en-US"})"));

    const std::string projPrefUri = "project://saves/locale_pref.json";
    CHECK(loc.SavePreference(projPrefUri));
    CHECK(FileSystem::Exists(projRootDir + "/saves/locale_pref.json"));
    CHECK(!FileSystem::Exists("saves/locale_pref.json"));

    REQUIRE(FileSystem::WriteTextFile(projRootDir + "/" + cwdCollision, R"({"language":"zh-CN"})"));
    const std::string resolvedProjFile = FileSystem::ResolveAssetPath("project://" + cwdCollision);
    CHECK(resolvedProjFile.find("sample_proj") != std::string::npos);

    std::filesystem::remove(cwdCollision);
    FileSystem::SetProjectRoot(savedRoot);

    std::filesystem::remove_all(tmpDir);
}

TEST_CASE("UiCanvas - 动态 TrueType 中文字体加载、排版度量与 NVRHI GPU 渲染零验证错误") {
    UiCanvas ui;
    const bool loadedCjk = ui.LoadSystemCjkFont("cjk", 26.0f);
    if (!loadedCjk) {
        // 无系统字体环境回退测试，确保接口安全不崩溃
        CHECK(ui.GetDefaultFont().empty());
        return;
    }

    ui.SetDefaultFont("cjk");
    CHECK(ui.GetDefaultFont() == "cjk");

    const Vec2 szZh = ui.MeasureString("简体中文设置面板", 16.0f, "cjk");
    CHECK(szZh.x > 60.0f);
    CHECK(szZh.y == doctest::Approx(16.0f));

    VulkanContext vk;
    VulkanContextConfig vkCfg;
    vkCfg.headless = true;
    vkCfg.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(vk.Initialize(nullptr, vkCfg));

    AssetManager assets;
    SceneRenderer renderer;
    REQUIRE(renderer.Initialize(&vk, &assets, 480, 270));

    World world;
    Entity cam = world.CreateEntity("Cam");
    world.AddComponent<CameraComponent>(cam).isPrimary = true;

    ui.BeginFrame(480.0f, 270.0f);
    ui.DrawRect(Vec2(40.0f, 40.0f), Vec2(320.0f, 100.0f), Vec4(0.15f, 0.16f, 0.20f, 0.92f));
    ui.DrawString("语言设置：简体中文 / 日本語 / English", Vec2(56.0f, 68.0f), 16.0f, Vec4(1.0f, 1.0f, 1.0f, 1.0f), "cjk");
    renderer.RenderScene(world, nullptr, nullptr, nullptr, &ui);

    ImageDataRGBA8 img;
    REQUIRE(renderer.ReadbackOutputRGBA8(img));
    // 验证文字框区域像素非纯单色背景，证明汉字字形确实渲染上屏
    int brightPixels = 0;
    for (int y = 64; y < 94; ++y) {
        for (int x = 52; x < 340; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * img.width + x) * 4;
            if (img.pixels[idx + 0] > 180 && img.pixels[idx + 1] > 180) {
                ++brightPixels;
            }
        }
    }
    CHECK(brightPixels > 40);
    CHECK(vk.GetValidationErrorCount() == 0);

    renderer.Shutdown();
    vk.Shutdown();
}
