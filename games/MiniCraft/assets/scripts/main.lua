-- =============================================================================
-- MiniCraft - VIPTERRA 复刻我的世界早期版本主脚本
-- 包含：多生物群系起伏地形、冰川雪原、火山岩浆池、真实光影水体、昼夜与四季轮转、
--       雨雪天气、剑/弓/镐/方片/火把/桶/食物/植物树苗全功能、憨态测试猪 AI、纯 MC 像素风 UI
-- =============================================================================

local M = {}

local Vec2, Vec3, Vec4 = Math.vec2, Math.vec3, Math.vec4

local TEX_ATLAS = "project://assets/textures/mc_atlas.png"
local TEX_NORMAL = "project://assets/textures/mc_atlas_normal.png"
local TEX_PIG = "project://assets/textures/pig_face.png"
local TEX_ICONS = "project://assets/ui/mc_icons.png"

-- 方块 ID 常量（兼容并扩展 VoxelWorld）
local B = {
    AIR = 0, GRASS = 1, DIRT = 2, STONE = 3, COBBLE = 4, OAK_LOG = 5,
    OAK_LEAVES = 6, SAND = 7, WATER = 8, GLASS = 9, COAL_ORE = 10, IRON_ORE = 11,
    GLOWSTONE = 12, LAVA = 13, OBSIDIAN = 14, PLANKS = 15, SLAB = 16, STAIR = 17,
    TORCH = 18, TALL_GRASS = 19, FENCE = 20, SNOW_LAYER = 24,
    RED_FLOWER = 25, YELLOW_FLOWER = 26, GLACIER_ICE = 27, BLUE_ICE = 28,
    SNOW_BLOCK = 29, OAK_SAPLING = 30, SPRUCE_LEAVES = 31, BEDROCK = 32, SNOW_GRASS = 33
}

-- 物品库：每个类型皆有真实可用玩法
local ITEMS = {
    iron_sword    = { name = "Iron Sword",     cat = "weapon",  icon = 0,  maxStack = 1,  dmg = 5 },
    bow           = { name = "Hunter Bow",     cat = "bow",     icon = 1,  maxStack = 1 },
    iron_pickaxe  = { name = "Iron Pickaxe",   cat = "tool",    icon = 4,  maxStack = 1,  mineSpeed = 3.6 },
    cobblestone   = { name = "Cobblestone",    cat = "block",   icon = 5,  maxStack = 64, block = B.COBBLE },
    oak_planks    = { name = "Oak Planks",     cat = "block",   icon = 6,  maxStack = 64, block = B.PLANKS },
    oak_log       = { name = "Oak Log",        cat = "block",   icon = 14, maxStack = 64, block = B.OAK_LOG },
    dirt          = { name = "Dirt",           cat = "block",   icon = 24, maxStack = 64, block = B.DIRT },
    stone         = { name = "Stone",          cat = "block",   icon = 25, maxStack = 64, block = B.STONE },
    sand          = { name = "Sand",           cat = "block",   icon = 26, maxStack = 64, block = B.SAND },
    glass         = { name = "Glass",          cat = "block",   icon = 27, maxStack = 64, block = B.GLASS },
    glacier_ice   = { name = "Glacier Ice",    cat = "block",   icon = 15, maxStack = 64, block = B.GLACIER_ICE },
    snow_block    = { name = "Snow Block",     cat = "block",   icon = 28, maxStack = 64, block = B.SNOW_BLOCK },
    torch         = { name = "Torch",          cat = "light",   icon = 7,  maxStack = 64, block = B.TORCH },
    water_bucket  = { name = "Water Bucket",   cat = "fluid",   icon = 9,  maxStack = 1,  fluid = B.WATER },
    lava_bucket   = { name = "Lava Bucket",    cat = "fluid",   icon = 10, maxStack = 1,  fluid = B.LAVA },
    bucket        = { name = "Empty Bucket",   cat = "bucket",  icon = 8,  maxStack = 16 },
    porkchop      = { name = "Cooked Pork",    cat = "food",    icon = 11, maxStack = 64, heal = 4, food = 6 },
    red_flower    = { name = "Red Rose",       cat = "plant",   icon = 12, maxStack = 64, block = B.RED_FLOWER },
    yellow_flower = { name = "Dandelion",      cat = "plant",   icon = 29, maxStack = 64, block = B.YELLOW_FLOWER },
    oak_sapling   = { name = "Oak Sapling",    cat = "sapling", icon = 13, maxStack = 64, block = B.OAK_SAPLING },
    coal          = { name = "Coal",           cat = "mat",     icon = 30, maxStack = 64 },
    iron_ore      = { name = "Iron Ore",       cat = "block",   icon = 31, maxStack = 64, block = B.IRON_ORE },
    arrow         = { name = "Arrow",          cat = "ammo",    icon = 3,  maxStack = 64 }
}

local BLOCK_TO_ITEM = {
    [B.GRASS] = "dirt", [B.DIRT] = "dirt", [B.STONE] = "cobblestone", [B.COBBLE] = "cobblestone",
    [B.OAK_LOG] = "oak_log", [B.SAND] = "sand", [B.GLASS] = "glass",
    [B.COAL_ORE] = "coal", [B.IRON_ORE] = "iron_ore", [B.PLANKS] = "oak_planks",
    [B.TORCH] = "torch", [B.RED_FLOWER] = "red_flower", [B.YELLOW_FLOWER] = "yellow_flower",
    [B.GLACIER_ICE] = "glacier_ice", [B.BLUE_ICE] = "glacier_ice",
    [B.SNOW_BLOCK] = "snow_block", [B.SNOW_GRASS] = "dirt", [B.OAK_SAPLING] = "oak_sapling",
    [B.OBSIDIAN] = "cobblestone", [B.GLOWSTONE] = "torch"
}

local SEASONS = {
    {
        name = "SPRING", grass = Vec3(0.46, 0.94, 0.34), leaves = Vec3(0.44, 0.90, 0.38),
        fogTint = Vec3(0.66, 0.80, 0.95), snowMode = false
    },
    {
        name = "SUMMER", grass = Vec3(0.32, 0.84, 0.24), leaves = Vec3(0.28, 0.76, 0.26),
        fogTint = Vec3(0.60, 0.78, 0.92), snowMode = false
    },
    {
        name = "AUTUMN", grass = Vec3(0.92, 0.68, 0.24), leaves = Vec3(0.96, 0.48, 0.16),
        fogTint = Vec3(0.84, 0.72, 0.56), snowMode = false
    },
    {
        name = "WINTER", grass = Vec3(0.76, 0.88, 0.94), leaves = Vec3(0.86, 0.93, 1.00),
        fogTint = Vec3(0.76, 0.84, 0.94), snowMode = true
    }
}

-- 运行时状态
local S = {
    player = nil, cam = nil, sun = nil, env = nil,
    torchLight = nil, lavaLight = nil,
    rainEmitter = nil, snowEmitter = nil, emberEmitter = nil, fxEmitter = nil,
    yawDeg = -10.0, pitchDeg = -8.0,
    hp = 20, maxHp = 20, hunger = 20, maxHunger = 20,
    dayCount = 1, timeOfDay = 0.12, seasonIdx = 1, isRaining = false,
    invOpen = false, settingsOpen = false, heldCursor = nil, selectedSlot = 1,
    slots = {},
    swingTimer = 0.0, swingDuration = 0.24, bowCharging = false, bowCharge = 0.0,
    mineTarget = nil, mineProgress = 0.0,
    hurtFlash = 0.0, noticeText = "",
    noticeTimer = 6.0,
    stepTimer = 0.0, hungerTimer = 0.0, lavaTickTimer = 0.0, fluidTickTimer = 0.0, simFrame = 0,
    isSprinting = false, lastWPressTime = -10.0,
    isCrouching = false, isFlying = false, lastSpacePressTime = -10.0, eyeHeight = 1.56,
    pigs = {}, pigHerdChecked = {}, pigSpawnTimer = 0.0,
    arrows = {}, saplings = {}, droppedItems = {}, heldParts = {}, heldType = "", slashTrail = nil,
    captureDir = nil, captureDone = {}
}

local function clamp(v, lo, hi) return v < lo and lo or (v > hi and hi or v) end
local function lerp(a, b, t) return a + (b - a) * t end
local function lerpVec3(a, b, t) return Vec3(lerp(a.x, b.x, t), lerp(a.y, b.y, t), lerp(a.z, b.z, t)) end
local function sfx(name, vol) Audio.play_oneshot("project://assets/audio/" .. name .. ".wav", vol or 0.75) end
local function tr(key) return Locale.tr(key) end
local function trf(key, args) return Locale.format(key, args) end
local function seasonLabel(season) return tr("season." .. string.lower(season.name)) end
local function biomeLabel(biome) return tr("biome." .. string.lower(biome)) end
local function itemLabel(itemId) return tr("item." .. itemId) end

local NUM_KEYS = { Key.Num1, Key.Num2, Key.Num3, Key.Num4, Key.Num5, Key.Num6, Key.Num7, Key.Num8, Key.Num9 }
local PIG_PINK_COL = Vec4(0.90, 0.39, 0.44, 1.0)
local PIG_HURT_COL = Vec4(1.0, 0.25, 0.25, 1.0)
local MC_COL = {
    slotBg = Vec4(0.18, 0.18, 0.20, 0.88),
    slotBgHover = Vec4(0.38, 0.38, 0.42, 0.92),
    slotLight = Vec4(0.08, 0.08, 0.09, 0.95),
    slotDark = Vec4(0.55, 0.55, 0.58, 0.95),
    slotSelect = Vec4(0.95, 0.95, 0.98, 1.0),
    barBg = Vec4(0.14, 0.14, 0.16, 0.86),
    barLight = Vec4(0.58, 0.58, 0.62, 0.9),
    barDark = Vec4(0.06, 0.06, 0.08, 0.95),
    hudBg = Vec4(0.10, 0.11, 0.13, 0.78),
    hudLight = Vec4(0.45, 0.48, 0.52, 0.85),
    hudDark = Vec4(0.05, 0.05, 0.06, 0.9),
    textWhite = Vec4(1.0, 1.0, 1.0, 1.0),
    textShadow = Vec4(0.05, 0.05, 0.05, 1.0),
}

local function measureCached(txt, sz)
    S.hudTwCache = S.hudTwCache or {}
    local key = txt .. "#" .. sz
    local w = S.hudTwCache[key]
    if not w then
        w = UI.measure_text(txt, sz).x
        S.hudTwCache[key] = w
    end
    return w
end

local function applyLanguage(code, persist)
    if not Locale.set_language(code) then return false end
    S.hudTwCache = {}
    local info = Locale.get_language_info(code)
    if info and info.font_id and info.font_id ~= "" then
        UI.set_default_font(info.font_id)
    end
    if persist and (not S.captureDir or S.captureDir == "") then
        Locale.save_preference("project://saves/locale_pref.json")
    end
    return true
end

local function addItem(id, count)
    count = count or 1
    local def = ITEMS[id]
    if not def then return false end
    local maxS = def.maxStack or 64
    if maxS > 1 then
        for i = 1, 27 do
            local sl = S.slots[i]
            if sl and sl.id == id and sl.count < maxS then
                local add = math.min(count, maxS - sl.count)
                sl.count = sl.count + add
                count = count - add
                if count <= 0 then return true end
            end
        end
    end
    for i = 1, 27 do
        if not S.slots[i] then
            local add = math.min(count, maxS)
            S.slots[i] = { id = id, count = add }
            count = count - add
            if count <= 0 then return true end
        end
    end
    return false
end

local function canAddItem(id)
    local def = ITEMS[id]
    if not def then return false end
    local maxS = def.maxStack or 64
    for i = 1, 27 do
        local sl = S.slots[i]
        if not sl then return true end
        if maxS > 1 and sl.id == id and sl.count < maxS then return true end
    end
    return false
end

local function consumeItem(slotIdx, amount)
    local sl = S.slots[slotIdx]
    if not sl then return false end
    sl.count = sl.count - (amount or 1)
    if sl.count <= 0 then S.slots[slotIdx] = nil end
    return true
end

local function findAndConsumeItemId(id, amount)
    amount = amount or 1
    local total = 0
    for i = 1, 27 do
        if S.slots[i] and S.slots[i].id == id then total = total + S.slots[i].count end
    end
    if total < amount then return false end
    for i = 1, 27 do
        local sl = S.slots[i]
        if sl and sl.id == id then
            local take = math.min(amount, sl.count)
            sl.count = sl.count - take
            amount = amount - take
            if sl.count <= 0 then S.slots[i] = nil end
            if amount <= 0 then return true end
        end
    end
    return true
end

local function countItemId(id)
    local c = 0
    for i = 1, 27 do
        if S.slots[i] and S.slots[i].id == id then c = c + S.slots[i].count end
    end
    return c
end

local function setNotice(msg, sec)
    S.noticeText = msg
    S.noticeTimer = sec or 2.8
end

local function getLookDirection()
    local yr = math.rad(S.yawDeg)
    local pr = math.rad(S.pitchDeg)
    return Vec3(-math.sin(yr) * math.cos(pr), math.sin(pr), -math.cos(yr) * math.cos(pr)):normalize()
end

-- =============================================================================
-- 1. 方块与纹理图集注册
-- =============================================================================
local function setupBlocks()
    Voxel.register_block(B.GRASS, {
        name = "Grass", solid = true, opaque = true, hardness = 0.6,
        tiles = {1, 1, 0, 2, 1, 1}
    })
    Voxel.register_block(B.DIRT, { name = "Dirt", solid = true, opaque = true, hardness = 0.5, tiles = {2,2,2,2,2,2} })
    Voxel.register_block(B.STONE, { name = "Stone", solid = true, opaque = true, hardness = 1.6, tiles = {3,3,3,3,3,3} })
    Voxel.register_block(B.COBBLE, { name = "Cobblestone", solid = true, opaque = true, hardness = 2.0, tiles = {4,4,4,4,4,4} })
    Voxel.register_block(B.OAK_LOG, { name = "OakLog", solid = true, opaque = true, hardness = 1.8, tiles = {6,6,5,5,6,6} })
    Voxel.register_block(B.OAK_LEAVES, {
        name = "OakLeaves", solid = true, opaque = false, cutout = true, light_opacity = 1,
        hardness = 0.2, tiles = {7,7,7,7,7,7}, tint_by_biome = true
    })
    Voxel.register_block(B.SAND, { name = "Sand", solid = true, opaque = true, hardness = 0.5, tiles = {8,8,8,8,8,8} })
    Voxel.register_block(B.WATER, {
        name = "Water", solid = false, opaque = false, liquid = true, is_fluid = true,
        viscosity = 1, light_opacity = 2, hardness = 100.0, tiles = {9,9,9,9,9,9},
        tint = Vec4(0.38, 0.72, 1.0, 0.80)
    })
    Voxel.register_block(B.GLASS, { name = "Glass", solid = true, opaque = false, cutout = true, light_opacity = 0, hardness = 0.3, tiles = {10,10,10,10,10,10} })
    Voxel.register_block(B.COAL_ORE, { name = "CoalOre", solid = true, opaque = true, hardness = 2.5, tiles = {11,11,11,11,11,11} })
    Voxel.register_block(B.IRON_ORE, { name = "IronOre", solid = true, opaque = true, hardness = 2.8, tiles = {12,12,12,12,12,12} })
    Voxel.register_block(B.GLOWSTONE, { name = "Glowstone", solid = true, opaque = true, emission = 15, hardness = 0.4, tiles = {13,13,13,13,13,13} })
    Voxel.register_block(B.LAVA, {
        name = "Lava", solid = false, opaque = false, liquid = true, is_fluid = true,
        viscosity = 2, emission = 15, light_opacity = 0, hardness = 100.0, tiles = {14,14,14,14,14,14}
    })
    Voxel.register_block(B.OBSIDIAN, { name = "Obsidian", solid = true, opaque = true, hardness = 8.0, tiles = {15,15,15,15,15,15} })
    Voxel.register_block(B.PLANKS, { name = "OakPlanks", solid = true, opaque = true, hardness = 1.6, tiles = {16,16,16,16,16,16} })
    Voxel.register_block(B.TORCH, {
        name = "Torch", solid = false, opaque = false, cutout = true, emission = 14,
        light_opacity = 0, hardness = 0.05, shape = 4, tiles = {20,20,20,20,20,20}
    })
    Voxel.register_block(B.TALL_GRASS, {
        name = "TallGrass", solid = false, opaque = false, cutout = true,
        light_opacity = 0, hardness = 0.05, shape = 1, tiles = {23,23,23,23,23,23}, tint_by_biome = true
    })
    Voxel.register_block(B.SNOW_LAYER, {
        name = "SnowLayer", solid = false, opaque = false, light_opacity = 0,
        hardness = 0.1, shape = 5, tiles = {19,19,19,19,19,19}
    })
    Voxel.register_block(B.RED_FLOWER, {
        name = "RedRose", solid = false, opaque = false, cutout = true,
        light_opacity = 0, hardness = 0.05, shape = 1, tiles = {21,21,21,21,21,21}
    })
    Voxel.register_block(B.YELLOW_FLOWER, {
        name = "Dandelion", solid = false, opaque = false, cutout = true,
        light_opacity = 0, hardness = 0.05, shape = 1, tiles = {22,22,22,22,22,22}
    })
    Voxel.register_block(B.GLACIER_ICE, {
        name = "GlacierIce", solid = true, opaque = false, cutout = true,
        light_opacity = 1, hardness = 0.8, tiles = {17,17,17,17,17,17}
    })
    Voxel.register_block(B.BLUE_ICE, {
        name = "BlueIce", solid = true, opaque = true, hardness = 1.4, tiles = {18,18,18,18,18,18}
    })
    Voxel.register_block(B.SNOW_BLOCK, {
        name = "SnowBlock", solid = true, opaque = true, hardness = 0.4, tiles = {19,19,19,19,19,19}
    })
    Voxel.register_block(B.OAK_SAPLING, {
        name = "OakSapling", solid = false, opaque = false, cutout = true,
        light_opacity = 0, hardness = 0.05, shape = 1, tiles = {24,24,24,24,24,24}
    })
    Voxel.register_block(B.SPRUCE_LEAVES, {
        name = "SpruceLeaves", solid = true, opaque = false, cutout = true,
        light_opacity = 1, hardness = 0.2, tiles = {25,25,25,25,25,25}
    })
    Voxel.register_block(B.BEDROCK, {
        name = "Bedrock", solid = true, opaque = true, hardness = 999.0, tiles = {26,26,26,26,26,26}
    })
    Voxel.register_block(B.SNOW_GRASS, {
        name = "SnowGrass", solid = true, opaque = true, hardness = 0.6, tiles = {27,27,19,2,27,27}
    })

    Voxel.configure_atlas(TEX_ATLAS, 8, 4)
    Voxel.set_atlas_pbr(TEX_NORMAL, 0.86, 0.82)
    Voxel.set_realistic_water(true)
end

-- =============================================================================
-- 2. 生成橡树 / 云杉树 / 多生物群系体素世界（丘陵、湖泊、冰川、火山熔岩、花草）
-- =============================================================================
local function placeOakTree(wx, wy, wz)
    for y = 1, 4 do Voxel.set_block(wx, wy + y, wz, B.OAK_LOG) end
    for dy = 3, 5 do
        local r = (dy == 5) and 1 or 2
        for dz = -r, r do
            for dx = -r, r do
                if not (dx == 0 and dz == 0 and dy <= 4) then
                    if not (math.abs(dx) == 2 and math.abs(dz) == 2 and dy == 4) then
                        if Voxel.get_block(wx + dx, wy + dy, wz + dz) == B.AIR then
                            Voxel.set_block(wx + dx, wy + dy, wz + dz, B.OAK_LEAVES)
                        end
                    end
                end
            end
        end
    end
end

local function placeSpruceTree(wx, wy, wz)
    for y = 1, 6 do Voxel.set_block(wx, wy + y, wz, B.OAK_LOG) end
    local radii = { [3]=2, [4]=1, [5]=2, [6]=1, [7]=0 }
    for dy = 3, 7 do
        local r = radii[dy]
        for dz = -r, r do
            for dx = -r, r do
                if not (dx == 0 and dz == 0 and dy <= 6) and (math.abs(dx) + math.abs(dz) <= r + 1) then
                    if Voxel.get_block(wx + dx, wy + dy, wz + dz) == B.AIR then
                        Voxel.set_block(wx + dx, wy + dy, wz + dz, B.SPRUCE_LEAVES)
                    end
                end
            end
        end
    end
end

local function getBiomeAt(wx, wz)
    local lavaDistSq = (wx - 13) * (wx - 13) + (wz + 1) * (wz + 1)
    if lavaDistSq <= 64 then return "VOLCANO" end
    local topY = Voxel.get_top_solid(wx, wz)
    if topY < 35 and Voxel.get_block(wx, 36, wz) == B.WATER then return "OCEAN" end
    if topY >= 64 then return "MOUNTAIN" end
    if wz < -18 or (wz < -12 and wx > 6) then return "GLACIER" end
    if Noise.fbm2d(wx * 0.04, wz * 0.04, 2, 2.0, 0.5, 42) > 0.15 then return "FOREST" end
    return "PLAINS"
end

local function buildWorldTerrain()
    Voxel.clear()
    Voxel.set_persistence_dir("project://saves/world_chunks")
    Voxel.set_terrain_profile({
        sea_level = 36, base_height = 40.0, hill_amp = 14.0, ridge_amp = 48.0, glacier_start_z = -18.0,
        spawn_clear_x = 0, spawn_clear_z = 12, spawn_clear_y = 41, spawn_clear_radius = 3,
        bedrock = B.BEDROCK, stone = B.STONE, dirt = B.DIRT, grass = B.GRASS, sand = B.SAND,
        water = B.WATER, lava = B.LAVA, obsidian = B.OBSIDIAN, coal_ore = B.COAL_ORE, iron_ore = B.IRON_ORE,
        oak_log = B.OAK_LOG, oak_leaves = B.OAK_LEAVES, spruce_leaves = B.SPRUCE_LEAVES,
        tall_grass = B.TALL_GRASS, red_flower = B.RED_FLOWER, yellow_flower = B.YELLOW_FLOWER,
        snow_layer = B.SNOW_LAYER, snow_block = B.SNOW_BLOCK, glacier_ice = B.GLACIER_ICE,
        blue_ice = B.BLUE_ICE, torch = B.TORCH
    })
    Voxel.update_streaming(Vec3(0.5, 42.5, 12.5), 4, 6, 2026, 0, false)
    S.terrainVer = (S.terrainVer or 0) + 1
    Voxel.sync_to_world()
end

-- =============================================================================
-- 3. 猪（简化积木造型 + 不算太聪明的简单测试 AI）与第一人称手中武器模型
-- =============================================================================
local function makeCubePart(name, parent, pos, scale, col, texPath, nearest)
    local e = World.create_entity(name)
    World.set_parent(e, parent)
    local tf = e:get_transform()
    tf.position = pos
    tf.scale = scale
    local mr = e:add_mesh_renderer()
    mr.primitive = PrimitiveMesh.Cube
    mr.material.base_color = col
    mr.material.roughness = 0.78
    if texPath then
        mr.material.base_color_texture = texPath
        mr.material.nearest_filter = (nearest ~= false)
    end
    return e
end

local function spawnPig(x, y, z)
    local root = World.create_entity("Pig")
    local tf = root:get_transform()
    tf.position = Vec3(x, y, z)

    local pink = Vec4(0.90, 0.39, 0.44, 1.0)
    local snoutCol = Vec4(0.84, 0.32, 0.38, 1.0)
    local legCol = Vec4(0.82, 0.34, 0.40, 1.0)

    local body = makeCubePart("PigBody", root, Vec3(0, 0.52, 0), Vec3(0.56, 0.44, 0.90), pink)
    local head = makeCubePart("PigHead", root, Vec3(0, 0.72, -0.56), Vec3(0.42, 0.42, 0.42), Vec4(1, 1, 1, 1), TEX_PIG, true)
    local snout = makeCubePart("PigSnout", root, Vec3(0, 0.64, -0.80), Vec3(0.22, 0.14, 0.10), snoutCol)

    local legs = {
        makeCubePart("PigLegFL", root, Vec3(-0.18, 0.16, -0.30), Vec3(0.16, 0.32, 0.16), legCol),
        makeCubePart("PigLegFR", root, Vec3( 0.18, 0.16, -0.30), Vec3(0.16, 0.32, 0.16), legCol),
        makeCubePart("PigLegBL", root, Vec3(-0.18, 0.16,  0.30), Vec3(0.16, 0.32, 0.16), legCol),
        makeCubePart("PigLegBR", root, Vec3( 0.18, 0.16,  0.30), Vec3(0.16, 0.32, 0.16), legCol)
    }

    table.insert(S.pigs, {
        entity = root, body = body, head = head, snout = snout, legs = legs,
        hp = 10, maxHp = 10, yaw = math.random() * 6.28,
        state = "idle", stateTimer = 0.8 + math.random() * 2.0,
        hurtTimer = 0.0, panicTimer = 0.0, walkPhase = math.random() * 6.28, vy = 0.0,
        isHurtTint = false, gX = nil, gZ = nil, gY = y, gVer = -1
    })
end

local MAX_WILD_PIGS = 20
local PIG_HERD_CHANCE = 0.16
local PIG_DESPAWN_DIST_SQ = 86.0 * 86.0

local function destroyPig(pig)
    if pig.dead then return end
    pig.dead = true
    if pig.body and World.is_alive(pig.body) then World.destroy_entity(pig.body) end
    if pig.head and World.is_alive(pig.head) then World.destroy_entity(pig.head) end
    if pig.snout and World.is_alive(pig.snout) then World.destroy_entity(pig.snout) end
    if pig.legs then
        for _, lg in ipairs(pig.legs) do
            if lg and World.is_alive(lg) then World.destroy_entity(lg) end
        end
    end
    if pig.entity and World.is_alive(pig.entity) then World.destroy_entity(pig.entity) end
end

local function isPassableForPig(bid)
    return bid == B.AIR or bid == B.TALL_GRASS or bid == B.RED_FLOWER or bid == B.YELLOW_FLOWER or bid == B.SNOW_LAYER
end

local function findPigGroundY(wx, wz)
    local cx, cz = math.floor(wx / 16.0), math.floor(wz / 16.0)
    if not Voxel.has_chunk(cx, cz) then return nil, nil end
    local topY = Voxel.get_top_solid(wx, wz)
    if topY < 37 or topY > 68 then return nil, nil end
    local topId = Voxel.get_block(wx, topY, wz)
    if topId ~= B.GRASS and topId ~= B.DIRT then return nil, nil end
    if not isPassableForPig(Voxel.get_block(wx, topY + 1, wz)) then return nil, nil end
    if not isPassableForPig(Voxel.get_block(wx, topY + 2, wz)) then return nil, nil end
    return topY + 1.0, topId
end

-- 按群落聚簇刷猪：满足条件时一次刷新 3~5 只形成猪群，否则一只不刷
local function trySpawnPigHerdAt(anchorX, anchorZ, minCount, maxCount, maxAllowed, allowFallback)
    if maxAllowed <= 0 then return 0 end
    local ay, aid = findPigGroundY(anchorX, anchorZ)
    if not ay or aid ~= B.GRASS then return 0 end

    local want = math.min(maxAllowed, math.random(minCount, maxCount))
    local spots = {}
    for attempt = 1, 16 do
        local ang = math.random() * 6.283185
        local rad = 1.6 + math.random() * 5.0
        local sx = math.floor(anchorX + math.cos(ang) * rad)
        local sz = math.floor(anchorZ + math.sin(ang) * rad)
        local sy = findPigGroundY(sx, sz)
        if sy and math.abs(sy - ay) <= 3.0 then
            table.insert(spots, { sx + 0.5, sy, sz + 0.5 })
            if #spots >= want then break end
        end
    end
    if #spots < minCount and not allowFallback then return 0 end
    if #spots == 0 and allowFallback then
        table.insert(spots, { anchorX + 0.5, ay, anchorZ + 0.5 })
    end
    for _, pt in ipairs(spots) do
        spawnPig(pt[1], pt[2], pt[3])
    end
    return #spots
end

local function updateWildPigSpawning(dt, pPos)
    S.pigSpawnTimer = S.pigSpawnTimer + dt
    if S.pigSpawnTimer < 0.75 then return end
    S.pigSpawnTimer = 0.0

    for i = #S.pigs, 1, -1 do
        local pig = S.pigs[i]
        if pig.dead or (not World.is_alive(pig.entity)) then
            table.remove(S.pigs, i)
        else
            local pp = pig.entity:get_transform().position
            local dx, dz = pp.x - pPos.x, pp.z - pPos.z
            local distSq = dx * dx + dz * dz
            local pcx, pcz = math.floor(pp.x / 16.0), math.floor(pp.z / 16.0)
            if distSq > PIG_DESPAWN_DIST_SQ or (not Voxel.has_chunk(pcx, pcz)) then
                destroyPig(pig)
                table.remove(S.pigs, i)
            end
        end
    end

    local pcx, pcz = math.floor(pPos.x / 16.0), math.floor(pPos.z / 16.0)
    for k, coord in pairs(S.pigHerdChecked) do
        if math.abs(coord.cx - pcx) > 8 or math.abs(coord.cz - pcz) > 8 then
            S.pigHerdChecked[k] = nil
        end
    end

    local avail = MAX_WILD_PIGS - #S.pigs
    if avail < 3 then return end

    for dcz = -4, 4 do
        for dcx = -4, 4 do
            local cx, cz = pcx + dcx, pcz + dcz
            local key = tostring(cx) .. "_" .. tostring(cz)
            if not S.pigHerdChecked[key] and Voxel.has_chunk(cx, cz) then
                local centerX, centerZ = cx * 16 + 8, cz * 16 + 8
                local dx, dz = centerX - pPos.x, centerZ - pPos.z
                if (dx * dx + dz * dz) >= 20.0 * 20.0 then
                    S.pigHerdChecked[key] = { cx = cx, cz = cz }
                    local h = math.abs((cx * 374761393 + cz * 668265263 + 1442695041) % 10000) / 10000.0
                    if h < PIG_HERD_CHANCE then
                        local spawned = trySpawnPigHerdAt(cx * 16 + 6, cz * 16 + 6, 3, 5, avail, false)
                        if spawned == 0 then
                            spawned = trySpawnPigHerdAt(cx * 16 + 10, cz * 16 + 10, 3, 5, avail, false)
                        end
                        if spawned > 0 then return end
                    end
                end
            end
        end
    end
end

local function clearHeldModel()
    for _, part in ipairs(S.heldParts) do
        if World.is_alive(part) then World.destroy_entity(part) end
    end
    S.heldParts = {}
    S.slashTrail = nil
    S.heldType = ""
end

local function rebuildHeldModel(itemId)
    if S.heldType == itemId then return end
    clearHeldModel()
    S.heldType = itemId or ""
    if not itemId or not ITEMS[itemId] then return end

    local def = ITEMS[itemId]
    local anchor = World.create_entity("HeldAnchor")
    World.set_parent(anchor, S.cam)
    table.insert(S.heldParts, anchor)

    local function part(pos, scale, col, tex, eDeg, isUnlit)
        local p = makeCubePart("HeldPart", anchor, pos, scale, col, tex, true)
        if eDeg then p:get_transform():set_euler_deg(eDeg) end
        local mr = p:get_mesh_renderer()
        mr.cast_shadows = false
        if isUnlit then
            mr.material.shading_model = ShadingModel.Unlit
        end
        table.insert(S.heldParts, p)
        return p
    end

    if def.cat == "weapon" then
        -- 铁剑基础几何模型：剑柄 + 护手 + 银白剑刃 + 挥砍刀光
        part(Vec3(0.0, -0.14, 0.0), Vec3(0.045, 0.16, 0.045), Vec4(0.42, 0.28, 0.14, 1.0))
        part(Vec3(0.0, -0.05, 0.0), Vec3(0.18, 0.045, 0.06), Vec4(0.55, 0.42, 0.20, 1.0))
        local tip = part(Vec3(0.0, 0.22, 0.0), Vec3(0.065, 0.48, 0.025), Vec4(0.86, 0.90, 0.96, 1.0))
        tip:get_mesh_renderer().material.metallic = 0.78
        tip:get_mesh_renderer().material.roughness = 0.26
        local trailNode = World.create_entity("SwordSlashTrail")
        World.set_parent(trailNode, anchor)
        trailNode:get_transform().position = Vec3(0.0, 0.44, 0.0)
        trailNode:add_trail(0.24, 0.18, Vec4(0.85, 0.95, 1.0, 0.85), Vec4(0.45, 0.78, 1.0, 0.0))
        trailNode:set_trail_emitting(false)
        table.insert(S.heldParts, trailNode)
        S.slashTrail = trailNode
    elseif def.cat == "bow" then
        -- 弓基础几何模型：上下弓臂 + 弓把 + 弓弦
        local wood = Vec4(0.52, 0.34, 0.16, 1.0)
        part(Vec3(0.0, 0.0, 0.0), Vec3(0.04, 0.18, 0.05), wood)
        part(Vec3(0.0, 0.16, 0.04), Vec3(0.038, 0.18, 0.04), wood, nil, Vec3(-28, 0, 0))
        part(Vec3(0.0, -0.16, 0.04), Vec3(0.038, 0.18, 0.04), wood, nil, Vec3(28, 0, 0))
        part(Vec3(0.0, 0.0, 0.11), Vec3(0.012, 0.44, 0.012), Vec4(0.88, 0.88, 0.92, 1.0))
        part(Vec3(0.0, 0.0, -0.02), Vec3(0.02, 0.02, 0.42), Vec4(0.68, 0.50, 0.28, 1.0))
    elseif def.cat == "tool" then
        part(Vec3(0.0, -0.04, 0.0), Vec3(0.042, 0.42, 0.042), Vec4(0.46, 0.30, 0.14, 1.0))
        part(Vec3(0.0, 0.17, -0.04), Vec3(0.048, 0.065, 0.32), Vec4(0.82, 0.86, 0.92, 1.0))
    elseif def.cat == "light" then
        part(Vec3(0.0, 0.0, 0.0), Vec3(0.055, 0.34, 0.055), Vec4(0.46, 0.30, 0.14, 1.0))
        part(Vec3(0.0, 0.20, 0.0), Vec3(0.062, 0.08, 0.062), Vec4(1.4, 0.95, 0.35, 1.0), nil, nil, true)
    elseif def.cat == "fluid" or def.cat == "bucket" then
        part(Vec3(0.0, 0.0, 0.0), Vec3(0.18, 0.20, 0.18), Vec4(0.70, 0.74, 0.78, 1.0))
        if itemId == "water_bucket" then
            part(Vec3(0.0, 0.09, 0.0), Vec3(0.15, 0.04, 0.15), Vec4(0.22, 0.62, 0.98, 1.0))
        elseif itemId == "lava_bucket" then
            part(Vec3(0.0, 0.09, 0.0), Vec3(0.15, 0.04, 0.15), Vec4(1.6, 0.55, 0.10, 1.0), nil, nil, true)
        end
    elseif def.cat == "food" then
        part(Vec3(0.0, 0.0, 0.0), Vec3(0.18, 0.07, 0.13), Vec4(0.78, 0.42, 0.24, 1.0))
    elseif def.cat == "plant" or def.cat == "sapling" then
        local topCol = (itemId == "red_flower") and Vec4(0.92, 0.18, 0.20, 1.0)
            or ((itemId == "yellow_flower") and Vec4(0.98, 0.85, 0.18, 1.0) or Vec4(0.32, 0.75, 0.24, 1.0))
        part(Vec3(0.0, -0.05, 0.0), Vec3(0.035, 0.22, 0.035), Vec4(0.24, 0.62, 0.24, 1.0))
        part(Vec3(0.0, 0.10, 0.0), Vec3(0.12, 0.12, 0.12), topCol)
    else
        local col = Vec4(0.72, 0.72, 0.72, 1.0)
        if itemId == "oak_planks" or itemId == "oak_log" then col = Vec4(0.72, 0.55, 0.34, 1.0)
        elseif itemId == "dirt" then col = Vec4(0.50, 0.34, 0.22, 1.0)
        elseif itemId == "sand" then col = Vec4(0.88, 0.82, 0.60, 1.0)
        elseif itemId == "glass" then col = Vec4(0.74, 0.90, 0.98, 1.0)
        elseif itemId == "glacier_ice" then col = Vec4(0.55, 0.82, 0.98, 1.0)
        elseif itemId == "snow_block" then col = Vec4(0.94, 0.97, 1.0, 1.0)
        end
        part(Vec3(0.0, 0.0, 0.0), Vec3(0.22, 0.22, 0.22), col)
    end
end

-- =============================================================================
-- 4. 昼夜循环、四季切换、雨雪天气与真实炫酷光影同步
-- =============================================================================
local function updateEnvironmentAndWeather(dt)
    local px = S.player:get_transform().position.x
    local py = S.player:get_transform().position.y
    local pz = S.player:get_transform().position.z
    local season = SEASONS[S.seasonIdx]
    local biome = getBiomeAt(math.floor(px), math.floor(pz))

    -- 昼夜推进
    S.timeOfDay = S.timeOfDay + dt * 0.0065
    if S.timeOfDay >= 1.0 then
        S.timeOfDay = S.timeOfDay - 1.0
        S.dayCount = S.dayCount + 1
        S.seasonIdx = (S.seasonIdx % #SEASONS) + 1
        season = SEASONS[S.seasonIdx]
        setNotice(trf("notice.new_day", { day = S.dayCount, season = seasonLabel(season) }), 3.5)
    end

    -- 季节植被染色体素更新
    Voxel.set_foliage_tints(season.grass, season.leaves)

    -- 太阳角度与昼夜光照关键帧
    local angle = S.timeOfDay * math.pi * 2.0
    local sunY = math.sin(angle)
    local sunX = math.cos(angle) * 0.82
    local sunZ = 0.42
    local sunDir = Vec3(sunX, sunY, sunZ):normalize()

    local dayF = clamp((sunY + 0.15) / 0.55, 0.0, 1.0)
    local sunsetF = clamp(1.0 - math.abs(sunY) * 3.8, 0.0, 1.0)
    local rainDim = S.isRaining and 0.48 or 1.0

    local zenith = lerpVec3(Vec3(0.03, 0.04, 0.10), Vec3(0.14, 0.44, 0.90), dayF)
    local horizon = lerpVec3(Vec3(0.05, 0.07, 0.15), season.fogTint, dayF)
    horizon = lerpVec3(horizon, Vec3(0.98, 0.52, 0.24), sunsetF * (S.isRaining and 0.25 or 0.85))
    local sunCol = lerpVec3(Vec3(0.28, 0.34, 0.52), Vec3(1.0, 0.96, 0.86), dayF)
    sunCol = lerpVec3(sunCol, Vec3(1.0, 0.58, 0.26), sunsetF * 0.85)

    if S.isRaining then
        zenith = lerpVec3(zenith, Vec3(0.32, 0.36, 0.42), 0.72)
        horizon = lerpVec3(horizon, Vec3(0.45, 0.50, 0.56), 0.72)
    end

    local cloudCov = S.isRaining and 0.88 or 0.42
    local cloudSpd = S.isRaining and 0.055 or 0.018
    local skyMult = clamp((0.26 + 0.74 * dayF) * (S.isRaining and 0.80 or 1.0), 0.22, 1.0)

    Renderer.set_sky_atmosphere(SkyMode.ProceduralAtmosphere, S.timeOfDay, sunDir, skyMult)
    Renderer.set_sky_palette(zenith, horizon, Vec3(0.14, 0.16, 0.20), sunCol, cloudCov, cloudSpd, 0.95)
    Renderer.set_ibl_intensity(lerp(0.42, 1.0, dayF) * (S.isRaining and 0.78 or 1.0))

    local fogDens = S.isRaining and 0.015 or (season.name == "WINTER" and 0.0075 or 0.0028)
    Renderer.set_fog(true, horizon * (0.35 + 0.55 * dayF), fogDens, 30.0, 0.012)
    Renderer.set_bloom(true, 0.92, lerp(0.45, 0.34, dayF))
    Renderer.set_color_grading(season.name == "AUTUMN" and 1.15 or (S.isRaining and 0.88 or 1.12), 1.07)

    -- 同步太阳光实体
    local sunL = S.sun:get_light()
    local sunTf = S.sun:get_transform()
    local lightDir = (sunY > -0.05) and sunDir or Vec3(-sunX * 0.4, 0.65, -sunZ):normalize()
    sunTf:set_euler_deg(Vec3(-math.deg(math.asin(clamp(lightDir.y, -0.95, 0.95))),
                             math.deg(math.atan(lightDir.x, lightDir.z)), 0.0))
    sunL.color = sunCol
    sunL.intensity = lerp(0.45, 4.2, dayF) * rainDim

    -- 手持火把动态照明 + 岩浆点光脉动
    local sl = S.slots[S.selectedSlot]
    local torchL = S.torchLight:get_light()
    if sl and sl.id == "torch" then
        S.torchLight:get_transform().position = Vec3(px, py + 1.4, pz)
        torchL.intensity = 4.2 + math.sin(Time.elapsed_time() * 9.0) * 0.45
    else
        torchL.intensity = 0.0
    end
    S.lavaLight:get_light().intensity = 6.2 + math.sin(Time.elapsed_time() * 4.5) * 0.8

    -- 雨 / 雪天气粒子控制（冬季或冰川群系下雪，其余降雨）
    local useSnow = season.snowMode or (biome == "GLACIER")
    local rPe = S.rainEmitter:get_particle_emitter()
    local sPe = S.snowEmitter:get_particle_emitter()
    S.rainEmitter:get_transform().position = Vec3(px, py + 8.5, pz)
    S.snowEmitter:get_transform().position = Vec3(px, py + 8.5, pz)
    rPe.playing = S.isRaining and (not useSnow)
    sPe.playing = S.isRaining and useSnow
end

-- =============================================================================
-- 5. 方块破坏、放置、剑砍、射箭、吃猪排、种树苗、掉落物与流体
-- =============================================================================
local function wakeNeighborFluids(x, y, z)
    local dirs = { {0,0,0}, {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} }
    for _, d in ipairs(dirs) do
        local nx, ny, nz = x + d[1], y + d[2], z + d[3]
        if ny >= 0 and ny < 256 then
            local nid = Voxel.get_block(nx, ny, nz)
            if nid == B.WATER then
                Voxel.schedule_tick(nx, ny, nz, 1, "fluid")
            elseif nid == B.LAVA then
                Voxel.schedule_tick(nx, ny, nz, 3, "fluid")
            end
        end
    end
end

local DROP_COLORS = {
    dirt = Vec4(0.54, 0.36, 0.22, 1.0),
    cobblestone = Vec4(0.46, 0.47, 0.49, 1.0),
    oak_log = Vec4(0.45, 0.30, 0.16, 1.0),
    oak_planks = Vec4(0.70, 0.52, 0.29, 1.0),
    sand = Vec4(0.88, 0.82, 0.58, 1.0),
    glass = Vec4(0.76, 0.90, 0.96, 0.85),
    coal = Vec4(0.16, 0.16, 0.18, 1.0),
    iron_ore = Vec4(0.68, 0.58, 0.50, 1.0),
    torch = Vec4(1.0, 0.78, 0.25, 1.0),
    porkchop = Vec4(0.88, 0.46, 0.40, 1.0),
    glacier_ice = Vec4(0.62, 0.84, 0.98, 1.0),
    snow_block = Vec4(0.96, 0.98, 1.0, 1.0),
    red_flower = Vec4(0.90, 0.20, 0.22, 1.0),
    yellow_flower = Vec4(0.96, 0.84, 0.20, 1.0),
    oak_sapling = Vec4(0.30, 0.72, 0.26, 1.0)
}

local function spawnDroppedItem(pos, itemId, count)
    if not itemId or not ITEMS[itemId] then return end
    count = count or 1
    local ent = World.create_entity("Drop_" .. itemId)
    ent:get_transform().position = pos
    ent:get_transform().scale = Vec3(0.26, 0.26, 0.26)
    local mr = ent:add_mesh_renderer()
    mr.primitive = PrimitiveMesh.Cube
    mr.cast_shadows = false
    mr.material.base_color = DROP_COLORS[itemId] or Vec4(0.82, 0.82, 0.84, 1.0)
    mr.material.roughness = 0.65
    local ang = math.random() * math.pi * 2.0
    local spd = 1.4 + math.random() * 1.4
    table.insert(S.droppedItems, {
        entity = ent,
        itemId = itemId,
        count = count,
        pos = Vec3(pos.x, pos.y, pos.z),
        vel = Vec3(math.cos(ang) * spd, 3.2 + math.random() * 1.0, math.sin(ang) * spd),
        age = 0.0,
        spin = math.random() * 6.28
    })
end

local function updateDroppedItems(dt, pPos)
    local playerCenter = pPos + Vec3(0.0, 0.85, 0.0)
    for i = #S.droppedItems, 1, -1 do
        local d = S.droppedItems[i]
        d.age = d.age + dt
        if d.age > 120.0 or (not World.is_alive(d.entity)) then
            if World.is_alive(d.entity) then World.destroy_entity(d.entity) end
            table.remove(S.droppedItems, i)
        else
            -- 重力与方块碰撞落停
            d.vel.y = d.vel.y - 16.0 * dt
            local nx = d.pos.x + d.vel.x * dt
            local ny = d.pos.y + d.vel.y * dt
            local nz = d.pos.z + d.vel.z * dt

            local bx, bz = math.floor(nx), math.floor(nz)
            local belowId = Voxel.get_block(bx, math.floor(ny - 0.14), bz)
            if belowId ~= B.AIR and belowId ~= B.WATER and belowId ~= B.LAVA and belowId ~= B.TALL_GRASS
               and belowId ~= B.RED_FLOWER and belowId ~= B.YELLOW_FLOWER and belowId ~= B.SNOW_LAYER then
                ny = math.floor(ny - 0.14) + 1.16
                d.vel.y = 0.0
                d.vel.x = d.vel.x * math.max(0.0, 1.0 - dt * 8.0)
                d.vel.z = d.vel.z * math.max(0.0, 1.0 - dt * 8.0)
            else
                d.vel.x = d.vel.x * math.max(0.0, 1.0 - dt * 1.5)
                d.vel.z = d.vel.z * math.max(0.0, 1.0 - dt * 1.5)
            end
            d.pos = Vec3(nx, ny, nz)

            -- 与周围同种掉落物合并堆叠（上限 maxStack=64）
            local maxS = ITEMS[d.itemId].maxStack or 64
            if d.count < maxS then
                for j = i - 1, 1, -1 do
                    local other = S.droppedItems[j]
                    if other.itemId == d.itemId and other.count < maxS and (other.pos - d.pos):length() < 1.1 then
                        local take = math.min(d.count, maxS - other.count)
                        other.count = other.count + take
                        d.count = d.count - take
                        if d.count <= 0 then
                            World.destroy_entity(d.entity)
                            table.remove(S.droppedItems, i)
                            break
                        end
                    end
                end
            end

            if d.count > 0 and World.is_alive(d.entity) then
                -- 磁吸与拾取（出生 0.35s 缓冲后可拾取）
                local toPlayer = playerCenter - d.pos
                local dist = toPlayer:length()
                if d.age > 0.35 and canAddItem(d.itemId) then
                    if dist < 0.78 then
                        addItem(d.itemId, d.count)
                        sfx("step", 0.55)
                        World.destroy_entity(d.entity)
                        table.remove(S.droppedItems, i)
                        d = nil
                    elseif dist < 2.2 then
                        local pull = (toPlayer / math.max(0.01, dist)) * (8.5 * dt)
                        d.pos = d.pos + pull
                    end
                end

                if d then
                    d.spin = d.spin + dt * 2.4
                    local bob = math.sin(d.age * 4.0) * 0.06
                    local tf = d.entity:get_transform()
                    tf.position = d.pos + Vec3(0.0, bob, 0.0)
                    tf:set_euler_deg(Vec3(0.0, math.deg(d.spin), 0.0))
                end
            end
        end
    end
end

local function spawnBurstAt(pos, colStart, colEnd, count)
    S.fxEmitter:get_transform().position = pos
    local pe = S.fxEmitter:get_particle_emitter()
    pe.start_color = colStart
    pe.end_color = colEnd
    Particles.emit_burst(S.fxEmitter, count or 14)
end

local function damagePig(pig, dmg, knockDir)
    pig.hp = pig.hp - dmg
    pig.hurtTimer = 0.25
    pig.panicTimer = 3.0
    pig.vy = math.max(pig.vy, 3.6)
    local ptf = pig.entity:get_transform()
    ptf.position = ptf.position + Vec3(knockDir.x * 0.45, 0.12, knockDir.z * 0.45)
    sfx("pig_hit", 0.85)
    spawnBurstAt(ptf.position + Vec3(0, 0.5, 0), Vec4(1.0, 0.35, 0.35, 1.0), Vec4(0.9, 0.2, 0.2, 0.0), 12)
    if pig.hp <= 0 then
        spawnBurstAt(ptf.position + Vec3(0, 0.5, 0), Vec4(1.0, 0.92, 0.88, 1.0), Vec4(0.8, 0.8, 0.8, 0.0), 22)
        spawnDroppedItem(ptf.position + Vec3(0, 0.5, 0), "porkchop", 2)
        World.destroy_entity(pig.entity)
        pig.dead = true
        setNotice(tr("notice.defeated_pig"), 2.5)
    end
end

local function trySwordAttack(eyePos, lookDir)
    S.swingTimer = S.swingDuration
    if S.slashTrail then S.slashTrail:set_trail_emitting(true) end
    sfx("sword", 0.8)
    local hitAny = false
    for _, pig in ipairs(S.pigs) do
        if not pig.dead and World.is_alive(pig.entity) then
            local pp = pig.entity:get_transform().position + Vec3(0, 0.5, 0)
            local toPig = pp - eyePos
            local dist = toPig:length()
            if dist <= 4.2 and dist > 0.05 then
                local dir = toPig / dist
                if dir:dot(lookDir) >= 0.42 then
                    damagePig(pig, 5, Vec3(lookDir.x, 0.0, lookDir.z))
                    hitAny = true
                end
            end
        end
    end
    return hitAny
end

local function shootArrow(eyePos, lookDir, charge01)
    if not findAndConsumeItemId("arrow", 1) then
        setNotice(tr("notice.out_of_arrows"), 1.8)
        return false
    end
    sfx("bow", 0.85)
    local arrowEnt = World.create_entity("FiredArrow")
    arrowEnt:get_transform().position = eyePos + lookDir * 0.65
    local shaft = makeCubePart("ArrowShaft", arrowEnt, Vec3(0, 0, 0), Vec3(0.05, 0.05, 0.52), Vec4(0.74, 0.54, 0.28, 1.0))
    shaft:get_mesh_renderer().cast_shadows = false
    arrowEnt:add_trail(0.07, 0.22, Vec4(1.0, 0.96, 0.82, 0.8), Vec4(1.0, 1.0, 1.0, 0.0))

    local speed = lerp(16.0, 36.0, clamp(charge01, 0.0, 1.0))
    local dmg = math.floor(lerp(3.0, 9.0, clamp(charge01, 0.0, 1.0)) + 0.5)
    table.insert(S.arrows, {
        entity = arrowEnt, vel = lookDir * speed, dmg = dmg, age = 0.0, stuck = false
    })
    return true
end

local function handleRightClickUse(eyePos, lookDir)
    local sl = S.slots[S.selectedSlot]
    if not sl then return end
    local def = ITEMS[sl.id]
    if not def then return end

    if def.cat == "food" then
        if S.hp < S.maxHp or S.hunger < S.maxHunger then
            S.hp = math.min(S.maxHp, S.hp + def.heal)
            S.hunger = math.min(S.maxHunger, S.hunger + def.food)
            consumeItem(S.selectedSlot, 1)
            sfx("eat", 0.85)
            spawnBurstAt(eyePos + lookDir * 0.45 - Vec3(0, 0.2, 0), Vec4(0.85, 0.48, 0.28, 1.0), Vec4(0.55, 0.28, 0.14, 0.0), 10)
            setNotice(tr("notice.ate_pork"), 2.0)
        end
        return
    end

    if def.cat == "bucket" then
        local hit = Voxel.raycast(eyePos, lookDir, 5.5)
        -- 尝试向前采样以拾取非固体液体
        for d = 0.5, 5.0, 0.25 do
            local p = eyePos + lookDir * d
            local bx, by, bz = math.floor(p.x), math.floor(p.y), math.floor(p.z)
            local id = Voxel.get_block(bx, by, bz)
            if id == B.WATER or id == B.LAVA then
                Voxel.set_block(bx, by, bz, B.AIR)
                wakeNeighborFluids(bx, by, bz)
                S.terrainVer = (S.terrainVer or 0) + 1
                Voxel.sync_to_world()
                consumeItem(S.selectedSlot, 1)
                local filled = (id == B.WATER) and "water_bucket" or "lava_bucket"
                if not S.slots[S.selectedSlot] then S.slots[S.selectedSlot] = { id = filled, count = 1 } else addItem(filled, 1) end
                sfx("splash", 0.85)
                setNotice(tr(id == B.WATER and "notice.scooped_water" or "notice.scooped_lava"), 2.0)
                return
            end
        end
        return
    end

    local hit = Voxel.raycast(eyePos, lookDir, 5.8)
    if not hit.hit then return end
    local px, py, pz = hit.place_x, hit.place_y, hit.place_z

    -- 避免方块卡入玩家自身包围盒（含头部区域与胶囊体半径裕量）
    local pPos = S.player:get_transform().position
    local dx, dz = math.abs((px + 0.5) - pPos.x), math.abs((pz + 0.5) - pPos.z)
    if dx < 0.84 and dz < 0.84 and py >= math.floor(pPos.y) and py <= math.floor(pPos.y + 1.78) then
        return
    end

    if def.cat == "fluid" then
        Voxel.set_block_state(px, py, pz, def.fluid, 0)
        Voxel.schedule_tick(px, py, pz, (def.fluid == B.LAVA) and 3 or 1, "fluid")
        Voxel.step_fluid(px, py, pz)
        wakeNeighborFluids(px, py, pz)
        S.terrainVer = (S.terrainVer or 0) + 1
        Voxel.sync_to_world()
        S.slots[S.selectedSlot] = { id = "bucket", count = 1 }
        sfx("splash", 0.85)
        setNotice(tr("notice.placed_fluid"), 1.8)
    elseif def.cat == "plant" or def.cat == "sapling" then
        local below = Voxel.get_block(px, py - 1, pz)
        if below == B.GRASS or below == B.DIRT or below == B.SNOW_GRASS then
            Voxel.set_block(px, py, pz, def.block)
            wakeNeighborFluids(px, py, pz)
            S.terrainVer = (S.terrainVer or 0) + 1
            Voxel.sync_to_world()
            consumeItem(S.selectedSlot, 1)
            sfx("place", 0.75)
            if def.cat == "sapling" then
                table.insert(S.saplings, { x = px, y = py, z = pz, timer = 5.5 })
                setNotice(tr("notice.planted_sapling"), 2.2)
            end
        end
    elseif (def.cat == "block" or def.cat == "light") and def.block then
        Voxel.set_block(px, py, pz, def.block)
        wakeNeighborFluids(px, py, pz)
        S.terrainVer = (S.terrainVer or 0) + 1
        Voxel.sync_to_world()
        consumeItem(S.selectedSlot, 1)
        sfx("place", 0.85)
    end
end

-- =============================================================================
-- 6. 纯 MC 像素风 UI（零 ImGui，100% UiCanvas 自绘）
-- =============================================================================
local function drawMcBevelBox(x, y, w, h, bg, lightBorder, darkBorder)
    UI.draw_rect(Vec2(x, y), Vec2(w, h), bg)
    UI.draw_rect(Vec2(x, y), Vec2(w, 2), lightBorder)
    UI.draw_rect(Vec2(x, y), Vec2(2, h), lightBorder)
    UI.draw_rect(Vec2(x, y + h - 2), Vec2(w, 2), darkBorder)
    UI.draw_rect(Vec2(x + w - 2, y), Vec2(2, h), darkBorder)
end

local function drawIconTile(tileIdx, x, y, size, tint)
    local col = tileIdx % 8
    local row = math.floor(tileIdx / 8)
    local u0, v0 = col / 8.0, row / 4.0
    local u1, v1 = (col + 1) / 8.0, (row + 1) / 4.0
    UI.draw_texture_uv(TEX_ICONS, Vec2(x, y), Vec2(size, size), Vec2(u0, v0), Vec2(u1, v1), tint or Vec4(1,1,1,1), 0.0, true)
end

local function drawMcSlotRects(x, y, size, isSelected, isHovered)
    local bg = isHovered and MC_COL.slotBgHover or MC_COL.slotBg
    drawMcBevelBox(x, y, size, size, bg, MC_COL.slotLight, MC_COL.slotDark)
    if isSelected then
        UI.draw_rect_outline(Vec2(x - 2, y - 2), Vec2(size + 4, size + 4), 2.5, MC_COL.slotSelect)
    end
end

local function drawMcSlotIcon(slotData, x, y, size, isSelected)
    if slotData and ITEMS[slotData.id] then
        local iconIdx = ITEMS[slotData.id].icon
        if slotData.id == "bow" and S.bowCharging and isSelected and S.bowCharge > 0.35 then
            iconIdx = 2
        end
        drawIconTile(iconIdx, x + 5, y + 5, size - 10)
    end
end

local function drawMcSlotCount(slotData, x, y, size)
    if slotData and ITEMS[slotData.id] and slotData.count > 1 then
        local cstr = tostring(slotData.count)
        UI.draw_text(cstr, Vec2(x + size - #cstr * 9 - 3, y + size - 16), 13, MC_COL.textShadow)
        UI.draw_text(cstr, Vec2(x + size - #cstr * 9 - 4, y + size - 17), 13, MC_COL.textWhite)
    end
end

local CRAFT_RECIPES = {
    { key = "recipe.planks",  inId = "oak_log",     inC = 1, outId = "oak_planks", outC = 4 },
    { key = "recipe.torches", inId = "oak_planks",  inC = 1, outId = "torch",      outC = 4 },
    { key = "recipe.arrows",  inId = "oak_planks",  inC = 1, outId = "arrow",      outC = 4 },
    { key = "recipe.bow",     inId = "oak_planks",  inC = 3, outId = "bow",        outC = 1 },
    { key = "recipe.sword",   inId = "cobblestone", inC = 2, outId = "iron_sword", outC = 1 }
}

local function drawHudAndInventory(leftClickJustPressed, pPos)
    local win = Input.get_window_size()
    local W, H = win.x, win.y
    local cx, cy = W * 0.5, H * 0.5
    local uiBlocking = S.invOpen or S.settingsOpen
    local mpos = Input.get_mouse_position()

    -- 计算 HUD 动态文本与布局参数（3 Pass 合批绘制：Rects -> Icons -> Text）
    local season = SEASONS[S.seasonIdx]
    local px, pz = math.floor(pPos.x), math.floor(pPos.z)
    local biome = getBiomeAt(px, pz)
    local isDay = (math.sin(S.timeOfDay * math.pi * 2.0) >= -0.05)
    local weatherKey = S.isRaining and ((season.snowMode or biome == "GLACIER") and "weather.snow" or "weather.rain") or "weather.clear"
    local topStr = trf("hud.status_top", { day = S.dayCount, season = seasonLabel(season), biome = biomeLabel(biome) })
    local botStr = trf("hud.status_bottom", { weather = tr(weatherKey), arrows = countItemId("arrow") })

    local setBtnW, setBtnH = 128, 30
    local setBtnX, setBtnY = W - setBtnW - 14, 14
    local fpsBoxX, fpsBoxY, fpsBoxW, fpsBoxH = setBtnX, setBtnY + setBtnH + 6, setBtnW, 26
    local fpsVal = S.fpsDisplay or 0.0
    local frameMsVal = S.frameMsDisplay or 0.0
    local fpsStr = string.format("FPS: %d (%.1fms)", math.floor(fpsVal + 0.5), frameMsVal)
    local fpsTw = UI.measure_text(fpsStr, 12).x
    local fpsCol = (fpsVal >= 55.0) and Vec4(0.45, 0.95, 0.52, 1.0)
        or ((fpsVal >= 30.0) and Vec4(0.98, 0.82, 0.30, 1.0) or Vec4(0.96, 0.38, 0.34, 1.0))
    local setBtnHov = (not Input.is_cursor_locked()) and UI.hit_test_rect(mpos, Vec2(setBtnX, setBtnY), Vec2(setBtnW, setBtnH))
    local setBtnBg = S.settingsOpen and Vec4(0.28, 0.48, 0.34, 0.94) or (setBtnHov and Vec4(0.26, 0.28, 0.34, 0.92) or Vec4(0.12, 0.13, 0.16, 0.82))
    local setLabel = tr("hud.settings_btn")
    local setTw = measureCached(setLabel, 13)
    if setBtnHov and leftClickJustPressed then
        S.settingsOpen = not S.settingsOpen
        S.invOpen = false
        Input.set_cursor_locked(not S.settingsOpen)
        sfx("step", 0.6)
    end

    local slotSize = 46
    local barW = slotSize * 9 + 8
    local barX = (W - barW) * 0.5
    local barY = H - slotSize - 24

    local noticeW = 0
    local itemName = nil
    local itemNameW = 0
    if S.noticeTimer > 0.0 then
        noticeW = measureCached(S.noticeText, 14)
    else
        local sl = S.slots[S.selectedSlot]
        if sl and ITEMS[sl.id] then
            itemName = itemLabel(sl.id)
            itemNameW = measureCached(itemName, 14)
        end
    end
    local tip = tr("hud.hotkey_bar")
    local tipW = measureCached(tip, 12)

    -- Pass 1 (Rects): 状态牌 / 设置按钮 / 右上角实时帧率牌 / 准星与进度条 / 快捷栏底座 / 9 格框线 / 提示条
    drawMcBevelBox(14, 14, 344, 56, MC_COL.hudBg, MC_COL.hudLight, MC_COL.hudDark)
    drawMcBevelBox(setBtnX, setBtnY, setBtnW, setBtnH, setBtnBg, Vec4(0.55, 0.58, 0.62, 0.9), Vec4(0.06, 0.06, 0.08, 0.95))
    drawMcBevelBox(fpsBoxX, fpsBoxY, fpsBoxW, fpsBoxH, MC_COL.hudBg, MC_COL.hudLight, MC_COL.hudDark)
    if not uiBlocking then
        UI.draw_crosshair(Vec2(cx, cy), 4.0, 8.0, 2.0, Vec4(1.0, 1.0, 1.0, 0.88))
        if S.mineProgress > 0.02 then
            UI.draw_progress_bar(Vec2(cx - 32, cy + 18), Vec2(64, 7), S.mineProgress, Vec4(0.96, 0.78, 0.20, 1.0), Vec4(0.1, 0.1, 0.1, 0.8))
        elseif S.bowCharging and S.bowCharge > 0.01 then
            UI.draw_progress_bar(Vec2(cx - 32, cy + 18), Vec2(64, 7), S.bowCharge, Vec4(0.32, 0.92, 0.45, 1.0), Vec4(0.1, 0.1, 0.1, 0.8))
        end
    end
    drawMcBevelBox(barX - 4, barY - 4, barW + 8, slotSize + 8, MC_COL.barBg, MC_COL.barLight, MC_COL.barDark)
    for i = 1, 9 do
        drawMcSlotRects(barX + 4 + (i - 1) * slotSize, barY, slotSize, i == S.selectedSlot, false)
    end
    if S.noticeTimer > 0.0 then
        UI.draw_rect(Vec2(cx - noticeW * 0.5 - 12, barY - 58), Vec2(noticeW + 24, 24), Vec4(0.08, 0.08, 0.10, 0.72))
    end
    UI.draw_rect(Vec2(cx - tipW * 0.5 - 10, H - 20), Vec2(tipW + 20, 18), Vec4(0.06, 0.06, 0.08, 0.68))

    -- Pass 2 (Icons): 天气/昼夜/心心/鸡腿/快捷栏图标全部同纹理合批提交
    drawIconTile(isDay and 21 or 22, 22, 21, 20)
    drawIconTile(S.isRaining and 23 or (isDay and 21 or 22), 22, 43, 18)
    for i = 0, 9 do
        local hx = barX + i * 19
        local hy = barY - 24
        local hTile = (S.hp >= (i + 1) * 2) and 16 or ((S.hp == i * 2 + 1) and 17 or 18)
        drawIconTile(hTile, hx, hy, 18)

        local fx = barX + barW - (i + 1) * 19
        local fTile = (S.hunger >= (i + 1) * 2) and 19 or 20
        drawIconTile(fTile, fx, hy, 18)
    end
    for i = 1, 9 do
        drawMcSlotIcon(S.slots[i], barX + 4 + (i - 1) * slotSize, barY, slotSize, i == S.selectedSlot)
    end

    -- Pass 3 (Text): 全部文字同字体纹理合批提交
    UI.draw_text(topStr, Vec2(48, 22), 14, Vec4(0.96, 0.96, 0.92, 1.0))
    UI.draw_text(botStr, Vec2(48, 44), 13, Vec4(0.76, 0.88, 0.98, 1.0))
    UI.draw_text(setLabel, Vec2(setBtnX + (setBtnW - setTw) * 0.5, setBtnY + 8), 13, Vec4(0.96, 0.96, 0.96, 1.0))
    UI.draw_text(fpsStr, Vec2(fpsBoxX + (fpsBoxW - fpsTw) * 0.5, fpsBoxY + 7), 12, fpsCol)
    for i = 1, 9 do
        drawMcSlotCount(S.slots[i], barX + 4 + (i - 1) * slotSize, barY, slotSize)
    end
    if S.noticeTimer > 0.0 then
        UI.draw_text(S.noticeText, Vec2(cx - noticeW * 0.5, barY - 53), 14, Vec4(1.0, 0.96, 0.78, 1.0))
    elseif itemName then
        UI.draw_text(itemName, Vec2(cx - itemNameW * 0.5, barY - 48), 14, Vec4(1.0, 1.0, 1.0, 0.95))
    end
    UI.draw_text(tip, Vec2(cx - tipW * 0.5, H - 18), 12, Vec4(0.92, 0.94, 0.96, 0.96))

    -- 4. 按 E 打开纯 MC 像素风背包与 2x2 简易合成界面（3 Pass 合批）
    if S.invOpen then
        local pw, ph = 468, 344
        local px0, py0 = (W - pw) * 0.5, (H - ph) * 0.5
        local hoverTip = nil
        local gx0, gy0 = px0 + 22, py0 + 132

        UI.draw_rect(Vec2(0, 0), Vec2(W, H), Vec4(0.0, 0.0, 0.0, 0.45))
        drawMcBevelBox(px0, py0, pw, ph, Vec4(0.76, 0.76, 0.78, 0.98), Vec4(0.96, 0.96, 0.98, 1.0), Vec4(0.32, 0.32, 0.35, 1.0))

        local recStates = {}
        for rIdx, rec in ipairs(CRAFT_RECIPES) do
            local bx = px0 + 16 + ((rIdx - 1) % 2) * 220
            local by = py0 + 36 + math.floor((rIdx - 1) / 2) * 28
            local bw, bh = 212, 24
            local can = countItemId(rec.inId) >= rec.inC
            local hov = UI.hit_test_rect(mpos, Vec2(bx, by), Vec2(bw, bh))
            local btnCol = can and (hov and Vec4(0.42, 0.68, 0.42, 1.0) or Vec4(0.30, 0.54, 0.32, 1.0)) or Vec4(0.48, 0.48, 0.50, 0.8)
            drawMcBevelBox(bx, by, bw, bh, btnCol, Vec4(0.88, 0.9, 0.92, 1.0), Vec4(0.22, 0.22, 0.24, 1.0))
            recStates[rIdx] = { bx = bx, by = by, key = rec.key }
            if hov and leftClickJustPressed and can then
                findAndConsumeItemId(rec.inId, rec.inC)
                addItem(rec.outId, rec.outC)
                sfx("place", 0.8)
                setNotice(trf("notice.crafted", { count = rec.outC, item = itemLabel(rec.outId) }), 2.0)
            end
        end

        local invGeom = {}
        for idx = 1, 27 do
            local col = (idx - 1) % 9
            local row = math.floor((idx - 1) / 9)
            local drawRow = (idx <= 9) and 2 or (row - 1)
            local sx = gx0 + col * 47
            local sy = gy0 + drawRow * 48 + ((drawRow == 2) and 12 or 0)
            local hov = UI.hit_test_rect(mpos, Vec2(sx, sy), Vec2(44, 44))
            drawMcSlotRects(sx, sy, 44, false, hov)
            invGeom[idx] = { sx = sx, sy = sy }
            if hov then
                local sl = S.slots[idx]
                if sl and ITEMS[sl.id] then hoverTip = itemLabel(sl.id) .. " x" .. sl.count end
                if leftClickJustPressed then
                    if not S.heldCursor then
                        S.heldCursor = S.slots[idx]
                        S.slots[idx] = nil
                    else
                        local tmp = S.slots[idx]
                        S.slots[idx] = S.heldCursor
                        S.heldCursor = tmp
                    end
                    sfx("step", 0.5)
                end
            end
        end

        -- 背包 Pass 2 (Icons)
        for idx = 1, 27 do
            drawMcSlotIcon(S.slots[idx], invGeom[idx].sx, invGeom[idx].sy, 44, false)
        end
        if S.heldCursor and ITEMS[S.heldCursor.id] then
            drawIconTile(ITEMS[S.heldCursor.id].icon, mpos.x - 16, mpos.y - 16, 32)
        end

        -- 背包 Pass 3 (Text)
        UI.draw_text(tr("hud.inv_title"), Vec2(px0 + 18, py0 + 12), 14, Vec4(0.18, 0.18, 0.20, 1.0))
        for rIdx, st in ipairs(recStates) do
            UI.draw_text(tr(st.key), Vec2(st.bx + 8, st.by + 5), 12, MC_COL.textWhite)
        end
        for idx = 1, 27 do
            drawMcSlotCount(S.slots[idx], invGeom[idx].sx, invGeom[idx].sy, 44)
        end
        if (not S.heldCursor) and hoverTip then
            local tw = UI.measure_text(hoverTip, 13).x
            UI.draw_rect(Vec2(mpos.x + 12, mpos.y - 10), Vec2(tw + 14, 24), Vec4(0.08, 0.04, 0.14, 0.92))
            UI.draw_text(hoverTip, Vec2(mpos.x + 19, mpos.y - 5), 13, Vec4(1.0, 0.98, 0.85, 1.0))
        end
    end

    -- 5. 按 O 或点击右上角打开“游戏设置 -> 语言栏”（Rects -> Text 合批）
    if S.settingsOpen then
        local langs = Locale.get_available_languages()
        local pw = 440
        local ph = 136 + #langs * 40
        local px0, py0 = (W - pw) * 0.5, (H - ph) * 0.5

        UI.draw_rect(Vec2(0, 0), Vec2(W, H), Vec4(0.0, 0.0, 0.0, 0.48))
        drawMcBevelBox(px0, py0, pw, ph, Vec4(0.76, 0.76, 0.78, 0.98), Vec4(0.96, 0.96, 0.98, 1.0), Vec4(0.32, 0.32, 0.35, 1.0))

        local closeTxt = tr("settings.close")
        local closeW, closeH = 88, 26
        local closeX, closeY = px0 + pw - closeW - 14, py0 + 10
        local closeHov = UI.hit_test_rect(mpos, Vec2(closeX, closeY), Vec2(closeW, closeH))
        drawMcBevelBox(closeX, closeY, closeW, closeH,
                       closeHov and Vec4(0.68, 0.30, 0.30, 1.0) or Vec4(0.45, 0.45, 0.48, 1.0),
                       Vec4(0.9, 0.9, 0.92, 1.0), Vec4(0.24, 0.24, 0.26, 1.0))
        local ctw = measureCached(closeTxt, 12)
        if closeHov and leftClickJustPressed then
            S.settingsOpen = false
            Input.set_cursor_locked(true)
            sfx("step", 0.5)
        end

        local curLang = Locale.get_language()
        local rowMeta = {}
        for i, lang in ipairs(langs) do
            local bx = px0 + 20
            local by = py0 + 70 + (i - 1) * 40
            local bw, bh = pw - 40, 32
            local active = (lang.code == curLang)
            local hov = UI.hit_test_rect(mpos, Vec2(bx, by), Vec2(bw, bh))
            local col = active and Vec4(0.26, 0.58, 0.34, 1.0) or (hov and Vec4(0.44, 0.46, 0.50, 1.0) or Vec4(0.32, 0.33, 0.36, 1.0))
            drawMcBevelBox(bx, by, bw, bh, col, Vec4(0.88, 0.90, 0.92, 1.0), Vec4(0.18, 0.18, 0.20, 1.0))
            if active then
                UI.draw_rect_outline(Vec2(bx - 1, by - 1), Vec2(bw + 2, bh + 2), 2.0, Vec4(0.95, 0.95, 0.65, 1.0))
            end
            rowMeta[i] = { bx = bx, by = by, text = (active and "* " or "  ") .. lang.display_name .. "  [" .. lang.code .. "]" }
            if hov and leftClickJustPressed and not active then
                applyLanguage(lang.code, true)
                sfx("place", 0.7)
                setNotice(trf("notice.lang_switched", { lang = lang.display_name }), 2.5)
            end
        end

        UI.draw_text(tr("settings.title"), Vec2(px0 + 20, py0 + 14), 16, Vec4(0.14, 0.14, 0.16, 1.0))
        UI.draw_text(closeTxt, Vec2(closeX + (closeW - ctw) * 0.5, closeY + 6), 12, MC_COL.textWhite)
        UI.draw_text(tr("settings.language_section"), Vec2(px0 + 20, py0 + 46), 13, Vec4(0.24, 0.24, 0.28, 1.0))
        for i, rm in ipairs(rowMeta) do
            UI.draw_text(rm.text, Vec2(rm.bx + 12, rm.by + 8), 14, MC_COL.textWhite)
        end
        UI.draw_text(tr("settings.hint"), Vec2(px0 + 20, py0 + ph - 26), 11, Vec4(0.30, 0.30, 0.34, 1.0))
    end
end

-- =============================================================================
-- 7. 生命周期初始化与主循环
-- =============================================================================
function M:on_start()
    S.captureDir = os.getenv("MINICRAFT_CAPTURE_DIR")

    -- 加载动态多语言字体（中日韩/英文高清渲染）与项目语言包目录
    if UI.load_system_cjk_font("cjk", 26.0) then
        UI.set_default_font("cjk")
    end
    Locale.load_directory("project://assets/locales")
    Locale.set_default_language("en-US")
    if (not S.captureDir or S.captureDir == "") and Locale.load_preference("project://saves/locale_pref.json") then
        applyLanguage(Locale.get_language(), false)
    else
        applyLanguage("en-US", false)
    end
    setNotice(tr("notice.welcome"), 6.0)

    S.sun = World.find_entity("SunLight")
    S.env = World.find_entity("WorldEnv")
    S.cam = World.find_entity("MainCamera")

    setupBlocks()
    buildWorldTerrain()

    -- 玩家物理胶囊角色（根据地形动态贴地出生）
    local spawnY = math.max(41.5, Voxel.get_top_solid(0, 12) + 1.5)
    S.player = World.create_entity("Player")
    S.player:get_transform().position = Vec3(0.5, spawnY, 12.5)
    local cc = S.player:add_character_controller()
    cc.radius = 0.32
    cc.standing_height = 1.75
    cc.crouch_height = 1.25
    cc.gravity_scale = 2.85
    cc.jump_speed = 8.45
    cc.max_step_height = 0.58
    cc.swim_speed = 4.2
    Physics.teleport_character(S.player, Vec3(0.5, spawnY, 12.5))

    -- 绑定动态手持火把光源、火山熔岩点光源、雨雪与通用粒子发射器
    S.torchLight = World.create_entity("TorchPointLight")
    local tl = S.torchLight:add_light()
    tl.type = LightType.Point
    tl.color = Vec3(1.0, 0.72, 0.34)
    tl.range = 14.0
    tl.intensity = 0.0

    local lavaTopY = math.max(39.0, Voxel.get_top_solid(13, -1))
    S.lavaLight = World.create_entity("LavaPointLight")
    S.lavaLight:get_transform().position = Vec3(13.0, lavaTopY + 2.5, -1.0)
    local ll = S.lavaLight:add_light()
    ll.type = LightType.Point
    ll.color = Vec3(1.0, 0.42, 0.12)
    ll.range = 24.0
    ll.intensity = 6.5

    S.rainEmitter = World.create_entity("RainParticles")
    local rpe = S.rainEmitter:add_particle_emitter()
    rpe.playing = false; rpe.additive = false; rpe.spawn_rate = 320.0; rpe.max_particles = 900
    rpe.min_lifetime = 0.55; rpe.max_lifetime = 0.85
    rpe.spawn_box_extents = Vec3(14.0, 1.0, 14.0)
    rpe.initial_velocity = Vec3(-1.2, -16.5, 0.4); rpe.velocity_spread = Vec3(0.6, 2.0, 0.6)
    rpe.acceleration = Vec3(0, -4.0, 0); rpe.start_size = 0.07; rpe.end_size = 0.05
    rpe.start_color = Vec4(0.65, 0.82, 1.0, 0.68); rpe.end_color = Vec4(0.75, 0.88, 1.0, 0.25)

    S.snowEmitter = World.create_entity("SnowParticles")
    local spe = S.snowEmitter:add_particle_emitter()
    spe.playing = false; spe.additive = false; spe.spawn_rate = 220.0; spe.max_particles = 750
    spe.min_lifetime = 2.2; spe.max_lifetime = 3.4
    spe.spawn_box_extents = Vec3(15.0, 1.0, 15.0)
    spe.initial_velocity = Vec3(0.6, -2.8, 0.4); spe.velocity_spread = Vec3(1.2, 0.6, 1.2)
    spe.acceleration = Vec3(0, 0, 0); spe.drag = 0.2; spe.start_size = 0.14; spe.end_size = 0.10
    spe.start_color = Vec4(0.96, 0.98, 1.0, 0.92); spe.end_color = Vec4(0.96, 0.98, 1.0, 0.15)

    S.emberEmitter = World.create_entity("LavaEmbers")
    S.emberEmitter:get_transform().position = Vec3(13.0, lavaTopY + 0.6, -1.0)
    local epe = S.emberEmitter:add_particle_emitter()
    epe.playing = true; epe.additive = true; epe.spawn_rate = 18.0; epe.max_particles = 96
    epe.min_lifetime = 0.8; epe.max_lifetime = 1.6
    epe.spawn_box_extents = Vec3(5.0, 0.2, 5.0)
    epe.initial_velocity = Vec3(0, 2.2, 0); epe.velocity_spread = Vec3(0.8, 1.0, 0.8)
    epe.start_size = 0.14; epe.end_size = 0.04
    epe.start_color = Vec4(1.5, 0.65, 0.15, 1.0); epe.end_color = Vec4(0.9, 0.2, 0.05, 0.0)

    S.fxEmitter = World.create_entity("FxParticles")
    local fpe = S.fxEmitter:add_particle_emitter()
    fpe.playing = false; fpe.additive = false; fpe.spawn_rate = 0.0; fpe.max_particles = 128
    fpe.min_lifetime = 0.25; fpe.max_lifetime = 0.55
    fpe.initial_velocity = Vec3(0, 2.6, 0); fpe.velocity_spread = Vec3(2.4, 1.6, 2.4)
    fpe.acceleration = Vec3(0, -9.8, 0); fpe.start_size = 0.14; fpe.end_size = 0.05

    -- 初始背包：每种类别各配齐可用工具/武器/方片/流体桶/食物/种子树苗
    S.slots[1] = { id = "iron_sword",    count = 1 }
    S.slots[2] = { id = "bow",           count = 1 }
    S.slots[3] = { id = "iron_pickaxe",  count = 1 }
    S.slots[4] = { id = "cobblestone",   count = 32 }
    S.slots[5] = { id = "torch",         count = 16 }
    S.slots[6] = { id = "water_bucket",  count = 1 }
    S.slots[7] = { id = "lava_bucket",   count = 1 }
    S.slots[8] = { id = "porkchop",      count = 5 }
    S.slots[9] = { id = "oak_sapling",   count = 4 }
    S.slots[10] = { id = "arrow",        count = 32 }
    S.slots[11] = { id = "red_flower",   count = 8 }
    S.slots[12] = { id = "yellow_flower",count = 8 }
    S.slots[13] = { id = "oak_planks",   count = 16 }
    S.slots[14] = { id = "glacier_ice",  count = 16 }
    S.slots[15] = { id = "glass",        count = 12 }
    S.slots[16] = { id = "oak_log",      count = 8 }

    -- 初始在出生点附近草坡投放 1 群（4 只）猪群，远方区块由 updateWildPigSpawning 按群落概率自然刷新
    S.pigHerdChecked["0_0"] = { cx = 0, cz = 0 }
    S.pigHerdChecked["0_1"] = { cx = 0, cz = 1 }
    local starterSpawned = trySpawnPigHerdAt(2, 4, 3, 4, 4, true)
    if starterSpawned == 0 then
        trySpawnPigHerdAt(-2, 10, 3, 4, 4, true)
    end

    if not S.captureDir then
        Input.set_cursor_locked(true)
    end
    updateEnvironmentAndWeather(0.016)
end

function M:on_update(dt)
    S.simFrame = S.simFrame + 1
    if dt > 0.0 then
        S.fpsAccumTime = (S.fpsAccumTime or 0.0) + dt
        S.fpsAccumFrames = (S.fpsAccumFrames or 0) + 1
        if (S.fpsDisplay or 0.0) <= 0.0 then
            S.fpsDisplay = 1.0 / dt
            S.frameMsDisplay = dt * 1000.0
        elseif S.fpsAccumTime >= 0.25 then
            S.fpsDisplay = S.fpsAccumFrames / S.fpsAccumTime
            S.frameMsDisplay = (S.fpsAccumTime / S.fpsAccumFrames) * 1000.0
            S.fpsAccumTime = 0.0
            S.fpsAccumFrames = 0
        end
    end
    if S.noticeTimer > 0.0 then S.noticeTimer = math.max(0.0, S.noticeTimer - dt) end

    -- 热键切换：背包(E)、设置/语言(O)、下雨(R)、昼夜(T)、四季(Y)、数字键 1..9、滚轮
    if Input.is_key_pressed(Key.E) then
        S.invOpen = not S.invOpen
        if S.invOpen then S.settingsOpen = false end
        Input.set_cursor_locked(not (S.invOpen or S.settingsOpen))
        S.bowCharging = false; S.bowCharge = 0.0; S.mineProgress = 0.0
    end
    if Input.is_key_pressed(Key.O) then
        S.settingsOpen = not S.settingsOpen
        if S.settingsOpen then S.invOpen = false end
        Input.set_cursor_locked(not (S.invOpen or S.settingsOpen))
        S.bowCharging = false; S.bowCharge = 0.0; S.mineProgress = 0.0
    end
    if Input.is_key_pressed(Key.Escape) then
        if S.invOpen or S.settingsOpen then
            S.invOpen = false; S.settingsOpen = false
            Input.set_cursor_locked(true)
        elseif Input.is_cursor_locked() then
            Input.set_cursor_locked(false)
        end
    end
    if Input.is_key_pressed(Key.R) then
        S.isRaining = not S.isRaining
        setNotice(tr(S.isRaining and "notice.weather_rain" or "notice.weather_clear"), 2.0)
    end
    if Input.is_key_pressed(Key.T) then
        S.timeOfDay = (S.timeOfDay + 0.25) % 1.0
        setNotice(trf("notice.time_of_day", { time = string.format("%.2f", S.timeOfDay) }), 1.8)
    end
    if Input.is_key_pressed(Key.Y) then
        S.seasonIdx = (S.seasonIdx % #SEASONS) + 1
        setNotice(trf("notice.season_switched", { season = seasonLabel(SEASONS[S.seasonIdx]) }), 2.5)
    end
    for i = 1, 9 do
        if Input.is_key_pressed(NUM_KEYS[i]) then S.selectedSlot = i end
    end
    local scr = Input.get_scroll_delta().y
    if math.abs(scr) > 0.1 then
        S.selectedSlot = ((S.selectedSlot - 1 - math.floor(scr + (scr > 0 and 0.5 or -0.5))) % 9 + 9) % 9 + 1
    end

    -- 玩家视角与移动控制
    local uiBlocking = S.invOpen or S.settingsOpen
    if not uiBlocking then
        if Input.is_mouse_pressed(Mouse.Left) and (not S.captureDir) and (not Input.is_cursor_locked()) then
            local mpos = Input.get_mouse_position()
            local win = Input.get_window_size()
            if not UI.hit_test_rect(mpos, Vec2(win.x - 142, 14), Vec2(128, 30)) then
                Input.set_cursor_locked(true)
            end
        end
        if Input.is_cursor_locked() then
            local md = Input.get_mouse_delta()
            S.yawDeg = S.yawDeg - md.x * 0.14
            S.pitchDeg = clamp(S.pitchDeg - md.y * 0.14, -85.0, 85.0)
        end
    end

    local pPos = S.player:get_transform().position
    -- 后台异步流式加载（近身 1 环即时保底，外环 JobSystem 后台生成、每帧限额 1 块提交）
    Voxel.update_streaming_async(pPos, 4, 6, 2026, 1, false)
    if pPos.y < -16.0 then
        local safeY = math.max(41.5, Voxel.get_top_solid(math.floor(pPos.x), math.floor(pPos.z)) + 1.5)
        pPos = Vec3(pPos.x, safeY, pPos.z)
        Physics.teleport_character(S.player, pPos)
    end

    local cc = S.player:get_character_controller()
    local nowT = Time.elapsed_time()

    -- 双击 W 疾跑、按 C 下蹲、双击空格起飞/降落
    if not uiBlocking then
        if Input.is_key_pressed(Key.W) then
            if (nowT - S.lastWPressTime) <= 0.32 then
                S.isSprinting = true
            end
            S.lastWPressTime = nowT
        end
        if not Input.is_key_down(Key.W) then
            S.isSprinting = false
        end

        if Input.is_key_pressed(Key.Space) then
            if (nowT - S.lastSpacePressTime) <= 0.32 then
                S.isFlying = not S.isFlying
                S.lastSpacePressTime = -10.0
                if S.isFlying then
                    S.isCrouching = false
                    Physics.set_character_stance(S.player, CharacterStance.Standing)
                    setNotice("Flight: ON (Space=Up, C/Shift=Down)", 1.6)
                else
                    setNotice("Flight: OFF", 1.2)
                end
            else
                S.lastSpacePressTime = nowT
            end
        end

        if not S.isFlying and Input.is_key_pressed(Key.C) then
            S.isCrouching = not S.isCrouching
            if S.isCrouching then S.isSprinting = false end
        end
    else
        S.isSprinting = false
    end

    local yr = math.rad(S.yawDeg)
    local fwdXZ = Vec3(-math.sin(yr), 0.0, -math.cos(yr)):normalize()
    local rightXZ = Vec3(math.cos(yr), 0.0, -math.sin(yr)):normalize()

    local moveDir = Vec3(0, 0, 0)
    if not uiBlocking then
        if Input.is_key_down(Key.W) then moveDir = moveDir + fwdXZ end
        if Input.is_key_down(Key.S) then moveDir = moveDir - fwdXZ end
        if Input.is_key_down(Key.A) then moveDir = moveDir - rightXZ end
        if Input.is_key_down(Key.D) then moveDir = moveDir + rightXZ end
    end
    if moveDir:length() > 0.01 then moveDir = moveDir:normalize() end

    -- 检测玩家所在方块是否在水或岩浆中
    local feetBlock = Voxel.get_block(math.floor(pPos.x), math.floor(pPos.y + 0.35), math.floor(pPos.z))
    local sneaking = (not S.isFlying) and (S.isCrouching or ((not uiBlocking) and Input.is_key_down(Key.LeftShift)))
    if sneaking then S.isSprinting = false end

    if S.isFlying then
        cc.movement_mode = CharacterMovementMode.Flying
        cc.sneak_edge_clamp = false
        Physics.set_character_stance(S.player, CharacterStance.Standing)
        local flySpd = S.isSprinting and 14.5 or 9.5
        local flyVy = 0.0
        if not uiBlocking then
            if Input.is_key_down(Key.Space) then flyVy = 6.5
            elseif Input.is_key_down(Key.C) or Input.is_key_down(Key.LeftShift) then flyVy = -6.5 end
        end
        if cc.is_grounded and flyVy < -0.1 then
            S.isFlying = false
        end
        Physics.move_character(S.player, Vec3(moveDir.x * flySpd, flyVy, moveDir.z * flySpd), false)
    elseif feetBlock == B.WATER then
        cc.movement_mode = CharacterMovementMode.Swimming
        cc.sneak_edge_clamp = false
        Physics.set_character_stance(S.player, CharacterStance.Swimming)
        local swimVy = (not uiBlocking and Input.is_key_down(Key.Space)) and 3.8 or -0.55
        Physics.move_character(S.player, Vec3(moveDir.x * 4.4, swimVy, moveDir.z * 4.4), false)
    else
        cc.movement_mode = CharacterMovementMode.Walking
        cc.sneak_edge_clamp = sneaking
        Physics.set_character_stance(S.player, sneaking and CharacterStance.Crouching or CharacterStance.Standing)
        local moveSpeed = sneaking and 2.4 or (S.isSprinting and 8.2 or 5.4)
        local jumpReq = (not uiBlocking) and Input.is_key_down(Key.Space)
        Physics.move_character(S.player, moveDir * moveSpeed, jumpReq)
    end

    if feetBlock == B.LAVA then
        S.lavaTickTimer = S.lavaTickTimer + dt
        if S.lavaTickTimer >= 0.45 then
            S.lavaTickTimer = 0.0
            S.hp = math.max(0, S.hp - 2)
            S.hurtFlash = 0.35
            sfx("pig_hit", 0.65)
            setNotice(tr("notice.lava_burn"), 1.2)
        end
    end
    if S.hurtFlash > 0.0 then
        S.hurtFlash = math.max(0.0, S.hurtFlash - dt)
        local t = S.hurtFlash / 0.35
        Renderer.set_screen_tint(Vec3(1.0, 1.0 - 0.55 * t, 1.0 - 0.55 * t))
    else
        Renderer.set_screen_tint(Vec3(1.0, 1.0, 1.0))
    end

    -- 脚步声与饥饿缓慢消耗
    if moveDir:length() > 0.1 and cc.is_grounded and feetBlock ~= B.WATER then
        S.stepTimer = S.stepTimer + dt
        if S.stepTimer > 0.42 then S.stepTimer = 0.0; sfx("step", 0.38) end
        S.hungerTimer = S.hungerTimer + dt
        if S.hungerTimer > 28.0 and S.hunger > 0 then S.hungerTimer = 0.0; S.hunger = S.hunger - 1 end
    end

    -- 更新主相机位姿（严格匹配实际物理姿态高度 + 防实心/冰块穿墙保护）与弓/疾跑 FOV 缩放
    local targetEye = 1.54
    if cc.stance == CharacterStance.Swimming then
        targetEye = 0.48
    elseif cc.stance == CharacterStance.Crouching then
        targetEye = 1.05
    end
    S.eyeHeight = lerp(S.eyeHeight, targetEye, clamp(dt * 12.0, 0.0, 1.0))
    local eyePos = pPos + Vec3(0, S.eyeHeight, 0)
    local function isSolidBlock(bid)
        return bid ~= B.AIR and bid ~= B.WATER and bid ~= B.LAVA and bid ~= B.TALL_GRASS
           and bid ~= B.RED_FLOWER and bid ~= B.YELLOW_FLOWER and bid ~= B.TORCH
           and bid ~= B.OAK_SAPLING and bid ~= B.SNOW_LAYER
    end
    local camMargin = 0.14
    local ex, ey, ez = math.floor(eyePos.x), math.floor(eyePos.y), math.floor(eyePos.z)
    if isSolidBlock(Voxel.get_block(ex, math.floor(eyePos.y + camMargin), ez)) then
        eyePos.y = math.min(eyePos.y, math.floor(eyePos.y + camMargin) - camMargin)
        ey = math.floor(eyePos.y)
    end
    if isSolidBlock(Voxel.get_block(math.floor(eyePos.x + camMargin), ey, ez)) then
        eyePos.x = math.min(eyePos.x, math.floor(eyePos.x + camMargin) - camMargin)
    end
    if isSolidBlock(Voxel.get_block(math.floor(eyePos.x - camMargin), ey, ez)) then
        eyePos.x = math.max(eyePos.x, math.floor(eyePos.x - camMargin) + 1.0 + camMargin)
    end
    if isSolidBlock(Voxel.get_block(ex, ey, math.floor(eyePos.z + camMargin))) then
        eyePos.z = math.min(eyePos.z, math.floor(eyePos.z + camMargin) - camMargin)
    end
    if isSolidBlock(Voxel.get_block(ex, ey, math.floor(eyePos.z - camMargin))) then
        eyePos.z = math.max(eyePos.z, math.floor(eyePos.z - camMargin) + 1.0 + camMargin)
    end
    local lookDir = getLookDirection()
    S.cam:get_transform().position = eyePos
    S.cam:get_transform():set_euler_deg(Vec3(S.pitchDeg, S.yawDeg, 0.0))
    local camComp = S.cam:get_camera()
    local targetFov = S.bowCharging and (72.0 - S.bowCharge * 12.0) or (S.isSprinting and 82.0 or 72.0)
    camComp.fov = lerp(camComp.fov, targetFov, clamp(dt * 10.0, 0.0, 1.0))

    -- 鼠标左键与右键玩法分发（剑 / 弓 / 镐 / 建筑块 / 火把 / 桶 / 猪排 / 树苗）
    local leftClick = Input.is_mouse_pressed(Mouse.Left)
    local leftDown  = Input.is_mouse_down(Mouse.Left)
    local rightClick = Input.is_mouse_pressed(Mouse.Right)
    local rightDown  = Input.is_mouse_down(Mouse.Right)
    local curSl = S.slots[S.selectedSlot]
    local curDef = curSl and ITEMS[curSl.id] or nil

    if not uiBlocking then
        if leftClick and curDef and curDef.cat == "weapon" then
            trySwordAttack(eyePos, lookDir)
        elseif leftDown and ((not curDef) or curDef.cat ~= "weapon") then
            local hit = Voxel.raycast(eyePos, lookDir, 5.5)
            if hit.hit and hit.block_id ~= B.BEDROCK then
                local bkey = hit.block_x .. "," .. hit.block_y .. "," .. hit.block_z
                if S.mineTarget ~= bkey then S.mineTarget = bkey; S.mineProgress = 0.0 end
                local speedMul = (curDef and curDef.cat == "tool") and curDef.mineSpeed or 1.35
                S.mineProgress = S.mineProgress + dt * speedMul
                S.swingTimer = (S.swingTimer <= 0.0) and S.swingDuration or S.swingTimer
                if S.mineProgress >= 1.0 then
                    Voxel.set_block(hit.block_x, hit.block_y, hit.block_z, B.AIR)
                    wakeNeighborFluids(hit.block_x, hit.block_y, hit.block_z)
                    S.terrainVer = (S.terrainVer or 0) + 1
                    Voxel.sync_to_world()
                    local drop = BLOCK_TO_ITEM[hit.block_id]
                    if not drop and (hit.block_id == B.OAK_LEAVES or hit.block_id == B.SPRUCE_LEAVES) and math.random() < 0.25 then
                        drop = "oak_sapling"
                    end
                    if drop then
                        spawnDroppedItem(Vec3(hit.block_x + 0.5, hit.block_y + 0.45, hit.block_z + 0.5), drop, 1)
                    end
                    spawnBurstAt(Vec3(hit.block_x + 0.5, hit.block_y + 0.5, hit.block_z + 0.5),
                                 Vec4(0.68, 0.66, 0.62, 1.0), Vec4(0.35, 0.35, 0.35, 0.0), 14)
                    sfx("break", 0.85)
                    S.mineProgress = 0.0; S.mineTarget = nil
                end
            else
                S.mineProgress = 0.0; S.mineTarget = nil
            end
        else
            S.mineProgress = 0.0; S.mineTarget = nil
        end

        -- 右键拉弓蓄力与松手射箭
        local demoBowHold = (S.captureDir and S.captureDir ~= "" and S.simFrame >= 7 and S.simFrame <= 12)
        if curDef and curDef.cat == "bow" then
            if (rightDown or demoBowHold) and countItemId("arrow") > 0 then
                S.bowCharging = true
                S.bowCharge = math.min(1.0, S.bowCharge + dt * 1.15)
            elseif S.bowCharging then
                shootArrow(eyePos, lookDir, S.bowCharge)
                S.bowCharging = false; S.bowCharge = 0.0
            end
        else
            S.bowCharging = false; S.bowCharge = 0.0
            if rightClick then handleRightClickUse(eyePos, lookDir) end
        end
    end

    -- 更新第一人称手持模型、挥动动画与刀光
    rebuildHeldModel(curSl and curSl.id or "")
    if S.swingTimer > 0.0 then
        S.swingTimer = math.max(0.0, S.swingTimer - dt)
        if S.swingTimer <= 0.0 and S.slashTrail then S.slashTrail:set_trail_emitting(false) end
    end
    if S.heldParts[1] and World.is_alive(S.heldParts[1]) then
        local sw = (S.swingTimer > 0.0) and math.sin((S.swingTimer / S.swingDuration) * math.pi) or 0.0
        local pullBack = S.bowCharging and (S.bowCharge * 0.14) or 0.0
        local walkBob = (moveDir:length() > 0.1 and cc.is_grounded) and math.sin(Time.elapsed_time() * 9.0) * 0.025 or 0.0
        local tf = S.heldParts[1]:get_transform()
        tf.position = Vec3(0.38 - sw * 0.16, -0.28 + walkBob - sw * 0.12, -0.58 + pullBack - sw * 0.10)
        tf:set_euler_deg(Vec3(-18.0 - sw * 52.0, -14.0 + sw * 35.0, 8.0 - sw * 28.0))
    end

    -- 推进飞行箭矢（重力下坠 + 击中猪 + 命中方块插住）
    for i = #S.arrows, 1, -1 do
        local ar = S.arrows[i]
        ar.age = ar.age + dt
        if ar.age > 8.0 or (not World.is_alive(ar.entity)) then
            if World.is_alive(ar.entity) then World.destroy_entity(ar.entity) end
            table.remove(S.arrows, i)
        elseif not ar.stuck then
            local pos = ar.entity:get_transform().position
            ar.vel = ar.vel + Vec3(0, -12.5, 0) * dt
            local nxt = pos + ar.vel * dt
            local hitPig = false
            for _, pig in ipairs(S.pigs) do
                if not pig.dead and World.is_alive(pig.entity) then
                    local pp = pig.entity:get_transform().position + Vec3(0, 0.45, 0)
                    if (nxt - pp):length() < 0.72 then
                        damagePig(pig, ar.dmg, Vec3(ar.vel.x, 0, ar.vel.z):normalize())
                        World.destroy_entity(ar.entity)
                        table.remove(S.arrows, i)
                        hitPig = true
                        break
                    end
                end
            end
            if not hitPig then
                local vr = Voxel.raycast(pos, ar.vel:normalize(), (nxt - pos):length() + 0.15)
                if vr.hit then
                    ar.stuck = true
                    ar.entity:get_transform().position = pos
                    sfx("place", 0.5)
                else
                    ar.entity:get_transform().position = nxt
                    ar.entity:get_transform():set_euler_deg(Vec3(math.deg(math.asin(clamp(ar.vel:normalize().y, -0.99, 0.99))),
                                                                  math.deg(math.atan(-ar.vel.x, -ar.vel.z)), 0))
                end
            end
        end
    end

    -- 推进种植小树苗成长（成熟长成完整橡树）
    for i = #S.saplings, 1, -1 do
        local sap = S.saplings[i]
        sap.timer = sap.timer - dt
        if sap.timer <= 0.0 then
            if Voxel.get_block(sap.x, sap.y, sap.z) == B.OAK_SAPLING then
                Voxel.set_block(sap.x, sap.y, sap.z, B.AIR)
                placeOakTree(sap.x, sap.y - 1, sap.z)
                S.terrainVer = (S.terrainVer or 0) + 1
                Voxel.sync_to_world()
                spawnBurstAt(Vec3(sap.x + 0.5, sap.y + 2.5, sap.z + 0.5), Vec4(0.35, 0.85, 0.25, 1.0), Vec4(0.2, 0.6, 0.2, 0.0), 18)
                setNotice(tr("notice.sapling_grew"), 2.5)
            end
            table.remove(S.saplings, i)
        end
    end

    -- 推进掉落物物理、堆叠与磁吸拾取 + 流体定期推演
    updateDroppedItems(dt, pPos)
    S.fluidTickTimer = S.fluidTickTimer + dt
    if S.fluidTickTimer >= 0.18 then
        S.fluidTickTimer = 0.0
        Voxel.step_tick(0)
    end

    -- 笨拙简单的测试猪 AI：漫步/发呆/遇障碍转头/受击乱窜
    for _, pig in ipairs(S.pigs) do
        if not pig.dead and World.is_alive(pig.entity) then
            local ptf = pig.entity:get_transform()
            local pp = ptf.position
            pig.stateTimer = pig.stateTimer - dt
            if pig.hurtTimer > 0.0 then pig.hurtTimer = math.max(0.0, pig.hurtTimer - dt) end
            if pig.panicTimer > 0.0 then pig.panicTimer = math.max(0.0, pig.panicTimer - dt) end

            local hurtNow = (pig.hurtTimer > 0.0)
            if hurtNow ~= pig.isHurtTint then
                pig.isHurtTint = hurtNow
                pig.body:get_mesh_renderer().material.base_color = hurtNow and PIG_HURT_COL or PIG_PINK_COL
            end

            if pig.stateTimer <= 0.0 then
                if pig.state == "idle" then
                    pig.state = "walk"
                    pig.yaw = pig.yaw + (math.random() - 0.5) * 2.4
                    pig.stateTimer = 1.6 + math.random() * 2.2
                else
                    pig.state = "idle"
                    pig.stateTimer = 1.2 + math.random() * 2.0
                end
            end

            if pig.state == "walk" or pig.panicTimer > 0.0 then
                local spd = (pig.panicTimer > 0.0) and 3.4 or 1.35
                local dx, dz = -math.sin(pig.yaw), -math.cos(pig.yaw)
                local nx, nz = pp.x + dx * spd * dt, pp.z + dz * spd * dt
                local bx, by, bz = math.floor(nx), math.floor(pp.y + 0.1), math.floor(nz)
                local chunkLoaded = Voxel.has_chunk(math.floor(nx / 16.0), math.floor(nz / 16.0))
                if not chunkLoaded then
                    pig.yaw = pig.yaw + 2.2
                else
                    local nextTopY = Voxel.get_top_solid(bx, bz)
                    local nextTopId = Voxel.get_block(bx, nextTopY, bz)
                    local ahead = Voxel.get_block(bx, by, bz)
                    local aheadUp = Voxel.get_block(bx, by + 1, bz)
                    local dropH = math.floor(pp.y + 0.1) - (nextTopY + 1)
                    if nextTopId == B.WATER or nextTopId == B.LAVA or ahead == B.WATER or ahead == B.LAVA or dropH > 2 then
                        pig.yaw = pig.yaw + 2.2
                    elseif ahead ~= B.AIR and ahead ~= B.TALL_GRASS and aheadUp == B.AIR then
                        pp = Vec3(nx, by + 1.0, nz)
                    elseif isPassableForPig(ahead) then
                        pp = Vec3(nx, pp.y, nz)
                    else
                        pig.yaw = pig.yaw + 1.8
                    end
                end
                pig.walkPhase = pig.walkPhase + dt * (spd * 5.0)
                local swing = math.sin(pig.walkPhase) * 26.0
                pig.legs[1]:get_transform():set_euler_deg(Vec3(swing, 0, 0))
                pig.legs[2]:get_transform():set_euler_deg(Vec3(-swing, 0, 0))
                pig.legs[3]:get_transform():set_euler_deg(Vec3(-swing, 0, 0))
                pig.legs[4]:get_transform():set_euler_deg(Vec3(swing, 0, 0))
            end

            -- 简单重力贴地（按体素列坐标 + terrainVer 缓存地面高度）
            pig.vy = pig.vy - 24.0 * dt
            pp.y = pp.y + pig.vy * dt
            local gx, gz = math.floor(pp.x), math.floor(pp.z)
            local curVer = S.terrainVer or 0
            local groundY = pig.gY
            if gx ~= pig.gX or gz ~= pig.gZ or curVer ~= pig.gVer then
                groundY = -1
                for y = math.floor(pp.y + 0.8), 1, -1 do
                    local id = Voxel.get_block(gx, y, gz)
                    if id ~= B.AIR and id ~= B.TALL_GRASS and id ~= B.RED_FLOWER and id ~= B.YELLOW_FLOWER then
                        groundY = y + 1.0; break
                    end
                end
                pig.gX = gx; pig.gZ = gz; pig.gY = groundY; pig.gVer = curVer
            end
            if groundY > 0 and pp.y <= groundY then pp.y = groundY; pig.vy = 0.0 end
            ptf.position = pp
            ptf:set_euler_deg(Vec3(0, math.deg(pig.yaw), 0))
        end
    end

    updateWildPigSpawning(dt, pPos)
    updateEnvironmentAndWeather(dt)
    Voxel.sync_to_world(1, pPos)
    drawHudAndInventory(leftClick, pPos)

    -- 自动化离屏视觉检查钩子（仅当外部显式注入 MINICRAFT_CAPTURE_DIR 环境变量时触发）
    if S.captureDir and S.captureDir ~= "" then
        if S.simFrame == 4 and not S.captureDone[1] then
            S.captureDone[1] = true
            Renderer.capture_screenshot(S.captureDir .. "/mc_day_vista.png")
        elseif S.simFrame == 7 and not S.captureDone[2] then
            S.captureDone[2] = true
            S.timeOfDay = 0.48; S.isRaining = true; S.selectedSlot = 2; S.bowCharging = true; S.bowCharge = 0.85
        elseif S.simFrame == 11 and not S.captureDone[3] then
            S.captureDone[3] = true
            Renderer.capture_screenshot(S.captureDir .. "/mc_sunset_rain_bow.png")
        elseif S.simFrame == 13 and not S.captureDone[4] then
            S.captureDone[4] = true
            S.bowCharging = false; S.seasonIdx = 4; S.timeOfDay = 0.22; S.isRaining = true; S.invOpen = true
        elseif S.simFrame == 17 and not S.captureDone[5] then
            S.captureDone[5] = true
            Renderer.capture_screenshot(S.captureDir .. "/mc_winter_inventory.png")
        elseif S.simFrame == 19 and not S.captureDone[6] then
            S.captureDone[6] = true
            S.invOpen = false; S.settingsOpen = true; applyLanguage("zh-CN", false)
            setNotice(trf("notice.lang_switched", { lang = "简体中文" }), 3.0)
        elseif S.simFrame == 21 and not S.captureDone[7] then
            S.captureDone[7] = true
            Renderer.capture_screenshot(S.captureDir .. "/mc_settings_zh.png")
        elseif S.simFrame == 23 and not S.captureDone[8] then
            S.captureDone[8] = true
            S.settingsOpen = false; S.seasonIdx = 1; S.isRaining = false; S.timeOfDay = 0.20
            local oceanViewPos = Vec3(-34.0, 44.0, 4.0)
            Physics.teleport_character(S.player, oceanViewPos)
            Voxel.update_streaming(oceanViewPos, 4, 6, 2026, 0, false)
            Voxel.sync_to_world()
            S.yawDeg = 75.0; S.pitchDeg = -22.0
        elseif S.simFrame == 25 and not S.captureDone[9] then
            S.captureDone[9] = true
            Renderer.capture_screenshot(S.captureDir .. "/mc_ocean_vista.png")
        end
    end
end

return M
