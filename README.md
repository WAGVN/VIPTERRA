# VIPTERRA 3D 游戏引擎

> 跨平台（Windows / macOS / Linux）、生产级、AI 原生可编程 3D 游戏引擎。  
> 基于 **C++17 + CMake + GLFW + NVRHI (Vulkan) + JoltPhysics + miniaudio + Lua 5.4.8 (sol2) + Dear ImGui** 构建，全平台**零外部 Vulkan SDK 依赖**。

---

## 核心特性

- **架构彻底解耦**：
  - `vipterra_core` 静态库（零 ImGui / 零编辑器依赖）
  - `vipterra_editor_lib` 编辑器模块（自研 `ImGuiNvrhiBackend` + 内置 3D Gizmo + 撤销重做 + AI 自动化 + 发布导出器）
  - `vipterra_editor` 独立编辑器可执行文件
  - `vipterra_runtime` 纯发布态运行时（剔除全部编辑功能，可独立分发）
  - `vipterra_runtime_dev` 开发态运行时（内嵌编辑器，运行中按 `F1` 切换）
- **轻量级稀疏集合 ECS**：32 位 Index + 32 位 Generation 防悬垂句柄、Swap-and-Pop 连续组件池、12 类核心组件、UUID 父子层级、`.vscene` 场景与 `.vprefab` 预制体系统。
- **生产级 3D PBR 渲染器**：
  - 完整 glTF 2.0 / GLB 模型导入（保留节点层级与 5 张 PBR 贴图）
  - Poly Haven CC0 HDRI -> GPU 实时烘焙 Split-Sum IBL（环境立方体 / 漫反射辐照度 / 5 级粗糙度预滤波 / BRDF LUT）
  - 2048² 方向光 16-tap Poisson PCF 软阴影（带 Texel Snapping）
  - Depth-Normal Prepass + 32 样本半球核 SSAO + 边缘保持双边滤波
  - HDR `RGBA16F` 渲染管线 + ACES Filmic / Reinhard / Neutral 色调映射
  - 内置 3D 变换 Gizmo（平移 / 旋转 / 缩放、Local/World 切换、吸附与撤销）
- **真实 3D 物理与音频**：JoltPhysics v5.3.0 固定步长刚体/触发器/射线检测；miniaudio 3D 空间音频（无声卡环境自动降级 null 后端）。
- **Lua 5.4.8 + sol2 脚本系统**：完整生命周期钩子、物理碰撞/触发器回调、全引擎 API 绑定与安全错误捕获。
- **AI 原生自动化设计**：编辑器全功能暴露为 30+ 个结构化 **JSON-RPC 2.0** 命令（带 `editor.describe_capabilities` 自描述 Schema），支持 `--ai-batch`、`--ai-stdio` 与 `--ai-port` 本地 HTTP 三大驱动模式，可由 AI 代理独立完成建场景、配物理脚本、模拟、截帧与游戏导出全流程。

---

## 快速构建与测试

```bash
# 1. 配置项目（CMake 4.x 需传入策略下限 3.5）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5

# 2. 编译全部目标（Windows MSVC / Linux / macOS 通用）
cmake --build build --config Release --parallel

# 3. 生成《镜塔回响》全部原创 3D 美术、HDRI、音乐与关卡资产
./build/bin/Release/vipterra_asset_gen   # Linux/macOS 为 ./build/bin/vipterra_asset_gen

# 4. 启动《镜塔回响》纯发布态游戏，或运行全量单元测试与全四幕集成测试
./build/bin/Release/vipterra_runtime --project game.vipproj
ctest --test-dir build -C Release --output-on-failure
```

---

## 内置完整 3D 游戏：《镜塔回响》(Echoes of the Mirror Spire)

围绕 VIPTERRA 引擎打造的单关深度纪念碑谷风立体解谜游戏，包含 **16 套自研多材质 PBR `.glb` 模型**、**256×256 程序化大理石/拉丝黄金/丝滑水面纹理**、**1024×512 晨昏 Radiance HDRI 天空盒** 与 **10 首立体声 D Lydian 空灵配乐/拟音**：

- **等距正交视口与 90° 空间折叠**：按 `A / D`（或 `1-4`）绕神庙中轴线在 4 个精确等距视角间折叠；仅在指定视角下，高低错层的断桥会在屏幕空间呈现出 **0 像素接缝的埃舍尔视错觉连通**。
- **旋转星盘与图腾棱柱**：鼠标点击中央星盘旋钮（或按 `Q / E`）旋转跨层星盘通道；点击东侧图腾（或按 `W / S`）将其在三档高度间升降，载着主角艾拉跨层通行。
- **回响水晶分身协奏**：到达高空珊瑚露台后按 `Space` 在金符文开关 `Plate_Gold` 处留下回响水晶分身，吸引渡鸦守卫目光并持续锁定顶层黄金悬臂桥。
- **操作指南**：
  - `鼠标左键`：正交射线智能寻路行走、点击星盘旋转或点击图腾升降
  - `A / D` 或 `← / →` 或 `1-4`：90° 等距视口空间折叠
  - `Q / E`：逆时针 / 顺时针旋转中央星盘桥
  - `W / S` 或 `↑ / ↓`：升降东侧图腾棱柱
  - `Space`：在当前地砖放置或收回回响水晶分身

---

## 文档索引

- [VIPTERRA 开发规范（AGENTS.md）](AGENTS.md)
- [VIPTERRA 中文使用说明书](docs/VIPTERRA使用说明书.md)
- [原创 HDRI 环境贴图说明](assets/hdri/ATTRIBUTION.md)
