# VIPTERRA 游戏项目目录（`games/`）

本目录与 `engine/` 完全并列解耦，用于存放开发者基于 VIPTERRA 创建的独立 3D 游戏项目（例如体素沙盒建造、大世界战术竞技射击等）。引擎仓库默认保持纯净，仅包含本说明文件 `games/README.md`，不包含任何内置示例游戏资源。

---

## `project.create_game` 生成的标准目录结构

调用 AI JSON-RPC `project.create_game`（参数 `{"name": "<YourGameName>", "baseDir": "games"}`，其中 `baseDir` 可选，默认 `<engine_root>/../games`）将自动创建：

```text
games/
└── <YourGameName>/
    ├── project.vipproj       # 游戏项目清单（窗口、入口场景、HDRI、渲染预设）
    └── assets/
        ├── models/           # Blender 导出的 .glb/.gltf（骨骼蒙皮 / 动画 / Morph Targets / COLOR_0 / 多材质）
        ├── textures/         # Photoshop / Substance 导出的 PBR 贴图、方块图集、高度图、4层 Splatmap
        ├── ui/               # HUD 图标、九宫格面板与 BMFont 字体图集（.png + .json）
        ├── audio/            # Adobe Audition 导出的 .wav / .ogg / .mp3 音效与配乐
        ├── scenes/           # .vscene 关卡场景文件
        └── scripts/          # Lua 5.4 游戏逻辑脚本
```

> 开发者也可按需在游戏目录中补充 `assets/hdri/`、`assets/prefabs/`（`.vprefab`）或原生扩展 `CMakeLists.txt`（链接 `VIPTERRA::Core`）。

---

## 快速创建、编辑与发布

1. **通过 AI JSON-RPC 创建项目骨架**：
   ```json
   { "jsonrpc": "2.0", "id": 1, "method": "project.create_game", "params": { "name": "MyGame", "baseDir": "games" } }
   ```
2. **使用独立编辑器打开游戏项目**：
   ```bash
   ./build/bin/Release/vipterra_editor --project games/MyGame/project.vipproj
   ```
3. **纯发布态运行游戏（零编辑器依赖）**：
   ```bash
   ./build/bin/Release/vipterra_runtime --project games/MyGame/project.vipproj
   ```
4. **一键导出独立发行文件夹**：在编辑器顶部工具栏点击 **“导出发布游戏”**，或调用 AI RPC `project.export_game`，将 `vipterra_runtime`、`engine/shaders/` 与当前游戏 `assets/` 打包为独立可执行目录。
5. **单文件 exe 整合包（双击即玩）**：用 `vipterra_pack` 把纯发布态 GUI 宿主、项目资源与 `engine/shaders/` 追加封装为一个可执行文件。`games/MiniCraft/package-release.ps1` 是完整示例，产物为 `dist/MiniCraft.exe`，说明见 `docs/MiniCraft单文件发布说明.md`。
