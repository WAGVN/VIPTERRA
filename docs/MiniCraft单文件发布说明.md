# MiniCraft 单文件发布说明

> 产物：`dist/MiniCraft.exe`（Windows x64 发布版，单文件整合包）
>
> 双击即玩：不要求同目录附带 `assets/`、`engine/`、`.dll` 或任何安装器。

![MiniCraft 发布版实机画面](images/MiniCraft-release.png)

## 1. 使用方法

1. 在 Windows x64 电脑上准备支持 Vulkan 的显卡与驱动（项目在 NVIDIA GeForce RTX 4060 Laptop GPU 上完成实机渲染验证）。
2. 将 `MiniCraft.exe` 复制到任意可写目录并双击；不需要管理员权限，不会弹出控制台窗口。
3. 首次启动会解包随包资源到当前用户的独立数据目录：

   ```text
   %LOCALAPPDATA%\VIPTERRA\MiniCraft\
   ├── assets\            # 游戏贴图、音效、语言包、场景、Lua 脚本
   ├── engine\shaders\    # 运行时 GLSL 着色器
   ├── cache\             # SPIR-V 着色器缓存
   ├── saves\             # 玩家存档与语言偏好（首次游玩/切换语言后生成）
   ├── game.vipproj       # 发布版项目清单
   └── .vipterra_package.json
   ```

   可用环境变量 `VIPTERRA_USER_DATA_DIR` 覆盖 `%LOCALAPPDATA%\VIPTERRA`，便于便携部署、多开测试或自动化验收。

4. 包内不含任何开发机存档；重复启动只做逐文件校验并复用未变化的资源。替换为更新版本的 `MiniCraft.exe` 时，包内资源按内容自动更新，`saves\` 中的玩家数据不会被删除。

### 运行依赖与环境

- 发布宿主使用 MSVC 静态 C 运行库，`dumpbin /dependents MiniCraft.exe` 仅列出系统组件：`WS2_32.dll`、`KERNEL32.dll`、`USER32.dll`、`GDI32.dll`、`SHELL32.dll`；不依赖额外的 VC++ Redistributable、Visual C++ DLL 或 Vulkan SDK。
- 显卡驱动须提供 Vulkan 运行时；这是引擎的既定图形后端要求。
- 可执行文件为 Windows GUI 子系统（`IMAGE_SUBSYSTEM_WINDOWS_GUI`），由 `main()` 入口启动，不弹出黑色控制台。

## 2. 发布包结构与完整性

`vipterra_pack` 在未修改的发布宿主 PE 末尾顺序追加：

```text
[MiniCraftHost.exe PE 映像] [文件数据区] [UTF-8 JSON 索引] [48 字节尾标 VTPK1000]
```

- JSON 索引记录游戏名、版本、入口场景、`packageId` 及每个文件的相对路径、长度、数据偏移与 FNV-1a 64 位校验值。
- 尾标记录格式版本、索引偏移/长度、资源区起点与索引校验和。`vipterra_pack --inspect` 只读校验这些字段，不落盘。
- 运行时启动先校验索引与每个文件边界，再解包到用户目录；对每个文件复用前都会重新比对长度与校验和。索引或资源损坏会明确报错并拒绝启动，不会悄悄回退读取开发机源码目录。
- 解包路径拒绝绝对路径、`..`、Windows 盘符/ADS 冒号与反斜杠；写入采用同目录临时文件 + 原子替换，避免半写文件。
- 资源释放后，`FileSystem::SetStandaloneMode(true)` 禁止项目/引擎路径解析回退到工作目录、exe 目录或编译期 `VIPTERRA_SOURCE_DIR`。

## 3. 复现构建

在仓库根目录运行：

```powershell
powershell -ExecutionPolicy Bypass -File games/MiniCraft/package-release.ps1
```

脚本执行以下步骤（可在已有 `build/` 目录增量构建）：

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build build --config Release --target MiniCraftHost vipterra_pack --parallel
.\build\bin\Release\vipterra_pack.exe --runtime .\build\bin\Release\MiniCraftHost.exe --project .\games\MiniCraft --engine .\engine --output .\dist\MiniCraft.exe --game-name MiniCraft --game-version 0.1.0
```

> `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` 用于把整个发布主机及其依赖编译为静态 CRT，从而去掉 `MSVCP140.dll` / `VCRUNTIME140*.dll` 运行库依赖。若从零开始配置，需要联网获取 `Dependencies.cmake` 中锁定的第三方源码；已有 `build/_deps` 时直接复用。

## 4. 自动化验收记录

以下检查均在最终 `dist/MiniCraft.exe` 上执行并通过：

| 检查项 | 结果 |
| --- | --- |
| Release 全量构建（编辑器、运行时、打包器、全部测试目标） | 通过 |
| 全量 `ctest -C Release`（单元测试 + 集成测试，含新增 `test_embedded_bundle.cpp`：打包、幂等释放、存档保留、损坏拒绝、独立路径隔离） | 2/2 通过 |
| CPU 性能门禁（`vipterra_benchmarks --cpu-only --repeats 5 --check-thresholds ...`） | 通过 |
| 清空目标目录后仅复制一个 exe 到其他目录、从 `C:\Windows\Temp` 工作目录启动 | 退出码 0，资源成功释放 |
| 连续两次启动同一 exe | 均退出码 0，exe 文件 SHA-256 不变，存档保留 |
| `--smoke-test-frames 20`（独立用户数据目录） | 退出码 0 |
| 真实桌面窗口渲染（非 Headless，1280×720，Vulkan） | 场景、HUD、模型贴图、字体正常；见本页截图 |
| `dumpbin /dependents` | 仅系统 DLL（见第 1 节），无 VC++ 运行库 DLL |
| `vipterra_pack --inspect dist\MiniCraft.exe` | `PACK OK`：54 个文件，资源区 298,222 字节，包 ID `E59F1A9F04C22242` |

## 5. 手动验证命令

```powershell
# 只读校验单文件包
.\build\bin\Release\vipterra_pack.exe --inspect .\dist\MiniCraft.exe

# 使用隔离用户数据目录做无窗口冒烟，20 帧后自动退出
$env:VIPTERRA_USER_DATA_DIR = "$env:TEMP\minicraft-qa"
$p = Start-Process -FilePath .\dist\MiniCraft.exe -ArgumentList '--smoke-test-frames','20' -PassThru -Wait
"exit=$($p.ExitCode)"
Remove-Item Env:VIPTERRA_USER_DATA_DIR

# 发布包摘要
Get-FileHash -Algorithm SHA256 .\dist\MiniCraft.exe
```

## 6. 已知边界

- 本次产物面向 Windows x64；`EmbeddedGameBundle` 的打包/读取逻辑本身不依赖编辑器，可在 macOS/Linux 上复用，但现在只交付并验证了 Windows exe。
- Vulkan 是硬性图形要求；不支持 Vulkan 的旧显卡或远程桌面环境无法进入渲染场景，初始化失败时会弹出提示框。
- exe 未进行商业代码签名，Windows SmartScreen 可能对首次运行的新文件显示来源提示；这需要在发布方取得代码签名证书后处理，未在本次任务中伪造签名。
- 本次任务未修改 MiniCraft 的玩法逻辑与关卡内容；发布包内是当前仓库 `games/MiniCraft` 的游戏脚本、贴图、音效、本地化与 `engine/shaders`。
