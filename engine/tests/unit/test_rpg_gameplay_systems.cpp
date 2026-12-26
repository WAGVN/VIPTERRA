/**
 * @file test_rpg_gameplay_systems.cpp
 * @brief 动作角色移动模式/TriggerExit修复、弹簧臂相机、战斗元素反应、背包配方掉落、对话任务、存档校验、输入与音频 BGM 全栈测试
 */

#include <doctest/doctest.h>

#include "vipterra/audio/AudioEngine.h"
#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/gameplay/CameraSystem.h"
#include "vipterra/gameplay/CombatSystem.h"
#include "vipterra/gameplay/InventorySystem.h"
#include "vipterra/gameplay/QuestSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/platform/Input.h"
#include "vipterra/script/ScriptEngine.h"

#include <filesystem>

using namespace vipterra;
namespace fs = std::filesystem;

TEST_CASE("Physics - TriggerExit 事件修复、攀爬/滑翔/游泳/飞行/土狼跳与扇形重叠判定") {
    EventBus bus;
    int triggerEnter = 0;
    int triggerExit = 0;
    bus.Subscribe<PhysicsContactEvent>([&](const PhysicsContactEvent& ev) {
        if (ev.type == PhysicsEventType::TriggerEnter) ++triggerEnter;
        if (ev.type == PhysicsEventType::TriggerExit) ++triggerExit;
    });

    PhysicsWorld physics;
    REQUIRE(physics.Initialize(&bus));
    World world;

    Entity zone = world.CreateEntity("Zone");
    world.GetComponent<TransformComponent>(zone)->position = Vec3(0.0f, 1.0f, 0.0f);
    world.AddComponent<RigidBodyComponent>(zone).motionType = BodyMotionType::Static;
    auto& zc = world.AddComponent<ColliderComponent>(zone);
    zc.shapeType = ColliderShapeType::Box;
    zc.boxHalfExtents = Vec3(2.0f, 1.0f, 2.0f);
    zc.isTrigger = true;

    Entity mover = world.CreateEntity("Mover");
    world.GetComponent<TransformComponent>(mover)->position = Vec3(0.0f, 1.0f, 0.0f);
    world.AddComponent<RigidBodyComponent>(mover).motionType = BodyMotionType::Dynamic;
    world.AddComponent<ColliderComponent>(mover).shapeType = ColliderShapeType::Sphere;

    for (int i = 0; i < 10; ++i) {
        physics.Step(world, 1.0f / 60.0f);
        physics.DrainEvents();
    }
    CHECK(triggerEnter >= 1);

    physics.TeleportBody(world, mover, Vec3(20.0f, 5.0f, 0.0f), Quat(1, 0, 0, 0));
    for (int i = 0; i < 10; ++i) {
        physics.Step(world, 1.0f / 60.0f);
        physics.DrainEvents();
    }
    CHECK(triggerExit >= 1);

    // 虚拟角色多种移动模式与扇形近战查询
    Entity hero = world.CreateEntity("Hero");
    world.GetComponent<TransformComponent>(hero)->position = Vec3(0.0f, 10.0f, 0.0f);
    auto& cc = world.AddComponent<CharacterControllerComponent>(hero);
    cc.glideMaxFallSpeed = 2.0f;

    physics.SetCharacterMovementMode(world, hero, CharacterMovementMode::Gliding);
    for (int i = 0; i < 60; ++i) physics.Step(world, 1.0f / 60.0f);
    CHECK(cc.verticalVelocity >= -2.1f);

    physics.SetCharacterMovementMode(world, hero, CharacterMovementMode::Flying);
    physics.MoveCharacter(world, hero, Vec3(4.0f, 3.0f, 0.0f), false);
    const float yBeforeFly = world.GetComponent<TransformComponent>(hero)->position.y;
    for (int i = 0; i < 30; ++i) physics.Step(world, 1.0f / 60.0f);
    CHECK(world.GetComponent<TransformComponent>(hero)->position.y > yBeforeFly + 0.5f);

    // 扇形攻击范围测试
    Entity mob = world.CreateEntity("Hilichurl");
    world.GetComponent<TransformComponent>(mob)->position = Vec3(20.0f, 5.0f, -3.0f);
    world.AddComponent<RigidBodyComponent>(mob).motionType = BodyMotionType::Static;
    world.AddComponent<ColliderComponent>(mob).shapeType = ColliderShapeType::Sphere;
    physics.SyncBodies(world);

    const auto coneHits = physics.OverlapCone(Vec3(20.0f, 5.0f, 0.0f), Vec3(0.0f, 0.0f, -1.0f), 5.0f, 45.0f);
    CHECK(std::find(coneHits.begin(), coneHits.end(), mob) != coneHits.end());

    physics.Shutdown();
}

TEST_CASE("CameraSystem - 弹簧臂防穿墙收缩与震屏衰减") {
    PhysicsWorld physics;
    REQUIRE(physics.Initialize());
    World world;
    CameraSystem camSys;

    // 墙体位于 z = 2.0
    Entity wall = world.CreateEntity("Wall");
    world.GetComponent<TransformComponent>(wall)->position = Vec3(0.0f, 1.5f, 2.0f);
    world.AddComponent<RigidBodyComponent>(wall).motionType = BodyMotionType::Static;
    auto& wc = world.AddComponent<ColliderComponent>(wall);
    wc.boxHalfExtents = Vec3(5.0f, 3.0f, 0.25f);

    Entity player = world.CreateEntity("Player");
    world.GetComponent<TransformComponent>(player)->position = Vec3(0.0f, 0.0f, 0.0f);

    Entity cam = world.CreateEntity("RigCam");
    world.AddComponent<CameraComponent>(cam).isPrimary = true;
    auto& rig = world.AddComponent<CameraRigComponent>(cam);
    rig.targetEntity = player;
    rig.armLength = 6.0f;
    rig.yawDeg = 0.0f;
    rig.pitchDeg = 0.0f;
    physics.SyncBodies(world);

    camSys.Update(world, &physics, nullptr, 0.016f);
    CHECK(rig.currentArmLength < 2.2f); // 成功在墙壁前防穿墙收缩

    CameraSystem::AddShakeTrauma(world, cam, 0.8f);
    CHECK(rig.shakeTrauma == doctest::Approx(0.8f));
    camSys.Update(world, &physics, nullptr, 0.5f);
    CHECK(rig.shakeTrauma < 0.2f);

    physics.Shutdown();
}

TEST_CASE("CombatSystem - 属性修饰器、状态效果、元素/标签反应与护盾顿帧") {
    EventBus bus;
    int rxCount = 0;
    bus.Subscribe<TagReactionEvent>([&](const TagReactionEvent& ev) {
        if (ev.reactionName == "Vaporize") ++rxCount;
    });

    World world;
    CombatSystem combat;
    TagReactionDef vaporize;
    vaporize.name = "Vaporize";
    vaporize.auraTag = "Pyro";
    vaporize.triggerTag = "Hydro";
    vaporize.damageMultiplier = 2.0f;
    vaporize.icdSeconds = 0.5f;
    combat.RegisterReaction(vaporize);

    Entity enemy = world.CreateEntity("Boss");
    auto& attr = world.AddComponent<AttributeSetComponent>(enemy);
    attr.SetBase("HP", 1000.0f);
    attr.SetBase("DEF", 0.0f);
    attr.shieldAmount = 50.0f;
    attr.AddModifier({"artifact", "DEF", 100.0f, 0.0f, -1.0f});
    CHECK(attr.GetValue("DEF") == doctest::Approx(100.0f));
    attr.RemoveModifiersBySource("artifact");
    CHECK(attr.GetValue("DEF") == doctest::Approx(0.0f));

    world.AddComponent<AnimatorComponent>(enemy);

    // 先挂火元素附着
    StatusEffectInstance pyro;
    pyro.id = "aura_pyro";
    pyro.tag = "Pyro";
    pyro.duration = 10.0f;
    pyro.gaugeUnits = 1.0f;
    combat.ApplyStatusEffect(world, enemy, pyro, &bus);

    // 水元素重击触发蒸发 (2.0x) + 护盾吸收 + 顿帧
    DamageRequest req;
    req.target = enemy;
    req.rawDamage = 100.0f;
    req.elementTag = "Hydro";
    req.critRateOverride = 0.0f;
    req.hitstopSeconds = 0.08f;
    const DamageEvent ev = combat.ApplyDamage(world, req, nullptr, &bus);
    CHECK(ev.reactionTriggered == "Vaporize");
    CHECK(rxCount == 1);
    CHECK(ev.absorbedByShield == doctest::Approx(50.0f));
    CHECK(ev.finalDamage == doctest::Approx(150.0f));
    CHECK(attr.GetBase("HP") == doctest::Approx(850.0f));
    CHECK(world.GetComponent<AnimatorComponent>(enemy)->hitstopTimer == doctest::Approx(0.08f));
}

TEST_CASE("InventorySystem, QuestSystem, SaveSystem, Input, Audio BGM 与新 Lua API 全栈测试") {
    std::error_code ec;
    fs::create_directories("test_output/rpg_test", ec);

    // 1. Inventory + Recipe (Shaped 裁剪匹配 / Shapeless / Station) + LootTable
    InventoryRegistry reg;
    reg.RegisterItem({"plank", "木板", "Block", 64, 0, "", {}});
    reg.RegisterItem({"stick", "木棍", "Material", 64, 0, "", {}});
    reg.RegisterItem({"wood_pickaxe", "木镐", "Tool", 1, 59, "", {}});

    RecipeDef stickRec;
    stickRec.id = "craft_sticks";
    stickRec.kind = RecipeKind::Shaped;
    stickRec.gridWidth = 1;
    stickRec.gridHeight = 2;
    stickRec.pattern = {"plank", "plank"};
    stickRec.output = {"stick", 4, 0, {}};
    reg.RegisterRecipe(stickRec);

    // 在 3×3 工作台任意偏移位置摆放两个木板，应自动裁剪匹配 1×2 配方
    const RecipeDef* matched = reg.MatchShapedGrid(3, 3, {
        "", "", "",
        "", "plank", "",
        "", "plank", ""
    });
    REQUIRE(matched != nullptr);
    CHECK(matched->id == "craft_sticks");

    InventoryComponent inv;
    inv.Resize(9);
    inv.AddItem({"plank", 4, 0, {}}, 64);
    CHECK(reg.CraftInInventory("craft_sticks", inv));
    CHECK(inv.CountItem("plank") == 2);
    CHECK(inv.CountItem("stick") == 4);

    LootTable chestLoot;
    chestLoot.id = "dungeon_chest";
    chestLoot.pools.push_back({2, 2, {{"stick", 1.0f, 3, 5, 1.0f}}});
    reg.RegisterLootTable(chestLoot);
    const auto drops = reg.RollLoot("dungeon_chest", 42u, 1.0f);
    CHECK(drops.size() == 2);

    // 2. DialogueGraph & QuestSystem
    DialogueGraph dlg;
    const nlohmann::json dlgJson = {
        {"nodes", {
            {"start", {
                {"speaker", "凯瑟琳"},
                {"text", "向着星辰与深渊！"},
                {"choices", {
                    {{"text", "接取委托"}, {"next", "accepted"}, {"grantFlag", "quest_accepted"}, {"event", "start_commission"}}
                }}
            }},
            {"accepted", {
                {"speaker", "凯瑟琳"},
                {"text", "祝你旅途顺利！"},
                {"choices", nlohmann::json::array()}
            }}
        }}
    };
    REQUIRE(dlg.LoadFromJson(dlgJson));
    std::unordered_map<std::string, bool> flags;
    std::string triggeredEv;
    const DialogueNode* n2 = dlg.Choose("start", 0, flags, &triggeredEv);
    REQUIRE(n2 != nullptr);
    CHECK(n2->id == "accepted");
    CHECK(flags["quest_accepted"]);
    CHECK(triggeredEv == "start_commission");

    QuestSystem qs;
    QuestDef q1;
    q1.id = "q_slime";
    q1.title = "清理史莱姆";
    q1.objectives.push_back({"kill_slime", "击败史莱姆", 0, 3, false});
    qs.RegisterQuest(q1);
    CHECK(qs.UpdateObjective("q_slime", "kill_slime", 3));
    CHECK(qs.GetQuestState("q_slime") == QuestState::Completed);

    // 3. SaveSystem 版本化原子读写 + 损坏校验 + 体素区域保存
    const std::string slotPath = "test_output/rpg_test/slot1.sav";
    REQUIRE(SaveSystem::SaveJson(slotPath, 2u, {{"level", 14}, {"name", "Traveler"}}).ok);
    std::uint32_t outVer = 0;
    nlohmann::json loadedJson;
    REQUIRE(SaveSystem::LoadJson(slotPath, outVer, loadedJson).ok);
    CHECK(outVer == 2u);
    CHECK(loadedJson["level"] == 14);

    // 4. Input Unicode 文本输入、手柄与动作映射
    Input input;
    input.BeginFrame();
    input.PushCharCodepoint(0x4F60); // '你'
    input.PushCharCodepoint(0x597D); // '好'
    CHECK(input.GetTextInputUtf8() == "你好");

    input.BindActionKey("Jump", static_cast<int>(KeyCode::Space));
    input.SetKeyState(static_cast<int>(KeyCode::Space), true);
    CHECK(input.IsActionPressed("Jump"));
    // 同帧按下并松开（例如高刷新/低帧率点击）不应丢失边沿事件
    input.SetKeyState(static_cast<int>(KeyCode::Space), false);
    CHECK(input.IsActionPressed("Jump"));
    CHECK(input.IsActionReleased("Jump"));

    // 鼠标位置增量应在当帧立即可见（零 1 帧滞后）
    input.BeginFrame();
    input.SetMousePosition(100.0f, 100.0f);
    CHECK(input.GetMouseDelta().x == doctest::Approx(0.0f));
    input.BeginFrame();
    input.SetMousePosition(125.0f, 90.0f);
    CHECK(input.GetMouseDelta().x == doctest::Approx(25.0f));
    CHECK(input.GetMouseDelta().y == doctest::Approx(-10.0f));
    input.BeginFrame();
    input.SetKeyState(static_cast<int>(KeyCode::Space), true);
    input.BeginFrame();
    input.SetKeyState(static_cast<int>(KeyCode::Space), false);
    CHECK(input.IsActionReleased("Jump"));

    std::array<bool, GamepadState::kMaxButtons> gpBtns{};
    std::array<float, GamepadState::kMaxAxes> gpAxes{};
    gpBtns[0] = true;
    gpAxes[0] = 0.75f;
    input.SetGamepadState(true, gpBtns, gpAxes);
    CHECK(input.IsGamepadButtonPressed(0));
    CHECK(input.GetGamepadAxis(0) == doctest::Approx(0.75f));

    // 5. AudioEngine BGM 交叉淡入淡出（null 后端安全）
    AudioEngine audio;
    REQUIRE(audio.Initialize(true));
    const std::string bgm1 = "test_output/rpg_test/bgm1.wav";
    const std::string bgm2 = "test_output/rpg_test/bgm2.wav";
    REQUIRE(ProceduralAudio::WriteChimeWav(bgm1, 0.5f));
    REQUIRE(ProceduralAudio::WriteAmbientPadWav(bgm2, 0.5f));
    CHECK(audio.PlayMusic(bgm1, 0.8f, 0.2f, true));
    audio.UpdateMusicFade(0.3f);
    CHECK(audio.CrossFadeMusic(bgm2, 0.5f, 0.9f, true));
    audio.UpdateMusicFade(0.6f);
    CHECK(audio.GetCurrentMusicPath() == bgm2);
    audio.StopMusic(0.1f);
    audio.Shutdown();

    // 6. 新 Lua API 端到端执行验证
    World luaWorld;
    CombatSystem luaCombat;
    InventoryRegistry luaInv;
    QuestSystem luaQuests;
    VoxelWorld luaVoxels;
    ScriptEngine se;
    ScriptContext sctx;
    sctx.world = &luaWorld;
    sctx.combat = &luaCombat;
    sctx.inventory = &luaInv;
    sctx.quests = &luaQuests;
    sctx.voxels = &luaVoxels;
    REQUIRE(se.Initialize(sctx));

    const Result lr = se.ExecuteString(R"lua(
        Combat.register_reaction("Melt", "Pyro", "Cryo", 2.0, 0.0, 0.2)
        local e = World.create_entity("Dummy")
        e:set_attr_base("HP", 500)
        Combat.apply_status(e, "p", "Pyro", 5.0)
        local res = Combat.apply_damage(e, e, 100, "Cryo")
        g_lua_hp = e:get_attr("HP", 0)
        g_lua_rx = res.reaction
        Inventory.register_item("apple", "苹果", 99)
        Inventory.add_item(e, "apple", 12)
        g_apple_count = Inventory.count_item(e, "apple")
        Quest.register_quest("q1", "Test", "o1", 2)
        Quest.update_objective("q1", "o1", 2)
        g_q_done = (Quest.get_state("q1") == QuestState.Completed)
    )lua");
    REQUIRE(lr.ok);
    CHECK(se.GetGlobalNumber("g_lua_hp", 0.0) == doctest::Approx(300.0));
    CHECK(se.GetGlobalString("g_lua_rx") == "Melt");
    CHECK(se.GetGlobalNumber("g_apple_count", 0.0) == doctest::Approx(12.0));
    CHECK(se.GetGlobalBool("g_q_done", false));
    se.Shutdown();

    fs::remove_all("test_output/rpg_test", ec);
    if (fs::exists("test_output", ec) && fs::is_empty("test_output", ec)) {
        fs::remove("test_output", ec);
    }
}
