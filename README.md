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

## 核心引擎能力（面向 Blender + Adobe Creative Cloud，1:1 复刻 Minecraft & PUBG 级作品）

- **轻量级稀疏集合 ECS**：32 位 Index + 32 位 Generation 防悬垂句柄、Swap-and-Pop 连续组件池、**19 类核心组件**（`Components.h`）、UUID 父子层级、`.vscene` 与 `.vprefab` 全量序列化。
- **Blender 全流程资产管线**：
  - 完整 glTF 2.0 / GLB 导入：保留节点层级、5 张标准 PBR 贴图、`COLOR_0` 顶点色与多材质图元；
  - **128 骨骼 GPU 蒙皮与动画融合**：`AnimatorComponent`（`CrossFade` 平滑过渡 + 上半身骨骼遮罩）、`BoneAttachmentComponent` 骨骼挂点（武器/头盔跟随）、Morph Targets 变形目标混合；
  - **距离 LOD 与视锥剔除**：`LodGroupComponent` 多级网格切换 + 6 平面 Gribb-Hartmann 视锥剔除；
  - 像素风与平铺控制：`PbrMaterialData` 支持 `nearestFilter`（像素纹理最近邻采样）、`uvScale` 与 `uvOffset`。
- **Minecraft 体素沙盒与程序化世界套件**：
  - `Noise` 程序化噪声库：`Perlin2D/3D`、`Simplex2D/3D`、`Fbm2D/3D`、`Ridged3D`、`Cellular2D`；
  - `VoxelWorld` 区块引擎：`16×128×16` 区块异步/流式加载（`UpdateStreaming`）、6 邻域双通道 BFS 太阳光与方块光源传播/消除、隐藏面剔除 + 4 采样平滑环境光遮蔽（含对角线各向异性翻转修正）、`BuildDefaultAtlas` / 自定义图集、Amanatides-Woo 3D DDA 精确 `Raycast`、静态网格体碰撞同步与 `'VCHK'` RLE 区块二进制序列化。
- **PUBG 大世界、角色、载具与弹道套件**：
  - **地形系统（`TerrainComponent` / `TerrainSystem`）**：支持 Photoshop / Substance 导出的 8/16 位 PNG 高度图、4 层 RGBA Splatmap PBR 混色着色器（`terrain_splat`）与 Jolt `HeightFieldShape` 物理碰撞；
  - **角色控制器（`CharacterControllerComponent`）**：基于 `JPH::CharacterVirtual`，支持斜坡攀爬限制、自动登阶（`stairStepUp`）、头顶净空检测站姿/蹲姿/趴姿切换（`Standing`/`Crouching`/`Prone`）；
  - **4 轮物理载具（`VehicleComponent`）**：基于 `JPH::VehicleConstraint` + `WheeledVehicleController`，含引擎扭矩曲线、变速箱齿轮比、四轮悬架阻尼与手刹漂移；
  - **高精度物理与弹道（`BallisticsSystem`）**：16 位 `collisionLayer`/`collisionMask` 位掩码过滤、`LinearCast` 高速防穿透 CCD、`hitboxTag` 部位倍率判定、空气阻力+重力子步弹道积分、反弹定时破片手雷与可配置收缩式 `PlayZoneState` 安全区/毒圈。
- **HDR PBR 渲染管线、特效与零 ImGui 2D HUD**：
  - Split-Sum IBL 环境烘焙、2048² 16-tap Poisson PCF 软阴影、32 样本半球 SSAO + 双边滤波、指数高度雾（`enableFog`）、HDR Bright-Pass + 可分离高斯 `Bloom`、ACES / Reinhard / Neutral 色调映射、暗角（`vignetteIntensity`）与屏幕染色（`screenTint`）；
  - CPU 模拟公告板粒子系统（`ParticleEmitterComponent` / `ParticleSystem`）；
  - **纯 NVRHI 运行时 2D HUD（`UiCanvas`）**：与 ImGui 零依赖，支持矩形、描边、纹理（Photoshop UI 切图）、九宫格缩放、血条/进度条、准星、内置 8×8 ASCII 字体、BMFont（`.png + .json`）位图字体、裁剪栈与点击命中测试；
  - 鼠标锁定捕获（`Input.set_cursor_locked`）、`AudioEngine` 多总线混音（`Master`/`SFX`/`Music`/`Voice`/`Ambient`）与 3 种 3D 距离衰减模式。
- **跨平台 UDP 多人联机（`NetworkManager`）与 AI 原生控制**：
  - 基于 Winsock2 / POSIX BSD Sockets 非阻塞 UDP 协议（魔数 `'VTNT'`），支持 `UnreliableSequenced` 频道与 `ReliableOrdered` 32 位 ACK 位图重传 + 64KB 自动分片重组、客户端快照插值（`SnapshotInterpolator`）与服务端延迟补偿回溯（`LagCompensator`）；
  - 完整 Lua 5.4.8 + sol2 绑定与 45+ 个结构化 AI JSON-RPC 2.0 命令。

---

## 快速构建与测试

```bash
# 1. 配置项目（CMake 4.x 需传入策略下限 3.5；全平台免外部 Vulkan SDK）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5

# 2. 编译全部 7 个目标（Windows MSVC / Linux / macOS 通用）
cmake --build build --config Release --parallel

# 3. 运行单元测试与全功能集成测试
ctest --test-dir build -C Release --output-on-failure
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
