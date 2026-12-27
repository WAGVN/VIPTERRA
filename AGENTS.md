# VIPTERRA 开发规范文档（AGENTS.md）

> 本文档定义 **VIPTERRA** 跨平台生产级 3D 游戏引擎的架构红线、编码风格、中文注释标准、测试准入条件、代码评审清单与 Git 交付流程。所有参与开发的工程师与 AI 代理均须严格遵守。

---

## 1. 核心定位与开发红线

1. **生产级与工程化**：引擎面向 Windows / macOS / Linux 三端商业化落地，拒绝任何临时方案、假实现、空壳函数或吞异常写法。
2. **严格限定开发范围**：仅允许使用本工作目录（`e:\VIPTERRA`）内的代码、资源与 `engine/cmake/Dependencies.cmake` 显式锁定的开源依赖；**禁止引用本地其他项目的代码作为参考**。
3. **测试优先**：每完成一个模块必须编写并运行对应的 `doctest` 单元测试；全功能集成测试场景必须覆盖全部 ECS 组件、完整 Lua API、渲染管线、物理、音频、AI 自动化流程与独立游戏导出。
4. **架构解耦铁律**：
   - 仓库采用 `engine/` 与 `games/` 并列解耦结构：`engine/` 存放引擎核心（`engine/core/`）、离线工具（`engine/tools/`：`vipterra_cook`）、编辑器（`engine/editor/`）、运行时（`engine/runtime/`）、内置着色器（`engine/shaders/`）、CMake（`engine/cmake/`）与测试（`engine/tests/`）；`games/` 存放开发者独立游戏项目（引擎仓库默认仅保留 `games/README.md`）。
   - `vipterra_core`（静态库）、`vipterra_runtime` 与 `vipterra_cook` **严禁**包含或链接任何 `editor/` 代码或 `Dear ImGui` 依赖。
   - 发布态运行时 `vipterra_runtime`（`VIPTERRA_ENABLE_EDITOR=0`）**严禁**包含任何编辑功能。
   - 开发态运行时 `vipterra_runtime_dev`（`VIPTERRA_ENABLE_EDITOR=1`）通过 `IEngineOverlay` 接口嵌入编辑器。
   - 独立编辑器 `vipterra_editor` 链接 `vipterra_editor_lib` 与 `vipterra_core`。

---

## 2. 技术栈与跨平台约束

| 层次 | 选型 | 关键约定 |
| --- | --- | --- |
| 语言与构建 | C++17 + CMake 3.16+ | 核心引擎编译为静态库 `vipterra_core` |
| 平台抽象 | GLFW 3.4 | 无窗口测试支持 Headless 模式，避免 CI 依赖显示器 |
| 渲染抽象 | NVRHI + Vulkan 后端 | 零外部 Vulkan SDK 依赖（动态加载 `vulkan-1` + `Vulkan-Headers` + 内嵌 `glslang`） |
| 数学库 | GLM 1.0.1 | 开启 `GLM_FORCE_RADIANS`、`GLM_FORCE_DEPTH_ZERO_TO_ONE`、`GLM_ENABLE_EXPERIMENTAL` |
| 物理系统 | JoltPhysics 5.3.0 | 固定步长 `1/60s`，对象层明确区分 Static / Dynamic / Trigger |
| 音频系统 | miniaudio 0.11.22 | 无声卡环境自动降级 `ma_backend_null` 并记录警告日志 |
| 脚本系统 | Lua 5.4.8 + sol2 3.5.0 | 开启 `SOL_ALL_SAFETIES_ON=1`，所有 Lua 错误安全捕获不崩溃引擎 |
| 资产与序列化 | tinygltf 2.9.7 + nlohmann/json 3.11.3 | `stb_image`/`stb_image_write`/`tinygltf` 仅在唯一实现文件 `StbImpl.cpp` 编译 |
| 编辑器 UI | Dear ImGui v1.91.9b-docking | 仅链接至 `vipterra_editor_lib`，渲染后端采用自研 `ImGuiNvrhiBackend` |
| 网络联机 | Winsock2 / POSIX BSD Sockets | 跨平台非阻塞 UDP `NetworkManager`（不可靠排序 + 64 位 SACK 分片重传 + ChaCha20-Poly1305 PSK AEAD） |
| 单元测试 | doctest 2.4.11 | 轻量、无重依赖，全部注册至 CTest |

---

## 3. 命名规范

- **根命名空间**：`vipterra`（子模块可用 `vipterra::editor` 等，避免深层嵌套）
- **文件命名**：
  - C++ 头文件/源文件：`PascalCase.h` / `PascalCase.cpp`（入口文件例外：`main_editor.cpp`、`main_runtime.cpp`）
  - GLSL 着色器：`snake_case.vert` / `snake_case.frag`
  - Lua 脚本：`snake_case.lua`
  - 测试文件：`test_<module>.cpp`
  - 资产后缀：场景 `.vscene`、预制体 `.vprefab`、项目清单 `.vipproj`
- **C++ 标识符**：
  - 类 / 结构体 / 枚举类型：`PascalCase`（ECS 组件统一以 `Component` 结尾）
  - 函数 / 方法：`PascalCase`
  - 成员变量：`m_camelCase`
  - 局部变量 / 参数：`camelCase`
  - 常量 / 枚举值：`kPascalCase`（或作用域 `enum class` 内 `PascalCase`）
  - 宏：`VIPTERRA_UPPER_SNAKE_CASE`
- **Lua 脚本 API**：全部采用 `snake_case`（如 `World.create_entity`、`Physics.add_impulse`、`on_update`）
- **AI 原生 JSON-RPC 命令**：统一采用 `<domain>.<action>`（如 `entity.create`、`component.set`、`sim.step`、`project.export_game`）

---

## 4. 中文注释与代码风格标准

1. **统一 UTF-8 编码**：MSVC 启用 `/utf-8`，严禁出现乱码或本地代码页依赖。
2. **注释语言与目标**：所有自研代码、CMake 脚本、GLSL 着色器与示例 Lua 脚本必须使用**简洁、准确、利于学习研究**的中文注释：
   - 每个头文件顶部用简短注释说明模块职责与核心设计思路；
   - 每个公开类、结构体、重要函数说明其契约、参数含义、坐标系或单位约定；
   - 复杂算法（如 Cook-Torrance BRDF、Split-Sum IBL、SSAO 半球采样、Poisson PCF 软阴影、稀疏集合 ECS 交换删除、Gizmo 射线拾取）标注关键步骤与数学原理；
   - 不写无意义的逐行翻译式废话注释。
3. **代码简洁与可维护**：
   - 优先 RAII 管理所有 GPU、物理、音频、Lua 与文件资源，析构严格按初始化逆序释放；
   - 函数职责单一、嵌套适度，使用早返回减少缩进；
   - 编译警告严格控制在合理范围（MSVC `/W4`、Clang/GCC `-Wall -Wextra`），严禁忽略未初始化变量或有符号/无符号危险转换。
4. **NVRHI 绑定铁律**：
   - 所有 `nvrhi::BindingLayoutDesc` 必须显式使用 `ZeroVulkanBindingOffsets()` 与 `.setRegisterSpaceAndDescriptorSet(setIdx)`，保证与 GLSL `layout(set = S, binding = B)` 一一对应，杜绝隐式偏移错误。

---

## 5. 测试与评审准则（提交前必检）

在向 `https://github.com/WAGVN/VIPTERRA` 执行任何提交/推送之前，必须逐项完成以下评审：

1. **构建验证**：
   - `vipterra_core`、`vipterra_editor_lib`、`vipterra_editor`、`vipterra_runtime`、`vipterra_runtime_dev`、`vipterra_cook`、`vipterra_unit_tests`、`vipterra_integration_tests`、`vipterra_benchmarks` 全部在 Release 配置下编译通过。
2. **自动化测试**：
   - `ctest --output-on-failure` 100% 通过（单元测试 + 全功能集成测试），且 CPU 性能基准通过 `vipterra_benchmarks --cpu-only --repeats 5 --check-thresholds engine/tests/bench/ci_cpu_thresholds.json`。
3. **视觉核验**：
   - 检查渲染测试与集成测试输出的 PNG 截帧，确认 PBR 材质、Poly Haven IBL、软阴影、SSAO、HDR 色调映射与 3D Gizmo 画面真实正确，无黑屏、翻转或穿帮。
4. **解耦核验**：
   - 确认 `vipterra_runtime` 发布态不含编辑器 UI / ImGui 依赖，并可脱离编辑器独立启动运行。
5. **仓库卫生与文档**：
   - 检查 `git status` 确保无构建目录、临时截帧、导出目录或敏感文件被误提交；
   - 确认 `AGENTS.md`、`README.md`、`games/README.md` 与 `docs/VIPTERRA使用说明书.md` 内容与实际代码命名严格一致。
