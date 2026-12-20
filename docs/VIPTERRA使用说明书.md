# VIPTERRA 3D 游戏引擎中文使用说明书

> 本文档完整说明 **VIPTERRA** 跨平台 3D 游戏引擎的架构分层、全部可执行目标与命令行参数、所有类与组件命名、渲染/物理/音频配置、完整 Lua 脚本 API、编辑器与内置 3D Gizmo、全部 AI 原生 JSON-RPC 2.0 命令以及独立发布游戏导出流程。

---

## 目录

1. [架构总览与构建目标](#1-架构总览与构建目标)
2. [跨平台构建与运行](#2-跨平台构建与运行)
3. [目录与资产命名规范](#3-目录与资产命名规范)
4. [核心模块与 ECS 组件参考（全部 12 类）](#4-核心模块与-ecs-组件参考全部-12-类)
5. [3D PBR 渲染管线与参数配置](#5-3d-pbr-渲染管线与参数配置)
6. [3D 物理与音频系统接口](#6-3d-物理与音频系统接口)
7. [完整 Lua 脚本 API 手册](#7-完整-lua-脚本-api-手册)
8. [编辑器 UI 与内置 3D 变换 Gizmo](#8-编辑器-ui-与内置-3d-变换-gizmo)
9. [AI 原生 JSON-RPC 2.0 命令全集](#9-ai-原生-json-rpc-20-命令全集)
10. [独立发布游戏导出流程](#10-独立发布游戏导出流程)

---

## 1. 架构总览与构建目标

VIPTERRA 严格执行**运行时与编辑器解耦**设计：

| CMake 目标 | 类型 | 说明 | 是否包含编辑器 / ImGui |
| --- | --- | --- | --- |
| `vipterra_core` (`VIPTERRA::Core`) | 静态库 | 核心引擎（Core / Platform / RHI / ECS / Asset / Renderer / Physics / Audio / Script / Runtime） | 否（严禁链接） |
| `vipterra_editor_lib` | 静态库 | 编辑器库（`ImGuiNvrhiBackend` / `TransformGizmo` / `UndoRedo` / `EditorCommandRegistry` / `AiAutomationBridge` / `GameExporter` / `EditorLayer`） | 是 |
| `vipterra_editor` | 可执行文件 | 独立 3D 编辑器（支持 GUI、Batch、Stdio、HTTP 四种模式） | 是 |
| `vipterra_runtime` | 可执行文件 | **纯发布态运行时**（`VIPTERRA_ENABLE_EDITOR=0`, `VIPTERRA_SHIPPING=1`），可直接对外分发 | **否** |
| `vipterra_runtime_dev` | 可执行文件 | 开发态运行时（`VIPTERRA_ENABLE_EDITOR=1`），内嵌编辑器，按 `F1` 开关 | 是 |
| `vipterra_asset_gen` | 可执行文件 | 生成《镜塔回响》全部自研 PBR `.glb`、`.hdr`、`.wav`、`.vprefab` 与 `.vscene` 关卡资产 | 否 |
| `vipterra_unit_tests` | 可执行文件 | 覆盖全部子模块的 `doctest` 单元测试 | 测试链接 |
| `vipterra_integration_tests` | 可执行文件 | 全功能端到端集成测试（真实渲染 + 物理 + 音频 + Lua 全 API + AI 流程 + 游戏导出） | 测试链接 |

---

## 2. 跨平台构建与运行

### 2.1 Windows (Visual Studio 2022)
无需手动安装 LunarG Vulkan SDK（引擎内置动态 `vulkan-1.dll` 加载器、`Vulkan-Headers` 与 `glslang`）。

```powershell
# 若网络通过本地代理访问 GitHub，可先设置会话级代理
# $env:HTTP_PROXY = "http://127.0.0.1:7890"
# $env:HTTPS_PROXY = "http://127.0.0.1:7890"

cmake -S . -B build -G "Visual Studio 17 2022" -A x64 "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
cmake --build build --config Release -- /m
.\build\bin\Release\vipterra_asset_gen.exe
ctest --test-dir build -C Release --output-on-failure
```

### 2.2 Linux / macOS
```bash
# Linux 需确保系统已安装 X11/Wayland 与 ALSA 开发头文件
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build build --config Release --parallel
./build/bin/vipterra_asset_gen
ctest --test-dir build -C Release --output-on-failure
```

### 2.3 可执行文件命令行参数

**独立编辑器 `vipterra_editor`：**
- `--project <path>`：加载指定 `.vipproj` 项目清单
- `--scene <path>`：启动时加载指定 `.vscene` 场景
- `--headless`：以无窗口 Headless 模式启动（适合 CI 或服务器 AI 批处理）
- `--ai-batch <commands.json>`：批量执行 JSON-RPC 指令序列后自动退出（隐含 `--headless`）
- `--ai-out <report.json>`：将 `--ai-batch` 执行结果报告写入文件
- `--ai-stdio`：启用标准输入/输出逐行 JSON-RPC 2.0 服务（隐含 `--headless`）
- `--ai-port <port>`：启动本地 `http://127.0.0.1:<port>/rpc` JSON-RPC 2.0 HTTP 服务

**运行时 `vipterra_runtime` / `vipterra_runtime_dev`：**
- `--project <path>`：项目清单路径（默认 `game.vipproj`）
- `--scene <path>`：覆盖启动场景路径
- `--headless`：无窗口模式
- `--null-audio`：强制使用 `miniaudio` 静音 `null` 后端
- `--smoke-test-frames <N>`：在无窗口模式下运行 N 帧后自动以退出码 `0` 退出（供导出后冒烟校验）

---

## 3. 目录与资产命名规范

| 类别 | 后缀/格式 | 示例 | 说明 |
| --- | --- | --- | --- |
| 项目清单 | `.vipproj` | `game.vipproj` | 定义游戏名、入口场景、默认 HDRI、分辨率与渲染默认参数 |
| 场景文件 | `.vscene` | `assets/scenes/mirror_spire.vscene` | JSON 全量序列化全部实体、12 类组件与 UUID 父子层级 |
| 预制体文件 | `.vprefab` | `assets/prefabs/star_petal.vprefab` | 可复用实体子树模板，实例化时自动重分配新 UUID |
| 3D 模型 | `.gltf` / `.glb` | `assets/models/mv_altar_monument.glb` | 完整保留几何体、法线/切线、层级与 5 张 PBR 贴图 |
| HDRI 环境贴图 | `.hdr` | `assets/hdri/monument_twilight.hdr` | 自研程序化等距柱状投影晨昏 HDR 环境图 |
| 音频文件 | `.wav` / `.mp3` / `.ogg` | `assets/audio/bgm_mirror_spire.wav` | 由 `miniaudio` 统一解码播放 |
| Lua 脚本 | `.lua` | `assets/scripts/mirror_spire_game.lua` | 采用 `snake_case` 命名，支持鼠标/键盘全交互与四幕解谜逻辑 |
| GLSL 着色器 | `.vert` / `.frag` | `assets/shaders/pbr_forward.frag` | Vulkan GLSL 450，启动时通过内嵌 `glslang` 编译为 SPIR-V 并哈希缓存 |

---

## 4. 核心模块与 ECS 组件参考（全部 12 类）

命名空间统一为 `vipterra`（编辑器子模块位于 `vipterra::editor`）。

### 4.1 实体与世界 API（`World`）
- `Entity CreateEntity(name, forcedUuid)`：创建实体（默认自动附加 `TagComponent`、`TransformComponent`、`HierarchyComponent`）
- `void DestroyEntity(entity, recursive = true)`：销毁实体（递增代数防悬垂句柄）
- `bool IsAlive(entity)`：校验实体句柄是否仍存活
- `Entity FindEntityByName(name)` / `FindEntityByUuid(uuid)`
- `bool SetParent(child, newParent)` / `GetParent(entity)` / `GetChildren(entity)`
- `AddComponent<T>` / `HasComponent<T>` / `GetComponent<T>` / `GetOrAddComponent<T>` / `RemoveComponent<T>`
- `Each<Ts...>(fn)` / `View<Ts...>()`

### 4.2 全部 12 类核心组件（`Components.h`）

| 组件类型名 | JSON 组件键名 | 核心字段 |
| --- | --- | --- |
| `TagComponent` | `"Tag"` | `name`, `tag`, `uuid`, `active` |
| `TransformComponent` | `"Transform"` | `position`, `rotation` (四元数), `eulerDegrees`, `scale`, `worldMatrix` |
| `HierarchyComponent` | （自动维护） | `parent`, `children` |
| `CameraComponent` | `"Camera"` | `projectionType` (0=Perspective, 1=Orthographic), `fovDegrees`, `orthoSize`, `nearPlane`, `farPlane`, `isPrimary`, `clearColor` |
| `MeshRendererComponent` | `"MeshRenderer"` | `meshPath`, `primitive` (0=None,1=Cube,2=Sphere,3=Plane,4=Cylinder,5=Capsule), `castShadows`, `receiveShadows`, `visible`, `material` (`PbrMaterialData`) |
| `LightComponent` | `"Light"` | `type` (0=Directional,1=Point,2=Spot), `color`, `intensity`, `range`, `spotInnerAngleDeg`, `spotOuterAngleDeg`, `castShadows`, `shadowBias`, `shadowNormalBias` |
| `EnvironmentComponent` | `"Environment"` | `hdriPath`, `intensity`, `skyboxExposure`, `rotationYawDeg`, `drawSkybox` |
| `RigidBodyComponent` | `"RigidBody"` | `motionType` (0=Static,1=Dynamic,2=Kinematic), `mass`, `linearDamping`, `angularDamping`, `friction`, `restitution`, `gravityFactor`, `useGravity`, `allowSleep`, `initialLinearVelocity`, `initialAngularVelocity` |
| `ColliderComponent` | `"Collider"` | `shapeType` (0=Box,1=Sphere,2=Capsule), `boxHalfExtents`, `sphereRadius`, `capsuleHalfHeight`, `capsuleRadius`, `centerOffset`, `isTrigger` |
| `AudioSourceComponent` | `"AudioSource"` | `clipPath`, `volume`, `pitch`, `minDistance`, `maxDistance`, `loop`, `spatial3D`, `playOnStart` |
| `AudioListenerComponent` | `"AudioListener"` | `isPrimary`, `masterGain` |
| `ScriptComponent` | `"Script"` | `scriptPath`, `inlineSource`, `enabled` |

**`PbrMaterialData` 字段：**
- `name`, `baseColorFactor`, `metallicFactor`, `roughnessFactor`, `emissiveFactor`, `normalScale`, `occlusionStrength`, `alphaCutoff`, `alphaMode` (0=Opaque, 1=Mask, 2=Blend), `doubleSided`
- 5 张标准纹理：`baseColorTexture`, `normalTexture`, `metallicRoughnessTexture`, `occlusionTexture`, `emissiveTexture`

---

## 5. 3D PBR 渲染管线与参数配置

`SceneRenderer` 每帧执行 6 个标准 GPU 渲染阶段：
1. **Shadow Pass**：2048² `D32` 方向光软阴影贴图 + Texel Snapping 抗闪烁。
2. **Depth-Normal Prepass**：输出视图空间法线 `RGBA16F` 与主深度 `D32`。
3. **SSAO + Bilateral Blur Pass**：32 样本半球核 + 4×4 随机旋转噪声 + Range Check + 边缘保持双边滤波。
4. **Main HDR Forward PBR Pass**：`RGBA16F`，完整 Cook-Torrance GGX BRDF + Split-Sum IBL（`envCubemap` 512²、`irradianceMap` 32²、`prefilterMap` 128²×5mip、`brdfLut` 256²）+ 最多 16 盏光源 + 16-tap Poisson PCF 软阴影 + 透明排序。
5. **Skybox & DebugDraw Pass**：Poly Haven HDR 天空盒 + 可选世界网格、碰撞体线框与穿透显示的 3D Gizmo。
6. **Tone Mapping Pass**：`ACES Filmic` / `Reinhard` / `Neutral` + 曝光 + sRGB Gamma 编码输出至 `RGBA8`。

核心设置结构 `RenderSettings`：
- `enableShadows`, `shadowMapResolution`, `shadowOrthoSize`, `shadowBias`
- `enableSSAO`, `ssaoRadius`, `ssaoBias`, `ssaoPower`, `ssaoStrength`
- `enableIBL`, `iblIntensity`, `drawSkybox`
- `tonemapMode` (`TonemapMode::ACES` / `Reinhard` / `Neutral`), `exposure`, `gamma`
- `drawGrid`, `drawColliders`

---

## 6. 3D 物理与音频系统接口

### 6.1 `PhysicsWorld`（JoltPhysics v5.3.0）
- 固定步长默认 `1/60s`（最多 4 子步）。
- 对象层明确区分：`NON_MOVING`（静态）、`MOVING`（动态/运动学）、`TRIGGER`（传感器触发器）。
- 公开接口：`Step`, `ResetBodies`, `SyncBodies`, `DrainEvents`, `SetGravity`, `GetGravity`, `AddForce`, `AddImpulse`, `AddTorque`, `SetLinearVelocity`, `GetLinearVelocity`, `SetAngularVelocity`, `GetAngularVelocity`, `TeleportBody`, `Raycast`, `OverlapSphere`。

### 6.2 `AudioEngine`（miniaudio 0.11.22）
- 默认初始化系统音频后端；若在无声卡 CI / 服务器环境失败，自动降级为 `ma_backend_null` 并输出警告日志。
- 公开接口：`Initialize(preferNullDevice)`, `Update(world)`, `PlayOneShot(clipPath, volume)`, `SetMasterVolume(volume)`, `GetMasterVolume()`, `StopAll()`。

---

## 7. 完整 Lua 脚本 API 手册

所有 Lua API 统一采用 **`snake_case`** 命名。脚本文件返回一个 Lua 表以注册生命周期与物理回调：

```lua
local Player = {}

function Player:on_create() end
function Player:on_start()
    local petal = World.instantiate_prefab("assets/prefabs/star_petal.vprefab", Math.vec3(0, 8, 0), "SpawnedPetal")
    if petal:is_valid() then
        Log.info("已召唤星瓣预制体")
    end
end
function Player:on_update(dt) end
function Player:on_fixed_update(fixed_dt) end
function Player:on_destroy() end
function Player:on_collision_enter(other_entity, contact_point, normal) end
function Player:on_collision_exit(other_entity, contact_point, normal) end
function Player:on_trigger_enter(other_entity, contact_point, normal) end
function Player:on_trigger_exit(other_entity, contact_point, normal) end

return Player
```

### 7.1 模块 API 速查表

| 模块 | 可用函数 / 字段 |
| --- | --- |
| `Math` | `Vec2`, `Vec3`, `Vec4`, `Quat`, `Math.vec2(x,y)`, `Math.vec3(x,y,z)`, `Math.vec4(x,y,z,w)`, `Math.quat_euler(rx,ry,rz)`, `Math.lerp(a,b,t)`, `Math.clamp(v,lo,hi)`, `Math.distance(a,b)` |
| `World` | `create_entity(name)`, `destroy_entity(e)`, `find_entity(name)`, `is_alive(e)`, `entity_count()`, `get_all_entities()`, `set_parent(child,parent)`, `get_parent(e)`, `get_children(e)`, `save_prefab(root,path)`, `instantiate_prefab(path [, pos [, name]])`, `save_scene(path)`, `load_scene(path)` |
| `Entity` | `id()`, `is_valid()`, `get_name()`, `set_name(n)`, `destroy()`, `get_transform()`, `get_tag()`, `add_*/get_*/has_*/remove_*`（覆盖 `camera`, `mesh_renderer`, `light`, `environment`, `rigidbody`, `collider`, `audio_source`, `audio_listener`, `script`） |
| `Physics` | `set_gravity(g)`, `get_gravity()`, `add_force(e,f)`, `add_impulse(e,i)`, `add_torque(e,t)`, `set_linear_velocity(e,v)`, `get_linear_velocity(e)`, `set_angular_velocity(e,v)`, `get_angular_velocity(e)`, `raycast(origin,dir,maxDist)`, `overlap_sphere(center,radius)` |
| `Audio` | `play_oneshot(clip,volume)`, `set_master_volume(v)`, `get_master_volume()`；组件 `AudioSource`: `play()`, `pause()`, `stop()`, `is_playing` |
| `Input` / `Key` | `Input.is_key_down(k)`, `is_key_pressed(k)`, `is_mouse_down(b)`, `get_mouse_position()`, `get_mouse_delta()`；`Key.Space`, `W/A/S/D/Q/E/R/F`, `Escape` |
| `Renderer` | `set_exposure(v)`, `set_tonemap_mode(mode)`, `set_ssao_enabled(en)`, `set_shadows_enabled(en)`, `load_hdri(path)`, `import_gltf(path,name)`, `capture_screenshot(path)` |
| `Time` | `delta_time()`, `fixed_delta_time()`, `elapsed_time()`, `frame_count()`, `set_time_scale(s)` |
| `Log` | `trace(msg)`, `info(msg)`, `warn(msg)`, `error(msg)` |
| 枚举 | `LightType`, `MotionType`, `ColliderShape`, `PrimitiveMesh`, `TonemapMode` |

---

## 8. 编辑器 UI、中文字体与内置 3D 变换 Gizmo

- **跨平台中文字体与高 DPI 支持**：
  - 编辑器启动时通过 `EditorLayer::LoadChineseFont` 自动加载包含完整中文与常用符号的字形图集，并依据系统 DPI 缩放自动调节字号与控件尺寸。
  - 字体查找优先级：
    1. 项目自定义字体：`assets/fonts/NotoSansSC-Regular.ttf` / `assets/fonts/editor_ui.ttf` / `assets/fonts/editor_ui.ttc`
    2. 操作系统自带无衬线中文字体：Windows（`msyh.ttc` 微软雅黑 / `Deng.ttf` / `simhei.ttf`）、macOS（`PingFang.ttc` 苹方 / `STHeiti Medium.ttc`）、Linux（`NotoSansCJK-Regular.ttc` / `wqy-microhei.ttc`）
- **界面面板与默认布局**：首次启动自动按五区专业 DockSpace 排布——顶部工具栏（运行 / 暂停 / 停止 / 单步 / 变换工具 / 局部坐标 / 网格吸附 / 导出发布游戏）、左侧场景层级（Hierarchy）、中央 3D 视口（Viewport）、右侧检视器（Inspector，支持全组件编辑与 `+ 添加组件`）与渲染与资产标签页、底部控制台与 AI 指令（Console & AI RPC）。可在顶部菜单 **视图 -> 重置默认布局** 一键恢复。
- **快捷键**：
  - `W`：平移 Gizmo (`Translate`)
  - `E`：旋转 Gizmo (`Rotate`)
  - `R`：缩放 Gizmo (`Scale`)
  - `Ctrl+Z` / `Ctrl+Y`：撤销 / 重做
  - 右键按住 + `WASD/QE` + `Shift` 加速：自由漫游编辑器相机
  - `F1`：在开发态运行时 `vipterra_runtime_dev` 中显示/隐藏内嵌编辑器

---

## 9. AI 原生 JSON-RPC 2.0 命令全集

所有命令统一采用 `<domain>.<action>` 命名，可通过 `--ai-batch`、`--ai-stdio`、`--ai-port` 或编辑器内 AI 控制台调用。

| 类别 | 命令名 | 功能说明 |
| --- | --- | --- |
| 能力发现 | `editor.describe_capabilities` | 导出全部命令及参数 Schema |
| 生命周期 | `editor.quit` | 请求安全退出编辑器 |
| 场景管理 | `scene.new`, `scene.load`, `scene.save`, `scene.summary` | 新建/加载/保存 `.vscene` 及查询渲染统计 |
| 实体操作 | `entity.create`, `entity.destroy`, `entity.find`, `entity.list`, `entity.inspect`, `entity.set_parent` | 全生命周期实体与层级控制 |
| 组件操作 | `component.add`, `component.set`, `component.get`, `component.remove` | 读写全部 12 类组件 JSON 属性 |
| 资产与渲染 | `asset.import_gltf`, `asset.load_hdri`, `renderer.set_settings`, `renderer.capture_screenshot` | 导入模型、烘焙 IBL、配置 PBR 与截帧 |
| 视角与 Gizmo | `camera.set_editor_view`, `gizmo.set_mode`, `gizmo.select_entity`, `gizmo.apply_delta` | 编辑器视角定位、Gizmo 切换与可撤销增量变换 |
| 撤销重做 | `undo.undo`, `undo.redo` | 操作历史回退/前进 |
| 预制体与脚本 | `prefab.save`, `prefab.instantiate`, `script.attach`, `script.reload`, `script.exec` | 预制体保存/实例化与 Lua 脚本挂载/热重载/即时执行 |
| 仿真控制 | `sim.play`, `sim.pause`, `sim.stop`, `sim.step` | 启停仿真或确定性推进 N 帧物理+脚本 |
| 游戏导出 | `project.export_game` | 一键导出剔除编辑器的独立发布游戏并支持冒烟启动校验 |

**AI 批量调用示例（`commands.json`）：**
```json
[
  { "jsonrpc": "2.0", "id": 1, "method": "scene.new" },
  { "jsonrpc": "2.0", "id": 2, "method": "asset.import_gltf", "params": { "path": "assets/models/mv_altar_monument.glb", "name": "Altar", "position": [0, 0.5, 0] } },
  { "jsonrpc": "2.0", "id": 3, "method": "sim.step", "params": { "frames": 60 } },
  { "jsonrpc": "2.0", "id": 4, "method": "renderer.capture_screenshot", "params": { "path": "preview.png" } },
  { "jsonrpc": "2.0", "id": 5, "method": "project.export_game", "params": { "gameName": "EchoesOfTheMirrorSpire", "entryScene": "assets/scenes/mirror_spire.vscene", "outputDir": "dist/EchoesGame", "smokeTest": true } }
]
```
运行：
```bash
./build/bin/Release/vipterra_editor --headless --ai-batch commands.json --ai-out report.json
```

---

## 10. 独立发布游戏导出流程

1. 确保已编译纯发布态目标 `vipterra_runtime`。
2. 在编辑器顶部工具栏点击 **“导出发布游戏”**，或通过 AI 命令 `project.export_game` 调用。
3. 导出目录将包含：
   - `<GameName>.exe`（或 Linux/macOS 可执行文件）：基于 `vipterra_runtime`，**零编辑器代码与 ImGui 依赖**
   - `game.vipproj`：游戏项目清单
   - `assets/`：全部场景、预制体、模型、Poly Haven HDRI、音频、Lua 脚本与 GLSL 着色器
   - `export_manifest.json`：审计清单（明确标注 `"editorIncluded": false, "shippingBuild": true`）
4. 双击可执行文件或传入 `--smoke-test-frames 5` 即可验证完全脱离编辑器独立运行。
