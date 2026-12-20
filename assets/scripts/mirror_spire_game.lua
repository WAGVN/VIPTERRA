-- ============================================================================
-- 《镜塔回响》(Echoes of the Mirror Spire) —— 主游戏逻辑控制器
-- 融合：等距正交视口、90°空间折叠、埃舍尔像素重合错觉桥、旋转星盘、
--       升降图腾棱柱、回响水晶分身与渡鸦圣殿守卫。
-- ============================================================================

-- 导出给引擎 / 自动化测试 / UI 查询的全局可观测状态
g_mv_victory = false
g_mv_illusion1_used = false
g_mv_illusion2_used = false
g_mv_echo_active = false
g_mv_plate1_active = false
g_mv_plate2_held = false
g_mv_camera_angle = 0
g_mv_rotor_step = 0
g_mv_totem_level = 2
g_mv_hero_node = "Start_0_4"
g_mv_star_petals_spawned = 0

-- 核心实体句柄与动画状态
local S = {
    initialized = false,
    hero = nil,
    echo = nil,
    clickRing = nil,
    crow = nil,
    cam = nil,
    rotorHub = nil,
    northBridge = nil,
    totemLift = nil,
    summitBridge = nil,
    altar = nil,
    plateAzure = nil,
    plateGold = nil,

    -- 机关离散状态与平滑插值状态
    camTarget = nil,
    camAngle = 0,        -- 0: 45°, 1: 135°, 2: 225°, 3: 315°
    camAzDeg = 45.0,
    camTargetAzDeg = 45.0,
    orthoSize = 14.5,
    targetOrthoSize = 14.5,

    rotorStep = 0,       -- 0..3（每步顺时针 -90°）
    rotorYawDeg = 0.0,
    rotorTargetYawDeg = 0.0,

    northY = -2.4,
    northTargetY = -2.4,

    totemLevel = 2,      -- 2 / 4 / 5
    totemY = 2.0,
    totemTargetY = 2.0,

    summitBridgeY = 5.2,
    summitBridgeTargetY = 5.2,

    -- 角色寻路与流畅连续移动状态
    heroNode = "Start_0_4",
    echoNode = nil,
    pathQueue = {},
    isMoving = false,
    moveFrom = nil,
    moveTo = nil,
    moveFromNode = nil,
    moveToNode = nil,
    moveT = 0.0,
    moveSegLen = 1.0,
    moveSpeed = 3.8,
    heroYawDeg = 180.0,
    walkPhase = 0.0,
    stepAudioTimer = 0.0,

    -- 鼠标拖拽视角折叠与悬停高亮
    rightDragging = false,
    rightDragStartX = 0.0,
    rightDragFolded = false,
    lastWindowTitle = "",

    -- 视觉反馈（点击波纹、渡鸦巡逻、星瓣祝祷）
    ringTimer = 0.0,
    crowTime = 0.0,
    victoryTime = 0.0,
    illusion1Notified = false,
    illusion2Notified = false,
    petals = {},
    timeElapsed = 0.0
}

local function set_title_cached(title)
    if S.lastWindowTitle ~= title then
        S.lastWindowTitle = title
        Window.set_title(title)
    end
end

local function lerp_angle_deg(a, b, t)
    local diff = ((b - a + 180.0) % 360.0) - 180.0
    return a + diff * t
end

local function damp_snap(cur, target, k)
    if math.abs(target - cur) <= 0.004 then
        return target
    end
    local v = Math.lerp(cur, target, k)
    if math.abs(target - v) <= 0.004 then
        return target
    end
    return v
end

-- ============================================================================
-- 数学辅助函数（全手动四元数朝向构造，免疫欧拉顺歧义）
-- ============================================================================

local function look_quat_from_dir(forward, upHint)
    local f = forward:normalize()
    local u0 = upHint or Math.vec3(0.0, 1.0, 0.0)
    local r = f:cross(u0):normalize()
    local u = r:cross(f):normalize()
    -- 旋转矩阵列向量为 (r, u, -f)，转换为四元数
    local m00, m01, m02 = r.x, u.x, -f.x
    local m10, m11, m12 = r.y, u.y, -f.y
    local m20, m21, m22 = r.z, u.z, -f.z

    local trace = m00 + m11 + m22
    local w, x, y, z
    if trace > 0.0 then
        local s = math.sqrt(trace + 1.0) * 2.0
        w = 0.25 * s
        x = (m21 - m12) / s
        y = (m02 - m20) / s
        z = (m10 - m01) / s
    elseif (m00 > m11) and (m00 > m22) then
        local s = math.sqrt(1.0 + m00 - m11 - m22) * 2.0
        w = (m21 - m12) / s
        x = 0.25 * s
        y = (m01 + m10) / s
        z = (m02 + m20) / s
    elseif m11 > m22 then
        local s = math.sqrt(1.0 + m11 - m00 - m22) * 2.0
        w = (m02 - m20) / s
        x = (m01 + m10) / s
        y = 0.25 * s
        z = (m12 + m21) / s
    else
        local s = math.sqrt(1.0 + m22 - m00 - m11) * 2.0
        w = (m10 - m01) / s
        x = (m02 + m20) / s
        y = (m12 + m21) / s
        z = 0.25 * s
    end
    return Quat.new(w, x, y, z)
end

local function set_children_visible(entity, visible)
    if not entity or not entity:is_valid() then return end
    local children = World.get_children(entity)
    for _, child in ipairs(children) do
        local mr = child:get_mesh_renderer()
        if mr then
            mr.visible = visible
        end
    end
end

local function rotate_xz_cw_steps(x, z, steps)
    local k = ((steps % 4) + 4) % 4
    if k == 0 then return x, z
    elseif k == 1 then return -z, x
    elseif k == 2 then return -x, -z
    else return z, -x end
end

local function ray_aabb(origin, dir, bmin, bmax)
    local tmin = -1e9
    local tmax = 1e9
    local axes = {
        { origin.x, dir.x, bmin.x, bmax.x },
        { origin.y, dir.y, bmin.y, bmax.y },
        { origin.z, dir.z, bmin.z, bmax.z }
    }
    for _, a in ipairs(axes) do
        local o, d, mn, mx = a[1], a[2], a[3], a[4]
        if math.abs(d) < 1e-6 then
            if o < mn or o > mx then return nil end
        else
            local t1 = (mn - o) / d
            local t2 = (mx - o) / d
            if t1 > t2 then t1, t2 = t2, t1 end
            if t1 > tmin then tmin = t1 end
            if t2 < tmax then tmax = t2 end
            if tmin > tmax then return nil end
        end
    end
    if tmax < 0.0 then return nil end
    return tmin >= 0.0 and tmin or tmax
end

local function ray_sphere(origin, dir, center, radius)
    local oc = origin - center
    local b = oc:dot(dir)
    local c = oc:dot(oc) - radius * radius
    local disc = b * b - c
    if disc < 0.0 then return nil end
    local t = -b - math.sqrt(disc)
    if t >= 0.0 then return t end
    t = -b + math.sqrt(disc)
    return t >= 0.0 and t or nil
end

-- ============================================================================
-- 关卡拓扑图定义：全部静态砖块 + 动态机械/错觉桥
-- ============================================================================

local STATIC_NODES = {
    Start_0_4        = { x = 0,  y = 1,   z = 4  },
    Start_0_3        = { x = 0,  y = 1,   z = 3  },
    Start_L_3        = { x = -1, y = 1,   z = 3  },
    Start_R_3        = { x = 1,  y = 1,   z = 3  },

    West_Gate        = { x = -3, y = 1,   z = 0  },
    West_Plate       = { x = -4, y = 1,   z = 0  },

    North_0_m3       = { x = 0,  y = 1,   z = -3, needsPlate1 = true },
    North_Stair      = { x = 0,  y = 1.5, z = -4, needsPlate1 = true, isStair = true },
    North_0_m5       = { x = 0,  y = 2,   z = -5, needsPlate1 = true },
    North_m1_m5      = { x = -1, y = 2,   z = -5, needsPlate1 = true },
    North_m2_m5      = { x = -2, y = 2,   z = -5, needsPlate1 = true },
    North_m3_m5      = { x = -3, y = 2,   z = -5, needsPlate1 = true },
    North_m3_m4      = { x = -3, y = 2,   z = -4, needsPlate1 = true },

    Mid_IllusionA    = { x = -4, y = 2,   z = -3 },

    Terrace_B        = { x = -2, y = 4,   z = 0  },
    Terrace_M1       = { x = -1, y = 4,   z = 0  },
    Terrace_M2       = { x = 0,  y = 4,   z = 0  },
    Terrace_M3       = { x = 1,  y = 4,   z = 0  },
    Terrace_E        = { x = 2,  y = 4,   z = 0  },
    Terrace_PlateWing= { x = 1,  y = 4,   z = -1 },

    Summit_BridgeD   = { x = 1,  y = 7,   z = 1,  needsPlate2 = true },
    Summit_Gate      = { x = 0,  y = 7,   z = 1  },
    Summit_Altar     = { x = 0,  y = 7,   z = 0  }
}

local ROTOR_LOCAL = {
    Rotor_C   = { lx = 0,  ly = 0, lz = 0 },
    Rotor_S1  = { lx = 0,  ly = 0, lz = 1 },
    Rotor_S2  = { lx = 0,  ly = 0, lz = 2 },
    Rotor_W1  = { lx = -1, ly = 0, lz = 0 },
    Rotor_W2  = { lx = -2, ly = 0, lz = 0 },
    Rotor_Sky = { lx = 3,  ly = 1, lz = 3 }
}

local function is_node_active(id)
    local sn = STATIC_NODES[id]
    if sn then
        if sn.needsPlate1 and not g_mv_plate1_active then return false end
        if sn.needsPlate2 and not g_mv_plate2_held then return false end
        return true
    end
    if ROTOR_LOCAL[id] then return true end
    if id == "TotemLift" then return true end
    return false
end

local function get_node_grid(id)
    local sn = STATIC_NODES[id]
    if sn then return sn.x, sn.y, sn.z end
    local rl = ROTOR_LOCAL[id]
    if rl then
        local rx, rz = rotate_xz_cw_steps(rl.lx, rl.lz, S.rotorStep)
        return rx, 1 + rl.ly, rz
    end
    if id == "TotemLift" then
        return 3, S.totemLevel, 0
    end
    return nil
end

local function get_node_stand_pos(id)
    local gx, gy, gz = get_node_grid(id)
    if not gx then return Math.vec3(0.0, 1.5, 4.0) end
    -- 阶梯顶部中点在 y=2.0；普通方块中心在 gy，顶面在 gy + 0.5
    return Math.vec3(gx, gy + 0.5, gz)
end

local function hero_on_rotor()
    return ROTOR_LOCAL[S.heroNode] ~= nil
end

-- 根据当前实时插值角度 S.rotorYawDeg 计算站在转盘上节点的平滑世界坐标
local function get_node_animated_pos(id)
    local rl = ROTOR_LOCAL[id]
    if rl then
        local rad = math.rad(S.rotorYawDeg)
        local c = math.cos(rad)
        local s = math.sin(rad)
        local rx = rl.lx * c + rl.lz * s
        local rz = -rl.lx * s + rl.lz * c
        return Math.vec3(rx, 1.0 + rl.ly + 0.5, rz)
    end
    if id == "TotemLift" then
        return Math.vec3(3.0, S.totemY + 0.5, 0.0)
    end
    return get_node_stand_pos(id)
end

-- 判断是否为视觉错觉桥边并返回 0 像素接缝分段插值点与朝向
local function get_illusion_seam_pair(a, b)
    if a == "Mid_IllusionA" and b == "Terrace_B" then
        return Math.vec3(-4.0, 2.5, -3.0), Math.vec3(-4.0, 2.5, -2.5),
               Math.vec3(-2.0, 4.5, -0.5), Math.vec3(-2.0, 4.5,  0.0)
    elseif a == "Terrace_B" and b == "Mid_IllusionA" then
        return Math.vec3(-2.0, 4.5,  0.0), Math.vec3(-2.0, 4.5, -0.5),
               Math.vec3(-4.0, 2.5, -2.5), Math.vec3(-4.0, 2.5, -3.0)
    elseif a == "TotemLift" and b == "Summit_BridgeD" then
        return Math.vec3(3.0, 5.5,  0.0), Math.vec3(3.0, 5.5, -0.5),
               Math.vec3(1.0, 7.5,  1.5), Math.vec3(1.0, 7.5,  1.0)
    elseif a == "Summit_BridgeD" and b == "TotemLift" then
        return Math.vec3(1.0, 7.5,  1.0), Math.vec3(1.0, 7.5,  1.5),
               Math.vec3(3.0, 5.5, -0.5), Math.vec3(3.0, 5.5,  0.0)
    end
    return nil
end

local function get_neighbors(id)
    local res = {}
    if not is_node_active(id) then return res end

    local gx, gy, gz = get_node_grid(id)
    if not gx then return res end

    local function add_edge(other)
        if other ~= id and is_node_active(other) then
            res[#res + 1] = other
        end
    end

    -- 1. 转盘自身内部固定拓扑（不含悬空上层的 Rotor_Sky）
    if id == "Rotor_C" then
        add_edge("Rotor_S1")
        add_edge("Rotor_W1")
    elseif id == "Rotor_S1" then
        add_edge("Rotor_C")
        add_edge("Rotor_S2")
    elseif id == "Rotor_S2" then
        add_edge("Rotor_S1")
    elseif id == "Rotor_W1" then
        add_edge("Rotor_C")
        add_edge("Rotor_W2")
    elseif id == "Rotor_W2" then
        add_edge("Rotor_W1")
    end

    -- 2. 所有当前激活节点间基于世界格子四邻接的自动连通（同一高度，或楼梯上下衔接）
    local function try_world_adjacent(other)
        if other == id or not is_node_active(other) then return end
        local ox, oy, oz = get_node_grid(other)
        if not ox then return end
        local dx = math.abs(gx - ox)
        local dz = math.abs(gz - oz)
        local manhattanXZ = dx + dz
        if math.abs(manhattanXZ - 1.0) > 0.05 then return end

        -- Rotor_Sky 高度 y=2，不与 y=1 转盘下臂直连；允许与同高 y=2 的悬崖砖和 North_-2_-3 相连
        local dy = math.abs(gy - oy)
        local stairBridge = (id == "North_Stair" or other == "North_Stair") and (dy <= 0.6)
        if dy < 0.05 or stairBridge then
            add_edge(other)
        end
    end

    for other, _ in pairs(STATIC_NODES) do try_world_adjacent(other) end
    for other, _ in pairs(ROTOR_LOCAL) do try_world_adjacent(other) end
    try_world_adjacent("TotemLift")

    -- 3. 埃舍尔视觉错觉桥 I：方位 0 (45°) + 符文 I 激活 + 转盘于 k=2 (-180°)
    if S.camAngle == 0 and g_mv_plate1_active and S.rotorStep == 2 then
        if id == "Mid_IllusionA" then add_edge("Terrace_B") end
        if id == "Terrace_B" then add_edge("Mid_IllusionA") end
    end

    -- 4. 埃舍尔视觉错觉桥 II：方位 1 (135°) + 图腾升至顶层 5 + 回响分身/艾拉稳压金符文 II
    if S.camAngle == 1 and S.totemLevel == 5 and g_mv_plate2_held then
        if id == "TotemLift" then add_edge("Summit_BridgeD") end
        if id == "Summit_BridgeD" then add_edge("TotemLift") end
    end

    return res
end

local function find_path_bfs(startId, goalId)
    if startId == goalId then return {} end
    if not is_node_active(startId) or not is_node_active(goalId) then return nil end

    local queue = { startId }
    local head = 1
    local parent = { [startId] = false }

    while head <= #queue do
        local cur = queue[head]
        head = head + 1
        if cur == goalId then
            local path = {}
            local trace = goalId
            while trace and trace ~= startId do
                table.insert(path, 1, trace)
                trace = parent[trace]
            end
            return path
        end
        for _, nxt in ipairs(get_neighbors(cur)) do
            if parent[nxt] == nil then
                parent[nxt] = cur
                queue[#queue + 1] = nxt
            end
        end
    end
    return nil
end

-- ============================================================================
-- 机关、状态同步与胜利庆典
-- ============================================================================

local function update_plate_states()
    if S.heroNode == "West_Plate" and not g_mv_plate1_active then
        g_mv_plate1_active = true
        S.northTargetY = 0.0
        Audio.play_oneshot("assets/audio/sfx_plate_activate.wav", 0.85)
        Log.info("[MirrorSpire] 符文 I 激活：北侧阶梯自水底升起！")
    end

    local held2 = (S.heroNode == "Terrace_PlateWing") or (g_mv_echo_active and S.echoNode == "Terrace_PlateWing")
    if held2 ~= g_mv_plate2_held then
        g_mv_plate2_held = held2
        S.summitBridgeTargetY = held2 and 7.0 or 5.2
        if held2 then
            Audio.play_oneshot("assets/audio/sfx_plate_activate.wav", 0.85)
            Log.info("[MirrorSpire] 黄金符文 II 压住：顶层悬臂桥升至圣坛层！")
        end
    end

    -- 错觉桥连通性实时广播（供音效提示与测试统计）
    local ill1 = (S.camAngle == 0 and g_mv_plate1_active and S.rotorStep == 2)
    if ill1 and not S.illusion1Notified then
        S.illusion1Notified = true
        Audio.play_oneshot("assets/audio/sfx_illusion_align.wav", 0.72)
        Log.info("[MirrorSpire] 埃舍尔错觉桥 I 合龙！")
    elseif not ill1 then
        S.illusion1Notified = false
    end

    local ill2 = (S.camAngle == 1 and S.totemLevel == 5 and g_mv_plate2_held)
    if ill2 and not S.illusion2Notified then
        S.illusion2Notified = true
        Audio.play_oneshot("assets/audio/sfx_illusion_align.wav", 0.75)
        Log.info("[MirrorSpire] 埃舍尔错觉桥 II 合龙！")
    elseif not ill2 then
        S.illusion2Notified = false
    end
end

local function trigger_victory()
    if g_mv_victory then return end
    g_mv_victory = true
    S.victoryTime = 0.0
    Audio.play_oneshot("assets/audio/sfx_victory_fanfare.wav", 0.92)
    Window.set_title("VIPTERRA - 《镜塔回响》通关成功！")
    set_title_cached("VIPTERRA - 《镜塔回响》通关成功！")
    Log.info("[MirrorSpire] 艾拉登上星晷圣坛！召唤星瓣祈福雨！")

    -- 动态实例化 star_petal.vprefab 环绕圣坛飞舞
    for i = 1, 12 do
        local ang = (i - 1) * (math.pi * 2.0 / 12.0)
        local r = 1.05 + (i % 3) * 0.28
        local pos = Math.vec3(math.cos(ang) * r, 8.2 + (i % 4) * 0.35, math.sin(ang) * r)
        local petal = World.instantiate_prefab("assets/prefabs/star_petal.vprefab", pos, "StarPetal_" .. tostring(i))
        if petal and petal:is_valid() then
            S.petals[#S.petals + 1] = { entity = petal, angle = ang, radius = r, baseY = pos.y, phase = i * 0.55 }
            g_mv_star_petals_spawned = g_mv_star_petals_spawned + 1
        end
    end
end

local function apply_camera_transform()
    if not S.cam or not S.cam:is_valid() then return end
    local elevRad = math.atan(1.0 / math.sqrt(2.0)) -- atan(1/sqrt(2)) = 35.26439° 严格正交等距仰角
    local azRad = math.rad(S.camAzDeg)
    local ce = math.cos(elevRad)
    local dir = Math.vec3(ce * math.sin(azRad), math.sin(elevRad), ce * math.cos(azRad))
    local camPos = S.camTarget + dir * 28.0
    local tf = S.cam:get_transform()
    tf.position = camPos
    tf.rotation = look_quat_from_dir(S.camTarget - camPos, Math.vec3(0.0, 1.0, 0.0))
    local camComp = S.cam:get_camera()
    if camComp then
        camComp.ortho_size = S.orthoSize
    end
end

local function sync_dynamic_transforms()
    if S.rotorHub and S.rotorHub:is_valid() then
        S.rotorHub:get_transform():set_euler_deg(Math.vec3(0.0, S.rotorYawDeg, 0.0))
    end
    if S.northBridge and S.northBridge:is_valid() then
        S.northBridge:get_transform().position = Math.vec3(0.0, S.northY, 0.0)
    end
    if S.totemLift and S.totemLift:is_valid() then
        local p = Math.vec3(3.0, S.totemY, 0.0)
        S.totemLift:get_transform().position = p
        Physics.teleport_body(S.totemLift, p, S.totemLift:get_transform().rotation)
    end
    if S.summitBridge and S.summitBridge:is_valid() then
        S.summitBridge:get_transform().position = Math.vec3(1.0, S.summitBridgeY, 1.0)
    end
    apply_camera_transform()
end

local function move_hero_to_node(goalId)
    if S.heroNode == goalId and not S.isMoving then return true end
    local startNode = S.isMoving and S.moveToNode or S.heroNode
    local path = find_path_bfs(startNode, goalId)
    if not path then
        Log.warn("[MirrorSpire] 路径尚未连通: " .. tostring(startNode) .. " -> " .. tostring(goalId))
        return false
    end
    S.pathQueue = path
    if goalId == "Terrace_B" and startNode == "Mid_IllusionA" then g_mv_illusion1_used = true end
    if goalId == "Summit_BridgeD" and startNode == "TotemLift" then g_mv_illusion2_used = true end
    for _, stepNode in ipairs(path) do
        if stepNode == "Terrace_B" and S.heroNode == "Mid_IllusionA" then g_mv_illusion1_used = true end
        if stepNode == "Summit_BridgeD" and (S.heroNode == "TotemLift" or startNode == "TotemLift") then g_mv_illusion2_used = true end
    end

    -- 播放点击砖块清脆提示音与水面/石砖指示环动画
    Audio.play_oneshot("assets/audio/sfx_click_tile.wav", 0.55)
    if S.clickRing and S.clickRing:is_valid() then
        local gp = get_node_stand_pos(goalId)
        S.clickRing:get_transform().position = Math.vec3(gp.x, gp.y + 0.03, gp.z)
        S.clickRing:get_transform().scale = Math.vec3(0.4, 0.4, 0.4)
        set_children_visible(S.clickRing, true)
        S.ringTimer = 0.55
    end
    return true
end

-- ============================================================================
-- 玩家操控原语（键盘、鼠标与测试 API 共用）
-- ============================================================================

local function do_rotate_rotor(stepDelta)
    if hero_on_rotor() and not S.isMoving then
        -- 艾拉站在转盘臂上时随转盘协同旋转！保持相对节点，逻辑坐标自然随之旋转
    end
    S.rotorStep = ((S.rotorStep + stepDelta) % 4 + 4) % 4
    S.rotorTargetYawDeg = S.rotorTargetYawDeg - stepDelta * 90.0
    g_mv_rotor_step = S.rotorStep
    Audio.play_oneshot("assets/audio/sfx_rotor_turn.wav", 0.78)
    update_plate_states()
end

local function do_set_camera_angle(deltaOrExact, isExact)
    local newAngle = isExact and ((deltaOrExact % 4 + 4) % 4) or ((S.camAngle + deltaOrExact) % 4 + 4) % 4
    if newAngle == S.camAngle then return end
    local diff = (newAngle - S.camAngle) % 4
    if diff == 3 then diff = -1 end
    S.camAngle = newAngle
    S.camTargetAzDeg = S.camTargetAzDeg - diff * 90.0
    g_mv_camera_angle = S.camAngle
    Audio.play_oneshot("assets/audio/sfx_camera_fold.wav", 0.72)
    update_plate_states()
end

local function do_move_totem(delta)
    local levels = { 2, 4, 5 }
    local idx = 1
    for i, v in ipairs(levels) do if v == S.totemLevel then idx = i end end
    local nxt = math.max(1, math.min(3, idx + delta))
    if nxt == idx then return end
    S.totemLevel = levels[nxt]
    S.totemTargetY = S.totemLevel * 1.0
    g_mv_totem_level = S.totemLevel
    Audio.play_oneshot("assets/audio/sfx_lift_move.wav", 0.76)
    update_plate_states()
end

local function do_toggle_echo()
    if not S.echo or not S.echo:is_valid() then return end
    if g_mv_echo_active then
        g_mv_echo_active = false
        S.echoNode = nil
        S.echo:get_transform().position = Math.vec3(0.0, -10.0, 0.0)
        set_children_visible(S.echo, false)
        Audio.play_oneshot("assets/audio/sfx_echo_place.wav", 0.65)
    else
        if S.isMoving then return end
        g_mv_echo_active = true
        S.echoNode = S.heroNode
        local p = get_node_stand_pos(S.echoNode)
        S.echo:get_transform().position = p
        set_children_visible(S.echo, true)
        Audio.play_oneshot("assets/audio/sfx_echo_place.wav", 0.85)
    end
    update_plate_states()
end

-- ============================================================================
-- 暴露给 C++ 集成测试的确定性控制桥接函数
-- ============================================================================

function mv_api_move_to(nodeId)
    return move_hero_to_node(nodeId)
end

function mv_api_rotate_rotor(stepDelta)
    do_rotate_rotor(stepDelta or 1)
end

function mv_api_set_angle(angleIdx)
    do_set_camera_angle(angleIdx, true)
end

function mv_api_move_totem(delta)
    do_move_totem(delta or 1)
end

function mv_api_toggle_echo()
    do_toggle_echo()
end

function mv_api_instant_sync()
    if not S.initialized then on_start() end
    S.camAzDeg = S.camTargetAzDeg
    S.rotorYawDeg = S.rotorTargetYawDeg
    S.northY = S.northTargetY
    S.totemY = S.totemTargetY
    S.summitBridgeY = S.summitBridgeTargetY
    if #S.pathQueue > 0 then
        local dest = S.pathQueue[#S.pathQueue]
        -- 检视沿途是否跨越了错觉桥
        local prev = S.heroNode
        for _, n in ipairs(S.pathQueue) do
            if (prev == "Mid_IllusionA" and n == "Terrace_B") or (prev == "Terrace_B" and n == "Mid_IllusionA") then
                g_mv_illusion1_used = true
            end
            if (prev == "TotemLift" and n == "Summit_BridgeD") or (prev == "Summit_BridgeD" and n == "TotemLift") then
                g_mv_illusion2_used = true
            end
            prev = n
        end
        S.pathQueue = {}
        S.isMoving = false
        S.heroNode = dest
        g_mv_hero_node = dest
    elseif S.isMoving and S.moveToNode then
        S.isMoving = false
        S.heroNode = S.moveToNode
        g_mv_hero_node = S.moveToNode
    end

    sync_dynamic_transforms()
    if S.hero and S.hero:is_valid() then
        local hp = get_node_stand_pos(S.heroNode)
        S.hero:get_transform().position = hp
        Physics.teleport_body(S.hero, hp, S.hero:get_transform().rotation)
    end
    update_plate_states()
    sync_dynamic_transforms()
    if S.heroNode == "Summit_Altar" then
        trigger_victory()
    end
    World.update_transforms()
end

-- ============================================================================
-- 生命周期回调
-- ============================================================================

function on_start()
    S.hero = World.find_entity("HeroIda")
    S.echo = World.find_entity("EchoAvatar")
    S.clickRing = World.find_entity("ClickRing")
    S.crow = World.find_entity("SentinelCrow")
    S.cam = World.get_primary_camera()
    S.rotorHub = World.find_entity("RotorHub")
    S.northBridge = World.find_entity("NorthBridgeGroup")
    S.totemLift = World.find_entity("TotemLift")
    S.summitBridge = World.find_entity("Summit_BridgeD")
    S.altar = World.find_entity("SummitAltar")
    S.plateAzure = World.find_entity("Plate_Azure")
    S.plateGold = World.find_entity("Plate_Gold")

    S.camTarget = Math.vec3(0.0, 3.0, 0.0)
    set_children_visible(S.echo, false)
    set_children_visible(S.clickRing, false)
    sync_dynamic_transforms()
    set_title_cached("VIPTERRA - 《镜塔回响》(Echoes of the Mirror Spire)")
    S.initialized = true
    Log.info("[MirrorSpire] 主控脚本初始化完成：左键点击寻路/机关 | 右键拖拽或A/D折叠视角 | Q/E转星盘 | W/S升降图腾 | Space放置回响 | 滚轮缩放 | R重置")
end

local function do_reset_level()
    g_mv_victory = false
    g_mv_illusion1_used = false
    g_mv_illusion2_used = false
    g_mv_echo_active = false
    g_mv_plate1_active = false
    g_mv_plate2_held = false
    g_mv_camera_angle = 0
    g_mv_rotor_step = 0
    g_mv_totem_level = 2
    g_mv_hero_node = "Start_0_4"
    g_mv_star_petals_spawned = 0

    S.camAngle = 0
    S.camTargetAzDeg = 45.0
    S.rotorStep = 0
    S.rotorTargetYawDeg = 0.0
    S.northTargetY = -2.4
    S.totemLevel = 2
    S.totemTargetY = 2.0
    S.summitBridgeTargetY = 5.2
    S.heroNode = "Start_0_4"
    S.echoNode = nil
    S.pathQueue = {}
    S.isMoving = false
    S.moveT = 0.0
    S.illusion1Notified = false
    S.illusion2Notified = false

    for _, pt in ipairs(S.petals) do
        if pt.entity and pt.entity:is_valid() then
            World.destroy_entity(pt.entity)
        end
    end
    S.petals = {}
    if S.echo and S.echo:is_valid() then
        S.echo:get_transform().position = Math.vec3(0.0, -10.0, 0.0)
        set_children_visible(S.echo, false)
    end
    set_title_cached("VIPTERRA - 《镜塔回响》(Echoes of the Mirror Spire)")
    Log.info("[MirrorSpire] 关卡状态已重置")
end

local function pick_under_cursor(screenX, screenY)
    local ray = Camera.screen_to_ray(screenX, screenY)
    local bestT = 1e9
    local hitKind = nil
    local hitNode = nil

    -- 1. 优先检测黄金星盘旋钮球体（宽松拾取半径 1.05）
    local wheelT = ray_sphere(ray.origin, ray.direction, Math.vec3(0.0, 0.44, 0.0), 1.05)
    if wheelT and wheelT < bestT then
        bestT = wheelT
        hitKind = "rotor"
    end

    -- 2. 检测图腾下部棱柱体（点击升降图腾）
    local totemColT = ray_aabb(ray.origin, ray.direction,
        Math.vec3(2.48, S.totemY - 1.9, -0.52),
        Math.vec3(3.52, S.totemY + 0.1,  0.52))
    if totemColT and totemColT < bestT then
        bestT = totemColT
        hitKind = "totem_cycle"
    end

    -- 3. 检测全部当前激活建筑方块（取最近视线命中）
    local function test_tiles(tbl)
        for id, _ in pairs(tbl) do
            if is_node_active(id) then
                local gx, gy, gz = get_node_grid(id)
                local t = ray_aabb(ray.origin, ray.direction,
                    Math.vec3(gx - 0.52, gy - 0.52, gz - 0.52),
                    Math.vec3(gx + 0.52, gy + 0.52, gz + 0.52))
                if t and t < bestT then
                    bestT = t
                    hitKind = "tile"
                    hitNode = id
                end
            end
        end
    end
    test_tiles(STATIC_NODES)
    test_tiles(ROTOR_LOCAL)

    local totemTopT = ray_aabb(ray.origin, ray.direction,
        Math.vec3(2.48, S.totemY + 0.12, -0.52),
        Math.vec3(3.52, S.totemY + 0.58,  0.52))
    if totemTopT and totemTopT < bestT then
        bestT = totemTopT
        hitKind = (S.heroNode == "TotemLift") and "totem_cycle" or "tile"
        hitNode = "TotemLift"
    end

    return hitKind, hitNode
end

local function handle_player_input()
    -- 相机 90° 空间折叠
    if Input.is_key_pressed(Key.A) or Input.is_key_pressed(Key.Left) then
        do_set_camera_angle(1, false)
    elseif Input.is_key_pressed(Key.D) or Input.is_key_pressed(Key.Right) then
        do_set_camera_angle(-1, false)
    end
    if Input.is_key_pressed(Key.Num1) then do_set_camera_angle(0, true) end
    if Input.is_key_pressed(Key.Num2) then do_set_camera_angle(1, true) end
    if Input.is_key_pressed(Key.Num3) then do_set_camera_angle(2, true) end
    if Input.is_key_pressed(Key.Num4) then do_set_camera_angle(3, true) end

    -- 中央星盘旋转（Q/E）
    if Input.is_key_pressed(Key.Q) then do_rotate_rotor(-1) end
    if Input.is_key_pressed(Key.E) then do_rotate_rotor(1) end

    -- 东侧图腾升降（W/S 或 Up/Down）
    if Input.is_key_pressed(Key.W) or Input.is_key_pressed(Key.Up) then do_move_totem(1) end
    if Input.is_key_pressed(Key.S) or Input.is_key_pressed(Key.Down) then do_move_totem(-1) end

    -- 回响水晶分身切换（Space）与重置关卡（R）
    if Input.is_key_pressed(Key.Space) then do_toggle_echo() end
    if Input.is_key_pressed(Key.R) then do_reset_level() end

    -- 鼠标滚轮正交缩放（无级调节视距）
    local scroll = Input.get_scroll_delta()
    if math.abs(scroll.y) > 0.01 then
        S.targetOrthoSize = Math.clamp(S.targetOrthoSize - scroll.y * 1.1, 9.5, 19.5)
    end

    -- 鼠标右键水平拖拽折叠视角（纯鼠标亦可畅玩全程）
    local mp = Input.get_mouse_position()
    if Input.is_mouse_pressed(1) then
        S.rightDragging = true
        S.rightDragStartX = mp.x
        S.rightDragFolded = false
    end
    if S.rightDragging and Input.is_mouse_down(1) then
        local dx = mp.x - S.rightDragStartX
        if not S.rightDragFolded and math.abs(dx) > 45.0 then
            do_set_camera_angle(dx > 0.0 and -1 or 1, false)
            S.rightDragStartX = mp.x
            S.rightDragFolded = true
        end
    else
        S.rightDragging = false
        S.rightDragFolded = false
    end

    -- 实时悬停反馈 + 鼠标左键点击拾取
    local hitKind, hitNode = pick_under_cursor(mp.x, mp.y)
    if S.ringTimer <= 0.0 and S.clickRing and S.clickRing:is_valid() then
        local showHover = false
        if hitKind == "tile" and hitNode then
            local startNode = S.isMoving and S.moveToNode or S.heroNode
            if hitNode == startNode or find_path_bfs(startNode, hitNode) then
                local gp = get_node_animated_pos(hitNode)
                S.clickRing:get_transform().position = Math.vec3(gp.x, gp.y + 0.025, gp.z)
                S.clickRing:get_transform().scale = Math.vec3(0.78, 1.0, 0.78)
                showHover = true
            end
        elseif hitKind == "rotor" then
            S.clickRing:get_transform().position = Math.vec3(0.0, 0.44, 0.0)
            S.clickRing:get_transform().scale = Math.vec3(1.12, 1.0, 1.12)
            showHover = true
        elseif hitKind == "totem_cycle" then
            S.clickRing:get_transform().position = Math.vec3(3.0, S.totemY + 0.52, 0.0)
            S.clickRing:get_transform().scale = Math.vec3(0.92, 1.0, 0.92)
            showHover = true
        end
        set_children_visible(S.clickRing, showHover)
    end

    if Input.is_mouse_pressed(0) then
        if hitKind == "rotor" or (hitKind == "tile" and hitNode == "Rotor_C" and S.heroNode == "Rotor_C") then
            do_rotate_rotor(1)
        elseif hitKind == "totem_cycle" then
            if S.totemLevel == 5 then
                do_move_totem(-2)
            else
                do_move_totem(1)
            end
        elseif hitKind == "tile" and hitNode then
            move_hero_to_node(hitNode)
        end
    end
end

function on_update(dt)
    if not S.initialized then return end
    local clampDt = math.min(dt, 0.05)
    S.timeElapsed = S.timeElapsed + clampDt

    handle_player_input()

    -- 1. 机关与摄影机平滑阻尼插值（到达阈值精准吸附归零，静止帧零亚像素抖动）
    local k = 1.0 - math.exp(-12.0 * clampDt)
    local kSlow = 1.0 - math.exp(-6.0 * clampDt)
    S.camAzDeg = damp_snap(S.camAzDeg, S.camTargetAzDeg, k)
    S.orthoSize = damp_snap(S.orthoSize, S.targetOrthoSize, k)
    S.rotorYawDeg = damp_snap(S.rotorYawDeg, S.rotorTargetYawDeg, k)
    S.northY = damp_snap(S.northY, S.northTargetY, kSlow)
    S.totemY = damp_snap(S.totemY, S.totemTargetY, kSlow)
    S.summitBridgeY = damp_snap(S.summitBridgeY, S.summitBridgeTargetY, kSlow)
    sync_dynamic_transforms()

    -- 2. 艾拉恒速连续寻路行走（跨越砖缝不减速卡顿，错觉桥实现 0 像素无缝瞬跃）
    local function start_next_segment(carryDist)
        if S.isMoving or #S.pathQueue == 0 then return false end
        local nextNode = table.remove(S.pathQueue, 1)
        if (S.heroNode == "Mid_IllusionA" and nextNode == "Terrace_B") or
           (S.heroNode == "Terrace_B" and nextNode == "Mid_IllusionA") then
            g_mv_illusion1_used = true
        end
        if (S.heroNode == "TotemLift" and nextNode == "Summit_BridgeD") or
           (S.heroNode == "Summit_BridgeD" and nextNode == "TotemLift") then
            g_mv_illusion2_used = true
        end
        S.moveFromNode = S.heroNode
        S.moveToNode = nextNode
        S.moveFrom = get_node_animated_pos(S.heroNode)
        S.moveTo = get_node_animated_pos(nextNode)
        if get_illusion_seam_pair(S.moveFromNode, S.moveToNode) then
            S.moveSegLen = 1.05
        else
            S.moveSegLen = math.max(0.25, Math.distance(S.moveFrom, S.moveTo))
        end
        S.moveT = (carryDist or 0.0) / S.moveSegLen
        S.isMoving = true
        return true
    end

    if not S.isMoving and #S.pathQueue > 0 then
        start_next_segment(0.0)
    end

    if S.isMoving and S.hero and S.hero:is_valid() then
        local advDist = S.moveSpeed * clampDt
        S.moveT = S.moveT + advDist / math.max(0.25, S.moveSegLen)
        -- 跨过当前砖块后把剩余步距平滑带入下一段，保证连续转弯/爬梯如丝般顺滑
        while S.isMoving and S.moveT >= 1.0 do
            local leftoverDist = (S.moveT - 1.0) * S.moveSegLen
            S.isMoving = false
            S.heroNode = S.moveToNode
            g_mv_hero_node = S.heroNode
            update_plate_states()
            if S.heroNode == "Summit_Altar" then
                trigger_victory()
                leftoverDist = 0.0
            end
            if #S.pathQueue > 0 then
                start_next_segment(leftoverDist)
            else
                S.moveT = 1.0
            end
        end

        if S.isMoving then
            local t = math.min(1.0, S.moveT)
            -- 仅在整段路径的最后半砖柔和收尾减速，中间过程保持稳健恒速
            local evalT = t
            if #S.pathQueue == 0 and t > 0.65 then
                local u = (t - 0.65) / 0.35
                evalT = 0.65 + 0.35 * (1.0 - (1.0 - u) * (1.0 - u))
            end

            local pos
            local faceDir
            local a0, a1, b0, b1 = get_illusion_seam_pair(S.moveFromNode, S.moveToNode)
            if a0 then
                if evalT < 0.5 then
                    local st = evalT * 2.0
                    pos = a0 + (a1 - a0) * st
                    faceDir = a1 - a0
                else
                    local st = (evalT - 0.5) * 2.0
                    pos = b0 + (b1 - b0) * st
                    faceDir = b1 - b0
                end
            else
                local curFrom = get_node_animated_pos(S.moveFromNode)
                local curTo   = get_node_animated_pos(S.moveToNode)
                pos = curFrom + (curTo - curFrom) * evalT
                faceDir = curTo - curFrom
            end

            S.walkPhase = S.walkPhase + clampDt * 2.4
            pos.y = pos.y + math.abs(math.sin(S.walkPhase * math.pi)) * 0.045

            local tf = S.hero:get_transform()
            tf.position = pos
            faceDir.y = 0.0
            if faceDir:length() > 0.01 then
                local targetYaw = math.deg(math.atan(faceDir.x, faceDir.z))
                S.heroYawDeg = lerp_angle_deg(S.heroYawDeg, targetYaw, 1.0 - math.exp(-18.0 * clampDt))
                tf:set_euler_deg(Math.vec3(0.0, S.heroYawDeg, 0.0))
            end
            Physics.teleport_body(S.hero, tf.position, tf.rotation)

            S.stepAudioTimer = S.stepAudioTimer + clampDt
            if S.stepAudioTimer >= 0.23 then
                S.stepAudioTimer = 0.0
                Audio.play_oneshot("assets/audio/sfx_footstep.wav", 0.32)
            end
        elseif S.hero and S.hero:is_valid() then
            local idlePos = get_node_animated_pos(S.heroNode)
            local tf = S.hero:get_transform()
            tf.position = idlePos
            Physics.teleport_body(S.hero, tf.position, tf.rotation)
        end
    elseif S.hero and S.hero:is_valid() then
        -- 站立在可动转盘或升降图腾上时逐帧跟随其真实平滑位置与高度
        local idlePos = get_node_animated_pos(S.heroNode)
        local tf = S.hero:get_transform()
        tf.position = idlePos
        Physics.teleport_body(S.hero, tf.position, tf.rotation)
    end

    -- 3. 渡鸦守卫（沿珊瑚露台轻盈巡逻，回响出现时注视水晶分身）
    if S.crow and S.crow:is_valid() then
        S.crowTime = S.crowTime + clampDt
        local ctf = S.crow:get_transform()
        if g_mv_echo_active and S.echoNode then
            local lookAt = get_node_stand_pos(S.echoNode) - ctf.position
            lookAt.y = 0.0
            if lookAt:length() > 0.05 then
                ctf:set_euler_deg(Math.vec3(0.0, math.deg(math.atan(lookAt.x, lookAt.z)), 0.0))
            end
        else
            local patrol = 0.5 + 0.5 * math.sin(S.crowTime * 1.15)
            local x = Math.lerp(-0.25, 0.85, patrol)
            local hop = math.abs(math.sin(S.crowTime * 4.6)) * 0.045
            ctf.position = Math.vec3(x, 4.5 + hop, -0.30)
            local dirSign = math.cos(S.crowTime * 1.15) >= 0.0 and 90.0 or -90.0
            ctf:set_euler_deg(Math.vec3(0.0, dirSign, 0.0))
        end
        Physics.teleport_body(S.crow, ctf.position, ctf.rotation)
    end

    -- 4. 辅助动画：圣坛星轮自转、回响水晶悬浮、点击波纹扩散
    if S.altar and S.altar:is_valid() then
        local speed = g_mv_victory and 85.0 or 28.0
        S.altar:get_transform():set_euler_deg(Math.vec3(0.0, S.timeElapsed * speed, 0.0))
    end
    if g_mv_echo_active and S.echo and S.echo:is_valid() and S.echoNode then
        local ep = get_node_stand_pos(S.echoNode)
        local etf = S.echo:get_transform()
        etf.position = Math.vec3(ep.x, ep.y + 0.06 * math.sin(S.timeElapsed * 3.0), ep.z)
        etf:set_euler_deg(Math.vec3(0.0, S.timeElapsed * 42.0, 0.0))
    end
    if S.ringTimer > 0.0 and S.clickRing and S.clickRing:is_valid() then
        S.ringTimer = S.ringTimer - clampDt
        local p = 1.0 - math.max(0.0, S.ringTimer / 0.55)
        local sc = Math.lerp(0.45, 1.35, p)
        S.clickRing:get_transform().scale = Math.vec3(sc, 1.0, sc)
        if S.ringTimer <= 0.0 then
            set_children_visible(S.clickRing, false)
        end
    end

    -- 5. 通关星瓣环绕飞舞祝祷
    if g_mv_victory then
        S.victoryTime = S.victoryTime + clampDt
        for _, pt in ipairs(S.petals) do
            if pt.entity and pt.entity:is_valid() then
                local a = pt.angle + S.victoryTime * 0.9
                local y = pt.baseY + 0.25 * math.sin(S.victoryTime * 2.2 + pt.phase)
                local tf = pt.entity:get_transform()
                tf.position = Math.vec3(math.cos(a) * pt.radius, y, math.sin(a) * pt.radius)
                tf:set_euler_deg(Math.vec3(25.0 * math.sin(S.victoryTime * 3.0 + pt.phase), math.deg(a), 15.0))
            end
        end
    end
end

-- 返回 ScriptEngine 模块表（引擎通过 inst.self 调用 on_start / on_update）
local M = {}
function M:on_start()
    on_start()
end
function M:on_update(dt)
    on_update(dt)
end
return M
