# ==============================================================================
# VIPTERRA 跨平台生产级 3D 游戏引擎工作区 - 顶层 CMake 配置
# 目录组织（引擎与游戏并列解耦）：
#   engine/ -> 独立通用 3D 游戏引擎与编辑器（核心库 / 编辑器 / 运行时 / 着色器 / 测试）
#   games/  -> 独立游戏项目目录（零侵入引擎源码，自动发现 games/*/CMakeLists.txt）
# ==============================================================================

cmake_minimum_required(VERSION 3.16)

project(VIPTERRA
    VERSION 2.0.0
    DESCRIPTION "Production-grade Cross-Platform 3D Game Engine"
    LANGUAGES C CXX
)

# 全局目录文件夹组织（Visual Studio / Xcode 友好）
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# 构建开关
option(VIPTERRA_BUILD_EDITOR "构建编辑器模块与独立编辑器可执行文件" ON)
option(VIPTERRA_BUILD_TESTS  "构建单元测试与全功能集成测试" ON)
option(VIPTERRA_RELEASE_PDB  "为 MSVC Release 生成独立 PDB 调试符号（零运行时开销）" ON)
option(VIPTERRA_ENABLE_LTO   "启用发布态链接时优化（LTO / LTCG）" OFF)
option(VIPTERRA_ENABLE_AVX2  "启用 AVX2 指令集优化（透传至 JoltPhysics）" ON)
option(VIPTERRA_ENABLE_ASAN  "启用 AddressSanitizer / UBSan（仅 GCC/Clang）" OFF)
option(VIPTERRA_ENABLE_TSAN  "启用 ThreadSanitizer（仅 GCC/Clang，与 ASan 互斥）" OFF)

if(VIPTERRA_ENABLE_ASAN AND VIPTERRA_ENABLE_TSAN)
    message(FATAL_ERROR "VIPTERRA_ENABLE_ASAN 与 VIPTERRA_ENABLE_TSAN 不能同时启用")
endif()

# 提取当前 Git 短哈希供启动日志与性能基线归档使用
set(VIPTERRA_GIT_HASH "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _vipterra_git_hash
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_vipterra_git_hash)
        set(VIPTERRA_GIT_HASH "${_vipterra_git_hash}")
    endif()
endif()

# 统一运行时输出路径，便于调试与资源相对定位
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# 引入引擎编译选项与第三方依赖（保持 _deps 复用）
include(engine/cmake/CompilerOptions.cmake)
include(engine/cmake/Dependencies.cmake)

if(VIPTERRA_BUILD_TESTS)
    enable_testing()
endif()

# 构建引擎核心与工具链
add_subdirectory(engine)

# 自动发现并构建独立游戏项目（games/<GameName>/CMakeLists.txt）
file(GLOB VIPTERRA_GAME_CMAKELISTS "${CMAKE_CURRENT_SOURCE_DIR}/games/*/CMakeLists.txt")
foreach(_game_cm IN LISTS VIPTERRA_GAME_CMAKELISTS)
    get_filename_component(_game_dir "${_game_cm}" DIRECTORY)
    add_subdirectory("${_game_dir}")
endforeach()
