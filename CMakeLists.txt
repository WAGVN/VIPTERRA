# ==============================================================================
# VIPTERRA 跨平台生产级 3D 游戏引擎 - 顶层 CMake 配置
# 架构分层：
#   vipterra_core        -> 核心引擎静态库（零 ImGui / 零编辑器依赖）
#   vipterra_editor_lib  -> 编辑器静态库（Gizmo / Undo / AI 自动化 / 导出器 / ImGui）
#   vipterra_editor      -> 独立编辑器可执行文件
#   vipterra_runtime     -> 纯发布运行时（剔除全部编辑功能）
#   vipterra_runtime_dev -> 开发态运行时（内嵌编辑器，F1 开关）
# ==============================================================================

cmake_minimum_required(VERSION 3.16)

project(VIPTERRA
    VERSION 1.0.0
    DESCRIPTION "Production-grade Cross-Platform 3D Game Engine"
    LANGUAGES C CXX
)

# 全局目录文件夹组织（Visual Studio / Xcode 友好）
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# 构建开关
option(VIPTERRA_BUILD_EDITOR "构建编辑器模块与独立编辑器可执行文件" ON)
option(VIPTERRA_BUILD_TESTS  "构建单元测试与全功能集成测试" ON)
option(VIPTERRA_BUILD_TOOLS  "构建内部资产生成工具" ON)

# 统一运行时输出路径，便于调试与资源相对定位
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# 引入编译选项与第三方依赖
include(cmake/CompilerOptions.cmake)
include(cmake/Dependencies.cmake)

# ==============================================================================
# 核心引擎静态库：vipterra_core (别名 VIPTERRA::Core)
# ==============================================================================
file(GLOB_RECURSE VIPTERRA_CORE_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/engine/include/*.h"
)
file(GLOB_RECURSE VIPTERRA_CORE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/engine/src/*.cpp"
)

add_library(vipterra_core STATIC
    ${VIPTERRA_CORE_HEADERS}
    ${VIPTERRA_CORE_SOURCES}
)
add_library(VIPTERRA::Core ALIAS vipterra_core)

vipterra_configure_target(vipterra_core)

target_include_directories(vipterra_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/engine/include"
    PRIVATE
        "${glslang_SOURCE_DIR}"
)

# 记录默认源码根目录，方便测试与开发态定位 assets/（发布态优先读取相对可执行文件目录）
target_compile_definitions(vipterra_core PUBLIC
    VIPTERRA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    VIPTERRA_VERSION_STRING="${PROJECT_VERSION}"
)

# 核心库依赖（严格不含 vipterra_imgui 与任何编辑器代码！）
target_link_libraries(vipterra_core
    PUBLIC
        glfw
        glm::glm
        nvrhi
        nvrhi_vk
        Vulkan::Headers
        Jolt
        nlohmann_json::nlohmann_json
        vipterra_sol2
        vipterra_miniaudio_headers
        vipterra_tinygltf_headers
    PRIVATE
        glslang
        SPIRV
        glslang-default-resource-limits
)

# 平台系统库链接（miniaudio / 网络 / 动态库加载）
if(WIN32)
    target_link_libraries(vipterra_core PRIVATE ws2_32)
elseif(APPLE)
    find_library(COREAUDIO_FRAMEWORK CoreAudio)
    find_library(AUDIOUNIT_FRAMEWORK AudioUnit)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation)
    target_link_libraries(vipterra_core PRIVATE
        ${COREAUDIO_FRAMEWORK}
        ${AUDIOUNIT_FRAMEWORK}
        ${COREFOUNDATION_FRAMEWORK}
        dl
        pthread
    )
else()
    target_link_libraries(vipterra_core PRIVATE dl pthread m)
endif()

set_target_properties(vipterra_core PROPERTIES FOLDER "Engine")

# ==============================================================================
# 编辑器模块：vipterra_editor_lib 与独立编辑器 vipterra_editor
# ==============================================================================
if(VIPTERRA_BUILD_EDITOR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/editor/src/EditorLayer.cpp")
    file(GLOB_RECURSE VIPTERRA_EDITOR_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/editor/include/*.h"
    )
    file(GLOB_RECURSE VIPTERRA_EDITOR_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/editor/src/*.cpp"
    )
    list(FILTER VIPTERRA_EDITOR_SOURCES EXCLUDE REGEX "main_editor\\.cpp$")

    add_library(vipterra_editor_lib STATIC
        ${VIPTERRA_EDITOR_HEADERS}
        ${VIPTERRA_EDITOR_SOURCES}
    )
    vipterra_configure_target(vipterra_editor_lib)
    target_include_directories(vipterra_editor_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/editor/include")
    target_link_libraries(vipterra_editor_lib PUBLIC vipterra_core vipterra_imgui)
    set_target_properties(vipterra_editor_lib PROPERTIES FOLDER "Editor")

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/editor/src/main_editor.cpp")
        add_executable(vipterra_editor "${CMAKE_CURRENT_SOURCE_DIR}/editor/src/main_editor.cpp")
        vipterra_configure_target(vipterra_editor)
        target_link_libraries(vipterra_editor PRIVATE vipterra_editor_lib)
        target_compile_definitions(vipterra_editor PRIVATE VIPTERRA_ENABLE_EDITOR=1 VIPTERRA_STANDALONE_EDITOR=1)
        set_target_properties(vipterra_editor PROPERTIES FOLDER "Editor")
    endif()
endif()

# ==============================================================================
# 运行时可执行文件：纯发布态 vs 内嵌编辑器开发态
# ==============================================================================
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/main_runtime.cpp")
    # 1. 纯发布态运行时：零编辑功能、零 ImGui 链接
    add_executable(vipterra_runtime "${CMAKE_CURRENT_SOURCE_DIR}/runtime/main_runtime.cpp")
    vipterra_configure_target(vipterra_runtime)
    target_link_libraries(vipterra_runtime PRIVATE vipterra_core)
    target_compile_definitions(vipterra_runtime PRIVATE VIPTERRA_ENABLE_EDITOR=0 VIPTERRA_SHIPPING=1)
    set_target_properties(vipterra_runtime PROPERTIES FOLDER "Runtime")

    # 2. 开发态运行时：嵌入编辑器覆盖层（按 F1 切换）
    if(TARGET vipterra_editor_lib)
        add_executable(vipterra_runtime_dev "${CMAKE_CURRENT_SOURCE_DIR}/runtime/main_runtime.cpp")
        vipterra_configure_target(vipterra_runtime_dev)
        target_link_libraries(vipterra_runtime_dev PRIVATE vipterra_editor_lib)
        target_compile_definitions(vipterra_runtime_dev PRIVATE VIPTERRA_ENABLE_EDITOR=1 VIPTERRA_SHIPPING=0)
        set_target_properties(vipterra_runtime_dev PROPERTIES FOLDER "Runtime")
    endif()
endif()

# ==============================================================================
# 资产生成工具（仅开发态使用）
# ==============================================================================
if(VIPTERRA_BUILD_TOOLS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/asset_gen/main_asset_gen.cpp")
    file(GLOB VIPTERRA_ASSET_GEN_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/asset_gen/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/asset_gen/*.cpp"
    )
    add_executable(vipterra_asset_gen ${VIPTERRA_ASSET_GEN_SOURCES})
    vipterra_configure_target(vipterra_asset_gen)
    target_link_libraries(vipterra_asset_gen PRIVATE vipterra_core)
    set_target_properties(vipterra_asset_gen PROPERTIES FOLDER "Tools")
endif()

# ==============================================================================
# 自动化测试体系（doctest + CTest）
# ==============================================================================
if(VIPTERRA_BUILD_TESTS)
    enable_testing()

    file(GLOB VIPTERRA_UNIT_TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/*.cpp"
    )
    if(VIPTERRA_UNIT_TEST_SOURCES)
        add_executable(vipterra_unit_tests ${VIPTERRA_UNIT_TEST_SOURCES})
        vipterra_configure_target(vipterra_unit_tests)
        target_link_libraries(vipterra_unit_tests PRIVATE vipterra_core doctest::doctest)
        if(TARGET vipterra_editor_lib)
            target_link_libraries(vipterra_unit_tests PRIVATE vipterra_editor_lib)
            target_compile_definitions(vipterra_unit_tests PRIVATE VIPTERRA_HAS_EDITOR_TESTS=1)
        endif()
        add_test(NAME VIPTERRA.UnitTests COMMAND vipterra_unit_tests --no-color)
        set_tests_properties(VIPTERRA.UnitTests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        set_target_properties(vipterra_unit_tests PROPERTIES FOLDER "Tests")
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_full_integration.cpp")
        add_executable(vipterra_integration_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_full_integration.cpp")
        vipterra_configure_target(vipterra_integration_tests)
        target_link_libraries(vipterra_integration_tests PRIVATE vipterra_core doctest::doctest)
        if(TARGET vipterra_editor_lib)
            target_link_libraries(vipterra_integration_tests PRIVATE vipterra_editor_lib)
            target_compile_definitions(vipterra_integration_tests PRIVATE VIPTERRA_HAS_EDITOR_TESTS=1)
        endif()
        add_test(NAME VIPTERRA.IntegrationTests COMMAND vipterra_integration_tests --no-color)
        set_tests_properties(VIPTERRA.IntegrationTests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        set_target_properties(vipterra_integration_tests PROPERTIES FOLDER "Tests")
    endif()
endif()
