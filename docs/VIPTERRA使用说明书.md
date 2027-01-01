# VIPTERRA 3D 游戏引擎中文使用说明书

> 本文档完整说明 **VIPTERRA** 跨平台 3D 游戏引擎的 `engine/` 与 `games/` 并列解耦架构、全部构建目标与命令行参数、Blender 与 Adobe Creative Cloud 资产工作流、全部 27 类 ECS 组件、渲染与特效管线（4 级 CSM / Toon / 描边 / GPU 实例化 / 大气天空 / 刀光）、体素（MC 1.14.4 级）/地形/多模态角色/载具/弹道/寻路 AI/开放世界流式/战斗与物品/UI/网络子系统、完整 Lua 脚本 API、中文编辑器与 50+ 条 AI 原生 JSON-RPC 2.0 命令以及独立发布游戏导出流程。

---

## 目录

1. [架构总览与构建目标](#1-架构总览与构建目标)
2. [跨平台构建与命令行参数](#2-跨平台构建与命令行参数)
3. [目录布局与 Blender / Adobe 资产规范](#3-目录布局与-blender--adobe-资产规范)
4. [核心模块与 ECS 组件参考（全部 27 类）](#4-核心模块与-ecs-组件参考全部-27-类)
5. [3D PBR 渲染管线、特效与纯 NVRHI 2D HUD](#5-3d-pbr-渲染管线特效与纯-nvrhi-2d-hud)
6. [体素世界、物理（角色/载具/弹道）、音频与 UDP 联机](#6-体素世界物理角色载具弹道音频与-udp-联机)
7. [完整 Lua 脚本 API 手册](#7-完整-lua-脚本-api-手册)
8. [中文编辑器 UI、DPI 适配与内置 3D 变换 Gizmo](#8-中文编辑器-uidpi-适配与内置-3d-变换-gizmo)
9. [AI 原生 JSON-RPC 2.0 命令全集](#9-ai-原生-json-rpc-20-命令全集)
10. [独立发布游戏导出流程](#10-独立发布游戏导出流程)

---

## 1. 架构总览与构建目标

VIPTERRA 采用 **`engine/`（引擎本体）与 `games/`（游戏项目）并列解耦** 结构，运行时与编辑器彻底隔离：

| CMake 目标 | 类型 | 说明 | 是否包含编辑器 / ImGui |
| --- | --- | --- | --- |
| `vipterra_core` (`VIPTERRA::Core`) | 静态库 | 核心引擎（Core / Platform / RHI / ECS / Animation / Voxel / Terrain / Renderer / Physics / Ballistics / Audio / UiCanvas / Net / Script / Runtime） | 否（严禁链接） |
| `vipterra_editor_lib` | 静态库 | 编辑器库（`ImGuiNvrhiBackend` / `TransformGizmo` / `UndoRedo` / `EditorCommandRegistry` / `AiAutomationBridge` / `GameExporter` / `EditorLayer`） | 是 |
| `vipterra_editor` | 可执行文件 | 独立 3D 编辑器（支持 GUI、Batch、Stdio、HTTP 四种模式） | 是 |
| `vipterra_runtime` | 可执行文件 | **纯发布态运行时**（`VIPTERRA_ENABLE_EDITOR=0`, `VIPTERRA_SHIPPING=1`），可直接对外分发 | **否** |
| `vipterra_runtime_dev` | 可执行文件 | 开发态运行时（`VIPTERRA_ENABLE_EDITOR=1`），内嵌编辑器，按 `F1` 开关 | 是 |
| `vipterra_cook` | 可执行文件 | 离线资产烘焙与区域存档诊断工具（`cook-tex` / `cook-mesh` / `inspect-region` / `migrate-region`） | **否** |
| `vipterra_pack` | 可执行文件 | 单文件发布打包器（`--runtime` + `--project` → 一个双击即玩的自包含 exe，支持 `--inspect` 校验） | **否** |
| `vipterra_unit_tests` | 可执行文件 | 覆盖核心模块（数学噪声、ECS、骨骼动画、体素、地形/角色/载具/弹道、UI/粒子/UDP 网络等）的 `doctest` 单元测试 | 测试链接 |
| `vipterra_integration_tests` | 可执行文件 | 全功能端到端集成测试（Blender 蒙皮与挂点 + 地形 + 体素 + 角色/载具 + 弹道/毒圈 + 雾/Bloom/粒子/HUD + UDP 网络 + 中文编辑器 UI + 游戏导出与纯发布冒烟校验） | 测试链接 |
| `vipterra_benchmarks` | 可执行文件 | CPU 与 Headless GPU 5 次重复性能基准与回归门禁工具（支持 `--cpu-only`、`--check-thresholds`、`--compare-baseline`） | 否 |

---

## 2. 跨平台构建与命令行参数

### 2.1 Windows (Visual Studio 2022)
无需手动安装 LunarG Vulkan SDK（引擎内置动态 `vulkan-1.dll` 加载器、`Vulkan-Headers` 与 `glslang`）。

```powershell
# 若网络通过本地代理访问 GitHub，可先设置会话级代理
# $env:HTTP_PROXY = "http://127.0.0.1:7890"
# $env:HTTPS_PROXY = "http://127.0.0.1:7890"

cmake -S . -B build -G "Visual Studio 17 2022" -A x64 "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### 2.2 Linux / macOS
```bash
# Linux 需确保系统已安装 X11/Wayland 与 ALSA 开发头文件
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### 2.3 可执行文件命令行参数

**独立编辑器 `vipterra_editor`：**
- `--project <path>`：加载指定 `.vipproj` 项目清单并设置 `project://` 根目录
- `--scene <path>`：启动时加载指定 `.vscene` 场景
- `--headless`：以无窗口 Headless 模式启动（支持离线渲染与自动化测试）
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

## 3. 目录布局与 Blender / Adobe 资产规范

- `engine://` URI：始终指向 `engine/` 内置目录（如内置着色器 `engine/shaders/`）。
- `project://` URI：指向当前激活游戏的项目根目录（如 `games/MyGame/`）。

| 类别 | 后缀/格式 | 制作工具与约定 | 说明 |
| --- | --- | --- | --- |
| 项目清单 | `.vipproj` | 文本 JSON | 定义游戏名、入口场景、默认 HDRI、窗口分辨率与渲染默认参数 |
| 场景文件 | `.vscene` | 编辑器 / JSON | JSON 全量序列化全部实体、27 类组件、UUID 父子层级、骨骼绑定与弹簧臂相机目标 |
| 预制体文件 | `.vprefab` | 编辑器 / JSON | 可复用实体子树模板（武器、载具、建筑、敌人等），实例化时自动重分配新 UUID |
| 3D 模型 | `.gltf` / `.glb` | **Blender** glTF 2.0 导出 | 支持静态与骨骼蒙皮（`JOINTS_0`/`WEIGHTS_0`、最多 128 骨骼）、关键帧动画、Morph Targets、`COLOR_0` 顶点色与 5 张 PBR 贴图 |
| 贴图与图集 | `.png` / `.jpg` | **Photoshop / Substance 3D** | 支持 PBR 贴图（支持 `nearestFilter` 最近邻像素风）、方块图集（可配合网格参数切分）、8/16 位灰度高度图、4 层 RGBA Splatmap 与九宫格 UI 纹理 |
| 2D UI 字体 | `.png` + `.json` | **BMFont / Photoshop** | 供 `UiCanvas::LoadBitmapFont` 加载自定义 HUD / 菜单高清位图字体；未加载时内置 `8×8` ASCII 位图字体 |
| HDRI 环境贴图 | `.hdr` | Radiance HDR | 支持任意等距柱状投影 HDR 环境图，实时 GPU 烘焙 Split-Sum IBL |
| 音频文件 | `.wav` / `.mp3` / `.ogg` | **Adobe Audition** | 由 `miniaudio` 解码，按总线（`SFX`/`Music`/`Voice`/`Ambient`）混音并支持 3D 距离衰减 |
| Lua 脚本 | `.lua` | Lua 5.4 | 统一采用 `snake_case` API 命名，安全沙盒捕获运行时错误 |
| GLSL 着色器 | `.vert` / `.frag` | `engine/shaders/` | Vulkan GLSL 450，内嵌 `glslang` 编译为 SPIR-V 并缓存至 `${VIPTERRA_BINARY_DIR}/shader_cache` |

---

## 4. 核心模块与 ECS 组件参考（全部 27 类）

命名空间统一为 `vipterra`（编辑器子模块位于 `vipterra::editor`）。

### 4.1 实体与世界 API（`World`）
- `Entity CreateEntity(name, forcedUuid)`：创建实体（默认自动附加 `TagComponent`、`TransformComponent`、`HierarchyComponent`）
- `void DestroyEntity(entity, recursive = true)`：销毁实体（递增代数防悬垂句柄）
- `bool IsAlive(entity)` / `FindEntityByName(name)` / `FindEntityByUuid(uuid)`
- `bool SetParent(child, newParent)` / `GetParent(entity)` / `GetChildren(entity)`
- `AddComponent<T>` / `HasComponent<T>` / `GetComponent<T>` / `GetOrAddComponent<T>` / `RemoveComponent<T>`
- `Each<Ts...>(fn)` / `View<Ts...>()`

### 4.2 全部 27 类核心组件（`engine/core/include/vipterra/ecs/Components.h`）

| 组件类型名 | JSON 键名 | 核心字段 |
| --- | --- | --- |
| `TagComponent` | `"Tag"` | `name`, `tag`, `uuid`, `active` |
| `TransformComponent` | `"Transform"` | `position`, `rotation`, `eulerDegrees`, `scale`, `worldMatrix` |
| `HierarchyComponent` | （自动维护） | `parent`, `children` |
| `CameraComponent` | `"Camera"` | `projectionType` (0=Perspective,1=Orthographic), `fovDegrees`, `orthoSize`, `nearPlane`, `farPlane`, `isPrimary`, `clearColor` |
| `MeshRendererComponent` | `"MeshRenderer"` | `meshPath`, `primitive`, `castShadows`, `receiveShadows`, `visible`, `material` (`PbrMaterialData`) |
| `LightComponent` | `"Light"` | `type` (0=Directional,1=Point,2=Spot), `color`, `intensity`, `range`, `spotInnerAngleDeg`, `spotOuterAngleDeg`, `castShadows`, `shadowBias`, `shadowNormalBias` |
| `EnvironmentComponent` | `"Environment"` | `hdriPath`, `intensity`, `skyboxExposure`, `rotationYawDeg`, `drawSkybox` |
| `RigidBodyComponent` | `"RigidBody"` | `motionType` (0=Static,1=Dynamic,2=Kinematic), `mass`, `linearDamping`, `angularDamping`, `friction`, `restitution`, `gravityFactor`, `useGravity`, `allowSleep`, `enableCCD`, `initialLinearVelocity`, `initialAngularVelocity` |
| `ColliderComponent` | `"Collider"` | `shapeType` (0=Box,1=Sphere,2=Capsule,3=Cylinder,4=Mesh,5=HeightField), 尺寸字段, `meshAssetKey`, `centerOffset`, `isTrigger`, `collisionLayer`, `collisionMask`, `hitboxTag` |
| `AudioSourceComponent` | `"AudioSource"` | `clipPath`, `volume`, `pitch`, `minDistance`, `maxDistance`, `loop`, `spatial3D`, `playOnStart`, `bus` (`AudioBus`), `rolloff` (`AudioRolloff`), `rolloffFactor` |
| `AudioListenerComponent` | `"AudioListener"` | `isPrimary`, `masterGain` |
| `ScriptComponent` | `"Script"` | `scriptPath`, `inlineSource`, `enabled` |
| `AnimatorComponent` | `"Animator"` | `currentClip`, `currentTime`, `playbackSpeed`, `loop`, `playing`, `nextClip`, `blendDuration`, `blendElapsed`, `upperBodyClip`, `upperBodyTime`, `upperBodyWeight`, `upperBodyRootBone`, `morphWeights` |
| `BoneAttachmentComponent` | `"BoneAttachment"` | `targetEntity`, `targetUuid`, `boneName`, `localPosition`, `localRotationEuler`, `localScale` |
| `LodGroupComponent` | `"LodGroup"` | `levels` (`meshKey`, `maxDistance`), `cullDistance` |
| `CharacterControllerComponent` | `"CharacterController"` | `standingHeight`, `crouchingHeight`, `proneHeight`, `radius`, `mass`, `maxSlopeAngleDeg`, `maxStrength`, `stairStepUp`, `jumpSpeed`, `stance` (`Standing`/`Crouching`/`Prone`), `isGrounded`, `velocity`, `collisionLayer`, `collisionMask` |
| `VehicleComponent` | `"Vehicle"` | `chassisHalfExtents`, `mass`, `maxEngineTorque`, `maxRpm`, `minRpm`, `wheelRadius`, `wheelWidth`, `wheelBase`, `trackWidth`, `suspensionMinLength`, `suspensionMaxLength`, `suspensionFrequency`, `suspensionDamping`, `maxSteerAngleDeg`, `maxBrakeTorque`, `maxHandBrakeTorque`, `throttle`, `steer`, `brake`, `handbrake`, `speedKmh`, `rpm`, `currentGear` |
| `TerrainComponent` | `"Terrain"` | `heightmapPath`, `splatmapPath`, `layerTextures[4]`, `layerTilings[4]`, `sizeX`, `sizeZ`, `maxHeight`, `resolution`, `collisionLayer`, `collisionMask` |
| `ParticleEmitterComponent` | `"ParticleEmitter"` | `texturePath`, `emitRate`, `maxParticles`, `minLifetime`, `maxLifetime`, `startSize`, `endSize`, `startSpeed`, `gravity`, `coneAngleDeg`, `startColor`, `endColor`, `additive`, `loop`, `playing`, `localSpace` |
| `InstancedMeshComponent` | `"InstancedMesh"` | `meshPath`, `primitive`, `material`, `transforms`, `colors`, `castShadows`, `receiveShadows`, `visible` |
| `TrailRendererComponent` | `"TrailRenderer"` | `texturePath`, `width`, `lifetime`, `minVertexDistance`, `startColor`, `endColor`, `additive`, `emitting`, `points` |
| `CameraRigComponent` | `"CameraRig"` | `mode`, `targetEntity`, `targetUuid`, `lockOnTarget`, `pivotOffset`, `armLength`, `minArmLength`, `maxArmLength`, `yawDeg`, `pitchDeg`, `targetFov`, `shakeTrauma` |
| `NavAgentComponent` | `"NavAgent"` | `moveSpeed`, `stoppingDistance`, `autoMove`, `hasPath`, `waypoints`, `currentWaypoint` |
| `AiPerceptionComponent` | `"AiPerception"` | `sightRange`, `sightFovDeg`, `leashDistance`, `targetTag`, `activeScheduleRole`, `currentScheduleActivity`, `threatTable`, `primaryTarget`, `outOfLeash` |
| `AttributeSetComponent` | `"AttributeSet"` | `baseValues`, `modifiers`, `shieldAmount`, `invulnerableTimer` |
| `StatusEffectComponent` | `"StatusEffect"` | `effects`, `icdTimers` |
| `InventoryComponent` | `"Inventory"` | `slots`, `capacity`, `currencies` |

**`PbrMaterialData` 扩展字段：**
- `name`, `shadingModel` (`PBR`/`Toon`/`Unlit`/`Water`), `baseColorFactor`, `metallicFactor`, `roughnessFactor`, `emissiveFactor`, `normalScale`, `occlusionStrength`, `alphaCutoff`, `alphaMode` (0=Opaque, 1=Mask, 2=Blend), `doubleSided`, `nearestFilter`, `uvScale`, `uvOffset`
- Toon / 描边 / 风动 / 水体参数：`toonRampThreshold`, `toonRampSmoothness`, `toonShadowColor`, `rimColor`, `rimPower`, `rimIntensity`, `outlineWidth`, `outlineColor`, `windStrength`, `windSpeed`, `waterWaveSpeed`, `waterWaveScale`
- 5 张标准纹理：`baseColorTexture`, `normalTexture`, `metallicRoughnessTexture`, `occlusionTexture`, `emissiveTexture`

---

## 5. 3D PBR 渲染管线、特效与纯 NVRHI 2D HUD

`SceneRenderer` 每帧执行以下完整 GPU 渲染流程：
1. **4-Cascade CSM Shadow Pass** (`shadow_depth.vert/.frag` + `instanced_shadow.vert` + `terrain_splat`)：4 层 `D32` `Texture2DArray` 级联软阴影（配合 `ObjectSSBO`/`BoneSSBO` + `PushConstants`、Texel Snapping、Cascade 2/3 跳帧缓存与 TerrainPatch 裁剪）。
2. **Depth-Normal Prepass** (`depth_normal.vert/.frag` + `instanced_depth_normal.vert`)：输出视图空间编码法线（优先 `R10G10B10A2_UNORM`）与主深度 `D32`（跳过 `AlphaMode::Mask` 镂空材质避免预通道错误遮挡）。
3. **SSAO + Bilateral Blur Pass**：半球核 + 4×4 旋转噪声 + 透视解析线性 Z 重建 + 边缘保持双边滤波（优先 `R8_UNORM`，开启时按需分配）。
4. **Main HDR Forward + Clustered Forward+ + Outline + Terrain + Fog Pass** (`pbr_forward` / `instanced_pbr` / `cluster_cull.comp` / `outline` / `terrain_splat`)：优先 `R11G11B10_FLOAT`，6 平面 Gribb-Hartmann 视锥剔除 + `256×144` CPU Hi-Z 遮挡剔除、LOD、`VIPTERRA_SHADING_MODEL` 特化变体（`PBR`/`Toon`/`Unlit`/`Water`）、背面法线挤出描边、`castShadows` 分组持久静态合批 + GPU Indirect / 硬件实例化、硬件 `Compare Sampler` 8/4/2/2-tap PCF、硬件 `SRGBA8_UNORM` 解码、4 层地形稀疏权重 Splatting 与 `16×9×24` 分簇光照（最高 256 盏点/聚光灯）。
5. **Skybox + DebugDraw + Particle & Trail Pass**：支持 HDRI 立方体贴图与 `ProceduralAtmosphere` 程序化昼夜大气天空（云层/太阳盘/夜间星空）、网格/碰撞体/3D Gizmo，以及 CPU 模拟的 GPU 公告板粒子与丝带刀光拖尾（`TrailRendererComponent`）。
6. **TAA, Bloom & Tonemap Post-Process Pass** (`taa_resolve.frag` -> `bloom.frag` -> `tonemap.frag`)：Halton 抖动 TAA（YCoCg 历史裁剪与相机切换重置）、Bright-Pass 提取 + 高斯模糊、`ACES` / `Reinhard` / `Neutral` 色调映射、5-tap CAS 锐化、饱和度/对比度、暗角与屏幕染色（支持 `renderScale` 内部缩放与基于全帧墙钟耗时的迟滞动态分辨率）。
7. **Pure-NVRHI 2D HUD Pass** (`ui_canvas.vert/.frag` + `UiCanvas`)：原生分辨率绘制、零 ImGui 依赖的扁平顶点批次渲染，支持 `R8_UNORM` 动态 TTF 字形图集、`DrawRadialFill`、`DrawCircleOutline` 与 `WorldToScreen` 投影。

核心设置 `RenderSettings`：
- 画质与缩放：`qualityPreset` (`Low`/`Medium`/`High`/`Ultra`/`Custom`)、`renderScale`、`sharpenStrength`、`enableDynamicResolution`、`targetFrameMs`
- 阴影与 SSAO：`enableShadows`, `shadowMapResolution`, `csmCascadeCount`, `shadowOrthoSize`, `shadowBias`, `enableSSAO`, `ssaoHalfResolution`, `ssaoSampleCount`, `ssaoRadius`, `ssaoBias`, `ssaoPower`, `ssaoStrength`
- IBL 与色调映射：`enableIBL`, `iblIntensity`, `drawSkybox`, `tonemapMode`, `exposure`, `gamma`
- 雾效与后期特效：`enableFog`, `fogColor`, `fogDensity`, `fogStart`, `fogHeightFalloff`, `enableBloom`, `bloomThreshold`, `bloomIntensity`, `vignetteIntensity`, `screenTint`
- 辅助绘制：`drawGrid`, `drawColliders`

---

## 6. 体素世界、物理（角色/载具/弹道）、音频与 UDP 联机

- **`Noise`（`vipterra/math/Noise.h`）**：`Perlin2D/3D`, `Simplex2D/3D`, `Fbm2D/3D`, `Ridged3D`, `Cellular2D`。
- **`VoxelWorld`（`vipterra/voxel/VoxelWorld.h`）**：
  - `16×256×16` 区块（16 个 16³ Section）、`meta` 16 位方块状态、`blockEntities` JSON 数据、生物群系、多维度隔离（`SetDimension` 主世界/下界/末地）与 V1/V2 `RLE` 二进制 `'VCHK'` 区块序列化；
  - 8 种内建方块几何（全立方体/十字植物/半砖/楼梯/火把/雪层或红石薄层/连接栅栏/自定义包围盒）、`ScheduleBlockTick`/`StepSimulationTick`（计划刻与随机刻）、`StepFluidAt`（无限水与水+岩浆反应）、`UpdateRedstoneNetwork`（0..15 红石与中继器）与结构模板旋转镜像落盘；
  - 双通道 6 邻域 BFS 光照（含跨区块边界标脏与昼夜天光倍率 `SetSkyLightMultiplier`）、`SyncToWorld`（含非立方体 `cutoutEntity` 与物理 `InvalidateBody` 即时刷新）、Amanatides-Woo 3D DDA 精确 `Raycast`。
- **`NavigationSystem` / `AiSystem` / `WorldStreamer`**：
  - `FindVoxelPath`（体素 3D A* 步行/游泳/飞行）与 `NavGrid`（2.5D 地形网格 A* + String-Pulling 平滑）及 `NavAgentComponent` 自动转向追踪；
  - `AiSystem` 行为树与黑板、视锥感知与仇恨衰减/脱战牵引、NPC 昼夜日程；`WorldStreamer` 分区滞回流式加载与 `ShiftWorldOrigin` 大世界浮点原点偏移。
- **通用 ARPG / 沙盒玩法系统与音频**：
  - `CombatSystem`（属性修改器 + 元素/标签反应矩阵 + ICD + 顿帧 + 击退）、`InventoryRegistry`（有序/无序/工作站合成配方与权重掉落表）、`CameraSystem`（弹簧臂避障与震屏）、`QuestSystem`（分支对话图 + 依赖任务树）、`SaveSystem`（CRC32 校验 + 负载上限校验 + Schema 迁移注册表 + 原子写盘）与 `RegionPersistence`（`.vreg` 统一区域增量原子持久化与崩溃恢复）；
  - `AudioEngine` 在 5 路总线与 3D 音效基础上新增双轨 BGM `PlayMusic` / `CrossFadeMusic` / `StopMusic`。
- **`PhysicsWorld`（JoltPhysics v5.3.0）**：
  - 支持 16 位 `collisionLayer` / `collisionMask` 位掩码碰撞过滤与 `LinearCast` 高速防穿透 CCD；
  - 集成 `JPH::CharacterVirtual`（防穿透内体、斜坡检测、自动上台阶与头顶净空校验站/蹲/趴切换）与 `JPH::VehicleConstraint`（4 轮悬架与扭矩/转向/手刹控制）；
  - 公开 `Step`, `Raycast`（含掩码过滤）, `SphereCast`, `OverlapSphere`, `MoveCharacter`, `SetCharacterStance`, `SetVehicleControls`, `DrainEvents`。
- **`BallisticsSystem`（`vipterra/physics/BallisticsSystem.h`）**：
  - 支持高速步枪弹丸亚步长积分（阻尼 + 重力 + 命中体 `hitboxTag` 伤害倍率计算）、弹性抛物线爆炸手雷与动态收缩 `PlayZoneState`（安全区实时半径/中心插值与圈外伤害判定）。
- **`AudioEngine`（miniaudio 0.11.22）**：
  - 支持 5 路独立音量总线（`Master`, `SFX`, `Music`, `Voice`, `Ambient`）及 `PlayOneShot3D` 空间衰减（`Inverse` / `Linear` / `Exponential`），无声卡环境自动降级 `ma_backend_null`。
- **`NetworkManager` & `ReplicationSystem`（`vipterra/net/NetworkManager.h`, `vipterra/net/ReplicationSystem.h`）**：
  - 跨平台非阻塞 UDP 套接字（魔数 `'VTNT'`），支持 4 字节 Cookie Challenge 握手、令牌桶限速、ChaCha20-Poly1305 PSK AEAD 加密、`UnreliableSequenced` 与 `ReliableOrdered`（**64 位 SACK 位掩码**、自动重传与 64KB 分片重组）、`ByteWriter`/`ByteReader`、客户端 `SnapshotInterpolator` 与服务端 `LagCompensator` 历史姿态回溯，以及 `ReplicationServer`/`ReplicationClient` 空间 AOI、优先级预算增量同步与预测和解。

---

## 7. 完整 Lua 脚本 API 手册

所有 Lua API 统一采用 **`snake_case`** 命名，支持 `on_create`, `on_start`, `on_update(dt)`, `on_fixed_update(fixed_dt)`, `on_destroy`, `on_collision_enter/exit`, `on_trigger_enter/exit` 生命周期回调。

| 模块 | 可用函数 / 字段 |
| --- | --- |
| `Math` | `Vec2`, `Vec3`, `Vec4`, `Quat`, `vec2`, `vec3`, `vec4`, `quat_euler`, `lerp`, `clamp`, `distance` |
| `World` | `create_entity`, `destroy_entity`, `find_entity`, `is_alive`, `entity_count`, `get_all_entities`, `set_parent`, `get_parent`, `get_children`, `save_prefab`, `instantiate_prefab`, `save_scene`, `load_scene` |
| `Entity` | `id`, `is_valid`, `get_name`, `set_name`, `destroy`, `get_transform`, `get_tag`, `add_*/get_*/has_*/remove_*`（核心组件）；动画与骨骼挂点：`play_anim(clip [,loop,speed])`, `crossfade_anim(clip, dur [,loop])`, `set_upper_body_anim(clip, weight, rootBone)`, `set_morph_weight(idx, weight)`, `attach_to_bone(target, boneName, localPos)` |
| `Physics` | `set_gravity`, `get_gravity`, `add_force`, `add_impulse`, `add_torque`, `set_linear_velocity`, `get_linear_velocity`, `set_angular_velocity`, `get_angular_velocity`, `teleport_body`, `raycast`, `raycast_masked`, `sphere_cast`, `overlap_sphere`, `move_character`, `set_character_stance`, `is_character_grounded`, `control_vehicle`, `get_vehicle_speed_kmh` |
| `Noise` | `perlin2d`, `perlin3d`, `simplex2d`, `simplex3d`, `fbm2d`, `fbm3d`, `ridged3d`, `cellular2d` |
| `Voxel` | `build_default_atlas`, `configure_atlas`, `set_block`, `get_block`, `get_sun_light`, `get_block_light`, `generate_chunk`, `update_streaming`, `sync_to_world`, `raycast`, `clear` |
| `Terrain` | `sample_height(entity, x, z)`, `sample_normal(entity, x, z)`, `rebuild()` |
| `Ballistics` | `fire_bullet(origin, dir [,speed,dmg,instigator])`, `throw_grenade(origin, dir, speed, radius, dmg)`, `start_zone_shrink(targetCenter, targetRadius, duration, dps)`, `is_inside_zone(pos)`, `get_zone_radius()`, `drain_hits()` |
| `Particles` | `emit_burst(entity, count)` |
| `UI` | `draw_rect`, `draw_rect_outline`, `draw_texture`, `draw_nine_slice`, `draw_progress_bar`, `draw_crosshair`, `draw_text`, `measure_text`, `load_font`, `push_clip_rect`, `pop_clip_rect`, `hit_test_rect` |
| `Net` | `start_server(port [,maxClients])`, `connect(host, port)`, `disconnect()`, `send_reliable(msg)`, `send_unreliable(msg)`, `broadcast_reliable(msg)`, `broadcast_unreliable(msg)`, `get_role()`, `get_bound_port()`, `get_peer_count()` |
| `Audio` | `play_oneshot`, `play_oneshot_3d(clip, pos, vol, pitch, minD, maxD, bus)`, `set_master_volume`, `get_master_volume`, `set_bus_volume(bus, v)`, `get_bus_volume(bus)` |
| `Input` / `Key` | `is_key_down`, `is_key_pressed`, `is_mouse_down`, `is_mouse_pressed`, `is_mouse_released`, `get_mouse_position`, `get_mouse_delta`, `get_scroll_delta`, `get_window_size`, `set_cursor_locked(locked)`, `is_cursor_locked()` |
| `Camera` / `Window` | `Camera.screen_to_ray(x, y)`, `Window.set_title(title)` |
| `Renderer` | `set_exposure`, `set_tonemap_mode`, `set_ssao_enabled`, `set_shadows_enabled`, `load_hdri`, `import_gltf`, `capture_screenshot`, `set_fog`, `set_bloom`, `set_vignette`, `set_screen_tint` |
| `Navigation` | `find_voxel_path`, `set_nav_target`, `stop_agent` |
| `AI` | `register_schedule`, `query_schedule`, `set_bb_string`, `set_bb_number`, `get_bb_string`, `get_bb_number`, `add_threat` |
| `Combat` | `register_reaction`, `apply_status`, `apply_damage` |
| `Inventory` | `register_item`, `add_item`, `remove_item`, `count_item`, `craft` |
| `CameraRig` | `add_shake` |
| `Quest` | `register_quest`, `start_quest`, `update_objective`, `get_state` |
| `Save` | `save_json`, `load_json`, `save_voxel_region`, `load_voxel_region` |
| `Streamer` | `configure`, `bind_prefab`, `shift_origin`, `loaded_count` |
| `Time` / `Log` | `Time`: `delta_time`, `fixed_delta_time`, `elapsed_time`, `frame_count`, `set_time_scale`；`Log`: `trace`, `info`, `warn`, `error` |
| 枚举 | `LightType`, `MotionType`, `ColliderShape`, `CharacterStance`, `MovementMode`, `ShadingModel`, `CameraRigMode`, `QuestState`, `AudioBus`, `PrimitiveMesh`, `ProjectionType`, `TonemapMode` |

---

## 8. 中文编辑器 UI、DPI 适配与内置 3D 变换 Gizmo

- **跨平台中文字体与 Headless 支持**：自动按 DPI 缩放字号并加载项目自定义字体或操作系统自带中文无衬线字体（Windows `msyh.ttc` 等），且支持无窗口模式下离线渲染完整编辑器 Dockspace 画面。
- **全功能检视器（Inspector）与渲染面板**：支持全部 27 类组件属性实时编辑、`+ 添加组件`（含 `Animator`、`BoneAttachment`、`LodGroup`、`CharacterController`、`Vehicle`、`Terrain`、`ParticleEmitter`）、体积雾/Bloom/暗角实时调参。
- **快捷键**：`W` 平移 / `E` 旋转 / `R` 缩放、`Ctrl+Z` / `Ctrl+Y` 撤销重做、右键 + `WASD/QE` + `Shift` 漫游、`F1` 切换 `vipterra_runtime_dev` 内嵌编辑器。

---

## 9. AI 原生 JSON-RPC 2.0 命令全集

| 类别 | 命令名 | 功能说明 |
| --- | --- | --- |
| 能力发现 | `editor.describe_capabilities` | 导出全部命令及参数 Schema |
| 生命周期 | `editor.quit` | 请求安全退出编辑器 |
| 项目管理 | `project.create_game`, `project.export_game` | 在 `games/<name>` 创建空白工程脚手架，或打包不含编辑器的纯发布游戏 |
| 场景管理 | `scene.new`, `scene.load`, `scene.save`, `scene.summary` | 新建/加载/保存 `.vscene` 及查询渲染统计 |
| 实体操作 | `entity.create`, `entity.destroy`, `entity.find`, `entity.list`, `entity.inspect`, `entity.set_parent` | 全生命周期实体与层级控制 |
| 组件操作 | `component.add`, `component.set`, `component.get`, `component.remove` | 读写全部 27 类组件 JSON 属性 |
| 资产与渲染 | `asset.import_gltf`, `asset.load_hdri`, `renderer.set_settings`, `renderer.capture_screenshot` | 导入模型、烘焙 IBL、配置 PBR/雾/Bloom 与截帧 |
| 动画控制 | `anim.play`, `anim.crossfade` | 播放目标实体骨骼动画或平滑过渡 |
| 体素与地形 | `voxel.generate_chunk`, `voxel.set_block`, `voxel.get_block`, `voxel.raycast`, `terrain.sample_height` | 区块生成、方块读写与 3D DDA 拾取 / 地形采样 |
| 弹道与网络 | `ballistics.fire`, `zone.shrink`, `net.status` | 物理子弹发射、安全区收缩控制与联机状态查询 |
| 视角与 Gizmo | `camera.set_editor_view`, `gizmo.set_mode`, `gizmo.select_entity`, `gizmo.apply_delta` | 编辑器视角定位、Gizmo 切换与可撤销增量变换 |
| 撤销重做 | `undo.undo`, `undo.redo` | 操作历史回退/前进 |
| 预制体与脚本 | `prefab.save`, `prefab.instantiate`, `script.attach`, `script.reload`, `script.exec` | 预制体保存/实例化与 Lua 脚本挂载/热重载/即时执行 |
| 开放世界与体素扩展 | `voxel.set_block_state`, `voxel.step_tick`, `voxel.set_dimension` | 设置带 16 位 meta 的方块状态、推进一步体素模拟刻（流体/红石/计划刻/随机刻）、切换主世界/下界/末地维度 |
| 天空、寻路与 ARPG | `renderer.set_sky_atmosphere`, `nav.find_voxel_path`, `combat.register_reaction`, `combat.apply_damage`, `quest.update_objective`, `save.write_slot` | 配置程序化大气天空与天光倍率、体素 3D A* 寻路、注册元素/标签反应与伤害结算、推进任务目标与原子存档写入 |
| 仿真控制 | `sim.play`, `sim.pause`, `sim.stop`, `sim.step` | 启停仿真或确定性推进 N 帧 |

---

## 10. 独立发布游戏导出流程

### 10.1 文件夹式导出（编辑器）

1. 确保已编译纯发布态目标 `vipterra_runtime`。
2. 在编辑器顶部工具栏点击 **“导出发布游戏”**，或通过 AI 命令 `project.export_game` 调用。
3. 导出目录将包含：
   - `<GameName>.exe`（或 Linux/macOS 可执行文件）：基于 `vipterra_runtime`，**零编辑器代码与 ImGui 依赖**
   - `game.vipproj`（或 `project.vipproj`）：游戏项目清单
   - `assets/`：全部场景、预制体、模型、贴图、HDRI、音频与 Lua 脚本
   - `engine/shaders/`：内置运行时 GLSL 着色器
   - `export_manifest.json`：审计清单（明确标注 `"editorIncluded": false, "shippingBuild": true`）
4. 双击可执行文件或传入 `--smoke-test-frames 5` 即可验证完全脱离编辑器独立运行。

### 10.2 单文件 exe 整合包（推荐对外分发）

1. 编译 `MiniCraftHost`（`VIPTERRA_ENABLE_EDITOR=0`、`VIPTERRA_SHIPPING=1` 的无控制台 GUI 发布宿主）与 `vipterra_pack`。
2. 执行 `vipterra_pack --runtime <MiniCraftHost.exe> --project <游戏目录> --output <MiniCraft.exe> --game-name MiniCraft --game-version 0.1.0`。
3. 输出的 `MiniCraft.exe` 在正常 PE 文件末尾携带“资源数据 + JSON 索引 + 发布包尾标”。它内嵌全部 `assets/`、游戏清单与 `engine/shaders/`，目标机器无需附带资源目录、着色器目录或 VC++ 运行库。
4. 首次双击时，发布版运行时按 FNV-1a 逐文件校验并释放资源到 `%LOCALAPPDATA%\VIPTERRA\<游戏名>\`，随后仅从该隔离目录解析资源；之后启动复用校验通过的文件。玩家存档位于同目录的 `saves/`，重复启动或覆盖升级 exe 不会删除存档。
5. `vipterra_pack --inspect <MiniCraft.exe>` 可只读校验包尾标、索引校验和、资源范围和内容摘要；`MiniCraft.exe --smoke-test-frames 20` 可无窗口冒烟并返回退出码。

MiniCraft 的一键构建脚本为 `games/MiniCraft/package-release.ps1`，完整说明见 `docs/MiniCraft单文件发布说明.md`。
