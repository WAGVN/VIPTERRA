# VIPTERRA 3D 游戏引擎

> 跨平台（Windows / macOS / Linux）、生产级、AI 原生可编程 3D 游戏引擎。  
> 基于 **C++17 + CMake + GLFW + NVRHI (Vulkan) + JoltPhysics + miniaudio + Lua 5.4.8 (sol2) + Dear ImGui + Winsock2/BSD Sockets** 构建，全平台**零外部 Vulkan SDK 依赖**。

---

## 仓库并列解耦结构（`engine/` + `games/`）

VIPTERRA 采用**引擎源码与游戏项目彻底并列解耦**的目录架构，并通过 `engine://` 与 `project://` URI 方案解析各自资源：

- `engine/core/`：`vipterra_core` 核心静态库（**严禁**包含任何 `editor/` 代码或 `Dear ImGui` 依赖）
- `engine/tools/`：`vipterra_cook` 离线资产烘焙与区域存档诊断工具，以及 `vipterra_pack` 单文件发布打包器（把纯发布运行时、游戏资源与着色器追加封装为一个 exe，均仅链接 `vipterra_core`，无 `editor/`/`ImGui` 依赖）
- `engine/editor/`：`vipterra_editor_lib` 与独立编辑器可执行文件 `vipterra_editor`（自研 `ImGuiNvrhiBackend`、3D Gizmo、撤销重做、40+ AI JSON-RPC 命令、独立游戏导出器）
- `engine/runtime/`：`vipterra_runtime` 纯发布态运行时（`VIPTERRA_ENABLE_EDITOR=0`）与 `vipterra_runtime_dev` 开发态运行时（按 `F1` 呼出/隐藏内嵌编辑器）
- `engine/shaders/`：内置 Vulkan GLSL 450 着色器源码（启动时通过内嵌 `glslang` 编译为 SPIR-V 并缓存至 `${VIPTERRA_BINARY_DIR}/shader_cache`）
- `engine/cmake/`：跨平台构建与第三方依赖锁定配置（`Dependencies.cmake`）
- `engine/tests/`：`vipterra_unit_tests` 单元测试、`vipterra_integration_tests` 全功能端到端集成测试与 `vipterra_benchmarks` 性能基准套件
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
  - **开放世界流式分区（`WorldStreamer`）与双模态 AI 寻路（`NavigationSystem`/`AiSystem`）**：异步 `JobSystem` 分区加载与预算控制（`StreamBudget`）、2 级 HLOD 代理、DataLayers 分层开关、统一 `.vreg` 原子区域持久化（CRC32 + 崩溃恢复）与全子系统双精度大世界浮点原点偏移（`ShiftWorldOrigin`）；3D 体素 A*（步行/游泳/飞行，支持异步寻路）与 2.5D 地形多层 `StreamingNavWorld` + RVO 人群避障；行为树（`BtSequence`/`BtSelector`/`BtInverter`/`BtCooldown`/`BtParallel`/`BtRepeater`/`BtTimeout`）、增量空间感知网格、视锥感知与仇恨表（`AiPerceptionComponent`）及昼夜 NPC 日程；
  - **分块 LOD 地形（`TerrainComponent` / `TerrainSystem`）**：支持 8/16 位 PNG 高度图、4×4 km 多分块 4 级 LOD + 裙边防裂缝、4 层 RGBA Splatmap PBR 混色着色器（`terrain_splat`）与异步 Jolt `HeightFieldShape` 物理碰撞；
  - **5 模态角色控制器（`CharacterControllerComponent`）**：基于 `JPH::CharacterVirtual`，支持步行/攀爬/滑翔/游泳/飞行切换、土狼跳与跳跃输入缓冲、潜行边缘防跌落（`sneakEdgeClamp`）、跌落距离累计、击退与风场速度叠加，以及站姿/蹲姿/趴姿/游泳姿态高度切换；
  - **4 轮物理载具（`VehicleComponent`）**：基于 `JPH::VehicleConstraint` + `WheeledVehicleController`，含引擎扭矩曲线、变速箱齿轮比、四轮悬架阻尼与手刹漂移；
  - **高精度物理与弹道（`BallisticsSystem`）**：16 位 `collisionLayer`/`collisionMask`、`OverlapSphere`/`OverlapBox`/`OverlapCone` 空间探测、`LinearCast` 高速防穿透 CCD、`hitboxTag` 部位倍率判定与收缩式 `PlayZoneState` 安全区。
- **通用 ARPG 战斗/物品/任务/对话/相机/存档框架**：
  - **`CombatSystem`**：可扩展属性集（`AttributeSetComponent`）、状态效果与元素/标签反应矩阵（`TagReactionDef` + ICD 冷却 + 护盾吸收 + 顿帧 + 击退）；
  - **`InventoryRegistry` / `InventoryComponent`**：有序网格（自动裁边）/无序/工作站合成配方与权重掉落表；
  - **`CameraSystem` (`CameraRigComponent`)**：第一/第三人称弹簧臂防穿墙收缩、锁敌辅助、平滑 FOV 与 Trauma 震屏；
  - **`QuestSystem` & `SaveSystem` / `RegionPersistence`**：JSON 分支对话图、前置依赖任务进度树，以及带 CRC32 校验 + 负载上限流式校验 + Schema 迁移注册表的版本化槽位（`SaveSystem`）与统一 `.vreg` 区域持久化（`RegionArchive`）。
- **4 级 CSM HDR 渲染管线、Clustered Forward+、CPU Hi-Z 与 TAA**：
  - **4 级级联阴影（CSM）** `Texture2DArray` 与硬件 `Compare Sampler` 双线性 PCF + Texel Snapping + 完整缓存失效键（含移动投射体追踪）、**Clustered Forward+**（`16×9×24` 分簇，最高 256 盏点/聚光灯）、`256×144` CPU Hi-Z 遮挡剔除、GPU Indirect 静态绘制、`castShadows` 分组持久零重传自动静态合批、动态蒙皮骨骼保守 AABB 剔除、Halton 抖动 TAA（YCoCg 历史裁剪与镜头切换重置）、Split-Sum IBL、`R10G10B10A2` 视图法线 + `R8` SSAO 双边滤波、`R11G11B10F` HDR + CAS 锐化 + 含迟滞滞回的全帧墙钟动态分辨率缩放、**程序化昼夜大气天空**（`ProceduralAtmosphere`）、指数高度雾、HDR `Bloom`、ACES / Reinhard / Neutral 色调映射，以及 LRU CPU/GPU 纹理与网格内存预算淘汰；
  - 公告板粒子与丝带刀光拖尾（`TrailRendererComponent`）；
  - **纯 NVRHI 运行时 2D HUD（`UiCanvas`）**：支持矩形、圆形轮廓、`DrawRadialFill` 扇形环冷却/体力槽、九宫格、进度条、BMFont/R8 动态 TTF 文本、裁剪栈与 `WorldToScreen` 投影；
  - 完整键盘/UTF-8 文本输入/手柄轮询/语义动作映射（`Input`），以及 `AudioEngine` 双轨 BGM 交叉淡入淡出。
- **跨平台 UDP 多人联机（`NetworkManager` / `ReplicationSystem`）与 AI 原生控制**：
  - 基于 Winsock2 / POSIX BSD Sockets 非阻塞 UDP 协议（魔数 `'VTNT'`），支持 4 字节 Cookie Challenge 握手、令牌桶限速、ChaCha20-Poly1305 PSK AEAD 加密、`UnreliableSequenced` 频道与 `ReliableOrdered` **64 位 SACK 位图**重传 + 64KB 自动分片重组；内置权威复制竖切片（`ReplicationServer` 空间网格 AOI + 优先级累加 + 每 tick 字节预算 + 基线差分 + `LagCompensator` 回溯，`ReplicationClient` 本地预测/和解 + `SnapshotInterpolator`）；
  - 完整 Lua 5.4.8 + sol2 绑定（新增 `Navigation`/`AI`/`Combat`/`Inventory`/`Quest`/`Save`/`Streamer`/`CameraRig` 等模块）与 **50+ 个结构化 AI JSON-RPC 2.0 命令**。

---

## 已验证能力矩阵（诚实状态）

| 能力域 | 状态 | 实测边界与未实现项 |
| --- | --- | --- |
| 稀疏集合 ECS + DAG `JobSystem` | **已验证** | `JobGraph` 拓扑调度 + 环拒绝 + `DispatchBatch` 无 future 零堆分配；Jolt 物理复用全局池 |
| 体素 `16×256×16` + 光照 + 原子持久化 | **已验证** | 竖直边界标脏、`.vreg` CRC32 原子替换与崩溃恢复；编辑器无独立体素笔刷面板 |
| 开放世界流式 + 分块 LOD 地形 | **竖切片已验证** | 20 km 2 级 HLOD + `DataLayer` + 4×4 km 4-LOD 地形 + 异步 Jolt 高度场；无可视化 World Partition 编辑器编排面板 |
| Vulkan/NVRHI HDR 渲染管线 | **竖切片已验证** | 16×9×24 Clustered Forward+ (256 灯)、Indirect 静态绘制、256×144 CPU Hi-Z、Halton TAA；**未实现** Nanite 虚拟几何体、硬件光追 GI / Lumen、VSM 虚拟阴影页表缓存 |
| 动画 / 角色 / 载具 / AI / 导航 | **已验证** | 128 骨骼蒙皮、状态机、1D/2D 混合空间、Two-Bone/Foot IK、48-bit 四元数压缩、RVO 避障、500 角色并行评估 |
| 多人 UDP + 权威复制 + 安全边界 | **竖切片已验证** | 64 位 SACK + ChaCha20-Poly1305 PSK AEAD + 16 客户端 AOI/预测/和解测试通过；**未实现** 完整非对称 PKI/DTLS 证书握手与跨服无缝分片 |
| 离线 Cook 与诊断工具 (`vipterra_cook`) | **已验证** | `.vtex` (BC1/BC5/BC7)、QEM LOD `.vmesh`、`inspect-region`/`migrate-region`；无 GUI 批量可视化管理面板 |

---

## 快速构建与测试

```bash
# 1. 配置项目（CMake 4.x 需传入策略下限 3.5；全平台免外部 Vulkan SDK）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5

# 2. 编译全部构建目标（Windows MSVC / Linux / macOS 通用）
cmake --build build --config Release --parallel

# 3. 运行单元测试、全功能集成测试与性能基准套件（5 次重复）
ctest --test-dir build -C Release --output-on-failure
./build/bin/Release/vipterra_benchmarks --repeats 5 --json-out bench_report.json

# 4. CI CPU 基准门禁与基线对比（含或不含 GPU 均会明确标注）
./build/bin/Release/vipterra_benchmarks --cpu-only --repeats 5 --check-thresholds engine/tests/bench/ci_cpu_thresholds.json
./build/bin/Release/vipterra_benchmarks --repeats 5 --compare-baseline bench_before.json --max-regression-pct 5.0
```

> **性能基准与 LTO 实测口径说明**：
> - `Render.Stress*` / `Render.Scale5kM1kSkin100kInst64L_1080p` 均在 Headless Vulkan（RTX 4060 Laptop GPU / 1920×1080 / 含 `vk.EndFrame()` GPU 等待）下实测，输出实际 `drawCalls`、`skinnedDraws`、`skinnedMeshes`（真实 60/1000 蒙皮角色）、`uploadBytes` 与 `gpuTotalMs`。
> - **`VIPTERRA_ENABLE_LTO` 实测结论**：默认保持 `OFF`。在 MSVC Release 实测下，开启 `LTO=ON` 使 `vipterra_runtime.exe` 体积从 `9,663,488 B` 降至 `8,932,352 B`（`-7.6%`），但仅编译 `vipterra_runtime` + `vipterra_benchmarks` 两目标即耗时 `264.78 s`（另配置 `195.26 s`），因此默认关闭以保障开发与 CI 迭代效率；最终商业打包可按需传入 `-DVIPTERRA_ENABLE_LTO=ON`。

### 创建并运行你的游戏

```bash
# 通过 AI Batch 或编辑器在 games/MyGame 创建新项目后启动：
./build/bin/Release/vipterra_editor --project games/MyGame/project.vipproj
./build/bin/Release/vipterra_runtime --project games/MyGame/project.vipproj
```

### 单文件发布（双击即玩）

`games/MiniCraft` 提供完整可复现的无控制台 GUI 发布宿主与一键打包脚本：

```powershell
powershell -ExecutionPolicy Bypass -File games/MiniCraft/package-release.ps1
```

产物 `dist/MiniCraft.exe` 已内嵌发布运行时、全部游戏资源与引擎着色器，不依赖与它同目录的任何文件；在装有 Vulkan 显卡驱动的 Windows x64 上双击即可进入游戏。详细说明见 [MiniCraft 单文件发布说明](docs/MiniCraft单文件发布说明.md)。

---

## 文档索引

- [VIPTERRA 开发规范（AGENTS.md）](AGENTS.md)
- [游戏项目目录与工作流指南（games/README.md）](games/README.md)
- [VIPTERRA 中文使用说明书](docs/VIPTERRA使用说明书.md)
- [MiniCraft 单文件发布说明](docs/MiniCraft单文件发布说明.md)
