/**
 * @file test_embedded_bundle.cpp
 * @brief 单文件发布包单元测试（打包、索引校验、释放、幂等更新、损坏检测与独立路径隔离）
 */

#include <doctest/doctest.h>

#include "vipterra/core/FileSystem.h"
#include "vipterra/runtime/EmbeddedGameBundle.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

using namespace vipterra;
namespace fs = std::filesystem;

namespace {

fs::path PrepareFixtureProject(const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path project = root / "project";
    fs::create_directories(project / "assets/scripts", ec);
    fs::create_directories(project / "assets/scenes", ec);
    REQUIRE(FileSystem::WriteTextFile(
        (project / "project.vipproj").u8string(),
        "{\n"
        "  \"format\": \"vipterra.project\",\n"
        "  \"name\": \"Fixture Craft\",\n"
        "  \"version\": \"9.8.7\",\n"
        "  \"entryScene\": \"assets/scenes/main.vscene\",\n"
        "  \"windowWidth\": 1280,\n"
        "  \"windowHeight\": 720\n"
        "}\n"
    ));
    REQUIRE(FileSystem::WriteTextFile(
        (project / "assets/scripts/hello.lua").u8string(),
        "-- 单文件发布包测试脚本\nreturn { answer = 42 }\n"
    ));
    REQUIRE(FileSystem::WriteTextFile(
        (project / "assets/scenes/main.vscene").u8string(),
        "{\"format\":\"vipterra.scene\",\"version\":1,\"entities\":[]}\n"
    ));
    return project;
}

EmbeddedPackageOptions MakeFixtureOptions(const fs::path& root, const fs::path& project) {
    EmbeddedPackageOptions options;
    options.runtimeBinaryPath = EmbeddedGameBundle::GetSelfExecutablePath();
    options.projectDir = project.u8string();
    options.engineDir = std::string(VIPTERRA_ENGINE_DIR);
    options.outputExecutable = (root / "FixtureCraft.exe").u8string();
    options.gameName = "FixtureCraft";
    options.gameVersion = "9.8.7-test";
    return options;
}

} // namespace

TEST_CASE("EmbeddedGameBundle - 打包、校验、释放、幂等与存档保留") {
    const fs::path root = fs::u8path("test_output/embedded_bundle_unit");
    const fs::path project = PrepareFixtureProject(root);
    const EmbeddedPackageOptions options = MakeFixtureOptions(root, project);

    REQUIRE(FileSystem::Exists(options.runtimeBinaryPath));
    CHECK_FALSE(EmbeddedGameBundle::HasEmbeddedFooter(options.runtimeBinaryPath));

    const Result packed = EmbeddedGameBundle::Pack(options);
    INFO(packed.message);
    REQUIRE(packed.ok);
    CHECK(EmbeddedGameBundle::HasEmbeddedFooter(options.outputExecutable));

    EmbeddedPackageInfo info;
    const Result inspected = EmbeddedGameBundle::InspectExecutable(options.outputExecutable, info);
    INFO(inspected.message);
    REQUIRE(inspected.ok);
    CHECK(info.gameName == "FixtureCraft");
    CHECK(info.gameVersion == "9.8.7-test");
    CHECK(info.projectFile == "game.vipproj");
    CHECK(info.entryScene == "assets/scenes/main.vscene");
    CHECK(info.packageId.size() == 16);
    CHECK(info.files.size() >= 30); // 游戏资源 + 引擎着色器

    bool hasHello = false;
    bool hasShader = false;
    bool hasSaves = false;
    std::uint64_t payloadBytes = 0;
    for (const auto& file : info.files) {
        payloadBytes += file.size;
        if (file.path == "assets/scripts/hello.lua") hasHello = true;
        if (file.path == "engine/shaders/pbr_forward.frag") hasShader = true;
        if (file.path.rfind("saves/", 0) == 0) hasSaves = true;
    }
    CHECK(hasHello);
    CHECK(hasShader);
    CHECK_FALSE(hasSaves); // 发布包绝不携带开发机存档

    const fs::path destination = root / "userdata";
    EmbeddedPackageInfo extractedInfo;
    EmbeddedExtractionReport report;
    const Result firstExtract = EmbeddedGameBundle::ExtractExecutable(
        options.outputExecutable, destination.u8string(), &extractedInfo, &report
    );
    INFO(firstExtract.message);
    REQUIRE(firstExtract.ok);
    CHECK(report.totalFiles == info.files.size());
    CHECK(report.writtenFiles == info.files.size());
    CHECK(report.skippedFiles == 0);
    CHECK(report.totalBytes == payloadBytes);
    CHECK(report.writtenBytes == payloadBytes);
    CHECK(extractedInfo.packageId == info.packageId);

    std::string scriptText;
    REQUIRE(FileSystem::ReadTextFile((destination / "assets/scripts/hello.lua").u8string(), scriptText));
    CHECK(scriptText.find("answer = 42") != std::string::npos);
    CHECK(FileSystem::Exists((destination / "engine/shaders/pbr_forward.frag").u8string()));
    CHECK(FileSystem::Exists((destination / ".vipterra_package.json").u8string()));

    // 玩家存档位于同一目录；重复启动只做校验，不覆盖玩家数据
    const fs::path playerSave = destination / "saves/world_chunks/player_test.vchk";
    REQUIRE(FileSystem::WriteTextFile(playerSave.u8string(), "player-owned-save-data"));
    report = {};
    const Result secondExtract = EmbeddedGameBundle::ExtractExecutable(
        options.outputExecutable, destination.u8string(), nullptr, &report
    );
    REQUIRE(secondExtract.ok);
    CHECK(report.writtenFiles == 0);
    CHECK(report.skippedFiles == info.files.size());
    CHECK(FileSystem::Exists(playerSave.u8string()));

    // 随包资源被改动后，下一次启动按内容校验自动修复且仍然保留存档
    REQUIRE(FileSystem::WriteTextFile((destination / "assets/scripts/hello.lua").u8string(), "tampered"));
    report = {};
    const Result repairExtract = EmbeddedGameBundle::ExtractExecutable(
        options.outputExecutable, destination.u8string(), nullptr, &report
    );
    REQUIRE(repairExtract.ok);
    CHECK(report.writtenFiles == 1);
    CHECK(report.skippedFiles == info.files.size() - 1);
    REQUIRE(FileSystem::ReadTextFile((destination / "assets/scripts/hello.lua").u8string(), scriptText));
    CHECK(scriptText.find("answer = 42") != std::string::npos);
    CHECK(FileSystem::Exists(playerSave.u8string()));

    // 对加载器已加载的包再次打包必须拒绝，避免叠加尾标
    EmbeddedPackageOptions nested = options;
    nested.runtimeBinaryPath = options.outputExecutable;
    nested.outputExecutable = (root / "NestedCraft.exe").u8string();
    CHECK_FALSE(EmbeddedGameBundle::Pack(nested).ok);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST_CASE("EmbeddedGameBundle - 索引损坏、非法路径与缺失清单均被安全拒绝") {
    const fs::path root = fs::u8path("test_output/embedded_bundle_corrupt");
    const fs::path project = PrepareFixtureProject(root);
    const EmbeddedPackageOptions options = MakeFixtureOptions(root, project);
    const Result packed = EmbeddedGameBundle::Pack(options);
    INFO(packed.message);
    REQUIRE(packed.ok);

    EmbeddedPackageInfo info;
    REQUIRE(EmbeddedGameBundle::InspectExecutable(options.outputExecutable, info).ok);
    const fs::path corrupt = root / "CorruptCraft.exe";
    std::error_code ec;
    fs::copy_file(fs::u8path(options.outputExecutable), corrupt, fs::copy_options::overwrite_existing, ec);
    REQUIRE_FALSE(ec);

    // 改动索引中的一个字节：尾标仍在，但索引校验必须失败且不产生输出目录
    {
        std::fstream stream(corrupt, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(stream.is_open());
        stream.seekg(static_cast<std::streamoff>(info.indexOffset + 3), std::ios::beg);
        char byte = 0;
        stream.read(&byte, 1);
        REQUIRE(stream.good());
        byte = static_cast<char>(byte ^ 0x5A);
        stream.seekp(static_cast<std::streamoff>(info.indexOffset + 3), std::ios::beg);
        stream.write(&byte, 1);
        stream.flush();
        REQUIRE(stream.good());
    }
    CHECK(EmbeddedGameBundle::HasEmbeddedFooter(corrupt.u8string()));
    EmbeddedPackageInfo brokenInfo;
    const Result broken = EmbeddedGameBundle::InspectExecutable(corrupt.u8string(), brokenInfo);
    CHECK_FALSE(broken.ok);
    const fs::path shouldNotExist = root / "must_not_extract";
    CHECK_FALSE(EmbeddedGameBundle::ExtractExecutable(corrupt.u8string(), shouldNotExist.u8string()).ok);
    CHECK_FALSE(FileSystem::Exists(shouldNotExist.u8string()));

    // 未追加发布包的普通运行时不会被误判为发布包
    EmbeddedPackageOptions missingProject = options;
    missingProject.projectDir = (root / "missing_project").u8string();
    missingProject.outputExecutable = (root / "Missing.exe").u8string();
    CHECK_FALSE(EmbeddedGameBundle::Pack(missingProject).ok);
    CHECK_FALSE(FileSystem::Exists(missingProject.outputExecutable));

    // 非法/危险游戏名被规范成单级安全目录
    CHECK(EmbeddedGameBundle::SanitizeGameName("../CON").find('/') == std::string::npos);
    CHECK(EmbeddedGameBundle::SanitizeGameName("../CON").find('\\') == std::string::npos);
    CHECK(EmbeddedGameBundle::SanitizeGameName("").size() > 0);
    CHECK(EmbeddedGameBundle::SanitizeGameName("   ...   ").size() > 0);
    CHECK_NE(EmbeddedGameBundle::SanitizeGameName("CON"), "CON");
    CHECK(EmbeddedGameBundle::SanitizeGameName("MiniCraft") == "MiniCraft");

    fs::remove_all(root, ec);
}

TEST_CASE("FileSystem - standalone mode 只从显式根目录解析资源") {
    const std::string oldProject = FileSystem::GetProjectRoot();
    const std::string oldEngine = FileSystem::GetEngineRoot();
    const bool oldStandalone = FileSystem::IsStandaloneMode();
    const fs::path root = fs::u8path("test_output/embedded_bundle_isolated");
    std::error_code ec;
    fs::remove_all(root, ec);

    FileSystem::SetStandaloneMode(false);
    FileSystem::SetProjectRoot((root / "project").u8string());
    FileSystem::SetEngineRoot((root / "project/engine").u8string());
    FileSystem::SetStandaloneMode(true);

    const std::string asset = FileSystem::NormalizePath(FileSystem::ResolveAssetPath("assets/not_there.lua"));
    const std::string shader = FileSystem::NormalizePath(FileSystem::ResolveAssetPath("engine://shaders/not_there.vert"));
    CHECK(asset.find("embedded_bundle_isolated/project/assets/not_there.lua") != std::string::npos);
    CHECK(asset.find("games/MiniCraft") == std::string::npos);
    CHECK(shader.find("embedded_bundle_isolated/project/engine/shaders/not_there.vert") != std::string::npos);
    CHECK(shader.find("VIPTERRA/engine") == std::string::npos);
    CHECK(FileSystem::IsStandaloneMode());

    FileSystem::SetStandaloneMode(oldStandalone);
    FileSystem::SetProjectRoot(oldProject);
    FileSystem::SetEngineRoot(oldEngine);
    fs::remove_all(root, ec);
}
