# VIPTERRA 3D 游戏引擎

> 跨平台（Windows / macOS / Linux）、生产级、AI 原生可编程 3D 游戏引擎。  
> 基于 **C++17 + CMake + GLFW + NVRHI (Vulkan) + JoltPhysics + miniaudio + Lua 5.4.8 (sol2) + Dear ImGui + Winsock2/BSD Sockets** 构建，全平台**零外部 Vulkan SDK 依赖**。

---

## 仓库并列解耦结构（`engine/` + `games/`）

VIPTERRA 采用**引擎源码与游戏项目彻底并列解耦**的目录架构，并通过 `engine://` 与 `project://` URI 方案解析各自资源：

- `engine/core/`：`vipterra_core` 核心静态库（**严禁**包含任何 `editor/` 代码或 `Dear ImGui` 依赖）
- `engine/editor/`：`vipterra_editor_lib` 与独立编辑器可执行文件 `vipterra_editor`（自研 `ImGuiNvrhiBackend`、3D Gizmo、撤销重做、40+ AI JSON-RPC 命令、独立游戏导出器）
- `engine/runtime/`：`vipterra_runtime` 纯发布态运行时（`VIPTERRA_ENABLE_EDITOR=0`）与 `vipterra_runtime_dev` 开发态运行时（按 `F1` 呼出/隐藏内嵌编辑器）
- `engine/shaders/`：内置 Vulkan GLSL 450 着色器源码（启动时通过内嵌 `glslang` 编译为 SPIR-V 并缓存至 `${VIPTERRA_BINARY_DIR}/shader_cache`）
- `engine/cmake/`：跨平台构建与第三方依赖锁定配置（`Dependencies.cmake`）
- `engine/tests/`：`vipterra_unit_tests` 单元测试与 `vipterra_integration_tests` 全功能端到端集成测试
- `games/`：与 `engine/` 并列的游戏项目目录（引擎仓库默认保持纯净，仅包含 [games/README.md](games/README.md)）

---

## 核心引擎能力（面向 Minecraft 1.14.4 沙盒、开放世界 ARPG 与跨品类商业项目）

- **轻量级稀疏集合 ECS**：32 位 Index + 32 位 Generation 防悬垂句柄、Swap-and-Pop 连续组件池、**27 类核心组件**（含开放世界实例化草海/道具、拖尾刀光、弹簧臂相机、寻路代理、AI 感知、属性集、状态效果、背包槽位等）、UUID 父子层级、`.vscene` 与 `.vprefab` 全量序列化。
- **Blender 全流程资产管线**：
  - 完整 glTF 2.0 / GLB 导入：保留节点层级、5 张标准 PBR 贴图、`COLOR_0` 顶点色与多材质图元；
  - **128 骨骼 GPU 蒙皮、动画事件与 Look-At IK**：`AnimatorComponent`（`CrossFade` 平滑过渡、上半身骨骼遮罩、`AnimNotifyEvent` 帧事件、`hitstopTimer` 顿帧冻结、Head/Aim Look-At IK）、`BoneAttachmentComponent` 骨骼挂点、Morph Targets 变形目标混合；
  - **距离 LOD、视锥剔除与 GPU 硬件实例化**：`LodGroupComponent` 多级网格切换、6 平面 Gribb-Hartmann 视锥剔除与 `InstancedMeshComponent` 单批次渲染数万草丛/植被/道具；
  - 像素风、顶点风动与平铺控制：`PbrMaterialData` 支持 `nearestFilter`、`uvScale`/`uvOffset`、`ShadingModel`（`PBR`/`Toon`/`Unlit`/`Water`）、Toony 阶梯阴影/边缘光/背面法线挤出描边（`outline.vert/.frag`）与顶点风吹摇曳。
- **Minecraft 1.14.4 级体素沙盒与多维度套件**：
  - `Noise` 程序化噪声库：`Perlin2D/3D`、`Simplex2D/3D`、`Fbm2D/3D`、`Ridged3D`、`Cellular2D`；
  - `VoxelWorld` 区块引擎：`16×256×16` 全高度（16 个 16³ Section）、16 位 `meta` 方块状态与方块实体 JSON、生物群系映射、8 种内建方块几何（`FullCube`/`CrossPlant`/`Slab`/`Stair`/`Torch`/`FlatLayer`/`FencePost`/`CustomBox`）、多维度隔离（`SetDimension` 主世界/下界/末地）、计划刻与随机刻（`ScheduleBlockTick`/`StepSimulationTick`）、内置流体求解（无限水源 + 水/岩浆生成黑曜石与圆石）、红石 `0..15` 信号与中继器网络、结构模板捕获/旋转/镜像落盘、6 邻域双通道 BFS 光照（含跨区块边界标脏与昼夜天光倍率 `SetSkyLightMultiplier`）、`SyncToWorld` 实体/Jolt 物理碰撞即时失效重建、Amanatides-Woo 3D DDA 精确 `Raycast` 与 `'VCHK'` V1/V2 RLE 序列化。
- **大世界、多模态角色、载具、寻路 AI 与弹道套件**：
  - **开放世界流式分区（`WorldStreamer`）与双模态 AI 寻路（`NavigationSystem`/`AiSystem`）**：滞回区块加载/卸载预算与大世界浮点原点偏移（`ShiftWorldOrigin`）；3D 体素 A*（步行/游泳/飞行）与 2.5D 地形 `NavGrid` A*（Slope 约束 + 障碍 AABB + String-Pulling 平滑）；行为树（`BtSequence`/`BtSelector`/`BtInverter`/`BtCooldown`）、黑板（`Blackboard`）、视锥感知与仇恨表（`AiPerceptionComponent`）及昼夜 NPC 日程；
  - **地形系统（`TerrainComponent` / `TerrainSystem`）**：支持 Photoshop / Substance 导出的 8/16 位 PNG 高度图、4 层 RGBA Splatmap PBR 混色着色器（`terrain_splat`）与 Jolt `HeightFieldShape` 物理碰撞；
  - **5 模态角色控制器（`CharacterControllerComponent`）**：基于 `JPH::CharacterVirtual`，支持步行/攀爬/滑翔/游泳/飞行切换、土狼跳与跳跃输入缓冲、潜行边缘防跌落（`sneakEdgeClamp`）、跌落距离累计、击退与风场速度叠加，以及站姿/蹲姿/趴姿/游泳姿态高度切换；
  - **4 轮物理载具（`VehicleComponent`）**：基于 `JPH::VehicleConstraint` + `WheeledVehicleController`，含引擎扭矩曲线、变速箱齿轮比、四轮悬架阻尼与手刹漂移；
  - **高精度物理与弹道（`BallisticsSystem`）**：16 位 `collisionLayer`/`collisionMask`、`OverlapSphere`/`OverlapBox`/`OverlapCone` 空间探测、`LinearCast` 高速防穿透 CCD、`hitboxTag` 部位倍率判定与收缩式 `PlayZoneState` 安全区。
- **通用 ARPG 战斗/物品/任务/对话/相机/存档框架**：
  - **`CombatSystem`**：可扩展属性集（`AttributeSetComponent`）、状态效果与元素/标签反应矩阵（`TagReactionDef` + ICD 冷却 + 护盾吸收 + 顿帧 + 击退）；
  - **`InventoryRegistry` / `InventoryComponent`**：有序网格（自动裁边）/无序/工作站合成配方与权重掉落表；
  - **`CameraSystem` (`CameraRigComponent`)**：第一/第三人称弹簧臂防穿墙收缩、锁敌辅助、平滑 FOV 与 Trauma 震屏；
  - **`QuestSystem` & `SaveSystem`**：JSON 分支对话图、前置依赖任务进度树，以及带 FNV-1a 校验和 + 原子写入的版本化槽位与体素区域档案。
- **4 级 CSM HDR 渲染管线、程序化大气天空、刀光与零 ImGui 2D HUD**：
  - **4 级级联阴影（CSM）** `Texture2DArray` 与硬件 `Compare Sampler` 双线性 PCF + Texel Snapping + 远景级联跳帧缓存、Split-Sum IBL 环境烘焙、`R10G10B10A2` 视图法线 + `R8` SSAO 双边滤波、`R11G11B10F` HDR + CAS 锐化 + `renderScale`、**程序化昼夜大气天空**（`ProceduralAtmosphere`，云层/太阳/星空）、指数高度雾、HDR `Bloom`、ACES / Reinhard / Neutral 色调映射，以及 44B 紧凑顶点、`ObjectSSBO`/`BoneSSBO` + `PushConstants` 与自动静态合批；
  - 公告板粒子与丝带刀光拖尾（`TrailRendererComponent`）；
  - **纯 NVRHI 运行时 2D HUD（`UiCanvas`）**：支持矩形、圆形轮廓、`DrawRadialFill` 扇形环冷却/体力槽、九宫格、进度条、BMFont/R8 动态 TTF 文本、裁剪栈与 `WorldToScreen` 投影；
  - 完整键盘/UTF-8 文本输入/手柄轮询/语义动作映射（`Input`），以及 `AudioEngine` 双轨 BGM 交叉淡入淡出。
- **跨平台 UDP 多人联机（`NetworkManager`）与 AI 原生控制**：
  - 基于 Winsock2 / POSIX BSD Sockets 非阻塞 UDP 协议（魔数 `'VTNT'`），支持 `UnreliableSequenced` 频道与 `ReliableOrdered` 32 位 ACK 位图重传 + 64KB 自动分片重组、客户端快照插值（`SnapshotInterpolator`）与服务端延迟补偿回溯（`LagCompensator`）；
  - 完整 Lua 5.4.8 + sol2 绑定（新增 `Navigation`/`AI`/`Combat`/`Inventory`/`Quest`/`Save`/`Streamer`/`CameraRig` 等模块）与 **50+ 个结构化 AI JSON-RPC 2.0 命令**。

---

## 快速构建与测试

```bash
# 1. 配置项目（CMake 4.x 需传入策略下限 3.5；全平台免外部 Vulkan SDK）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5

# 2. 编译全部 8 个目标（Windows MSVC / Linux / macOS 通用）
cmake --build build --config Release --parallel

# 3. 运行单元测试、全功能集成测试与性能基准套件
ctest --test-dir build -C Release --output-on-failure
./build/bin/Release/vipterra_benchmarks --json-out bench_report.json
```

### 创建并运行你的游戏

```bash
# 通过 AI Batch 或编辑器在 games/MyGame 创建新项目后启动：
./build/bin/Release/vipterra_editor --project games/MyGame/project.vipproj
./build/bin/Release/vipterra_runtime --project games/MyGame/project.vipproj
```

---

## 文档索引

- [VIPTERRA 开发规范（AGENTS.md）](AGENTS.md)
- [游戏项目目录与工作流指南（games/README.md）](games/README.md)
- [VIPTERRA 中文使用说明书](docs/VIPTERRA使用说明书.md)
