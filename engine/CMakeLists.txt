# ==============================================================================
# VIPTERRA 核心引擎、编辑器与运行时 CMake 配置
# 架构分层：
#   vipterra_core        -> 核心引擎静态库（零 ImGui / 零编辑器依赖）
#   vipterra_editor_lib  -> 编辑器静态库（Gizmo / Undo / AI 自动化 / 导出器 / ImGui）
#   vipterra_editor      -> 独立编辑器可执行文件
#   vipterra_runtime     -> 纯发布运行时（剔除全部编辑功能）
#   vipterra_runtime_dev -> 开发态运行时（内嵌编辑器，F1 开关）
# ==============================================================================

# ==============================================================================
# 核心引擎静态库：vipterra_core (别名 VIPTERRA::Core)
# ==============================================================================
file(GLOB_RECURSE VIPTERRA_CORE_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include/*.h"
)
file(GLOB_RECURSE VIPTERRA_CORE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/core/src/*.cpp"
)

add_library(vipterra_core STATIC
    ${VIPTERRA_CORE_HEADERS}
    ${VIPTERRA_CORE_SOURCES}
)
add_library(VIPTERRA::Core ALIAS vipterra_core)

vipterra_configure_target(vipterra_core)

target_include_directories(vipterra_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
    PRIVATE
        "${glslang_SOURCE_DIR}"
        "${joltphysics_SOURCE_DIR}/TestFramework/External"
)

# 记录工作区根目录、引擎根目录与二进制目录，支持独立游戏目录、着色器缓存与测试资源解析
target_compile_definitions(vipterra_core PUBLIC
    VIPTERRA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    VIPTERRA_ENGINE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    VIPTERRA_BINARY_DIR="${CMAKE_BINARY_DIR}"
    VIPTERRA_VERSION_STRING="${PROJECT_VERSION}"
    VIPTERRA_GIT_HASH="${VIPTERRA_GIT_HASH}"
    VIPTERRA_BUILD_CONFIG="$<CONFIG>"
)

# 核心库依赖（严格不含 vipterra_imgui 与任何编辑器代码！）
target_link_libraries(vipterra_core
    PUBLIC
        glfw
        glm::glm
        # 注意：nvrhi_vk 依赖基础库 nvrhi 的符号，GNU ld 按顺序解析静态库，
        # 因此必须把 nvrhi_vk 放在 nvrhi 之前（MSVC / macOS 链接器对顺序不敏感）
        nvrhi_vk
        nvrhi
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
# 离线资产烘焙与区域检查工具：vipterra_cook（零 ImGui / 编辑器依赖）
# ==============================================================================
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/vipterra_cook.cpp")
    add_executable(vipterra_cook "${CMAKE_CURRENT_SOURCE_DIR}/tools/vipterra_cook.cpp")
    vipterra_configure_target(vipterra_cook)
    target_link_libraries(vipterra_cook PRIVATE vipterra_core)
    set_target_properties(vipterra_cook PROPERTIES FOLDER "Tools")
endif()

# ==============================================================================
# 单文件发布打包器：vipterra_pack（仅链接 vipterra_core，零编辑器依赖）
# 用法：vipterra_pack --runtime <发布运行时> --project <游戏目录> --output <单文件游戏.exe>
# ==============================================================================
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/vipterra_pack.cpp")
    add_executable(vipterra_pack "${CMAKE_CURRENT_SOURCE_DIR}/tools/vipterra_pack.cpp")
    vipterra_configure_target(vipterra_pack)
    target_link_libraries(vipterra_pack PRIVATE vipterra_core)
    set_target_properties(vipterra_pack PROPERTIES FOLDER "Tools")
endif()

# ==============================================================================
# 自动化测试体系（doctest + CTest）
# ==============================================================================
if(VIPTERRA_BUILD_TESTS)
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
        set_tests_properties(VIPTERRA.UnitTests PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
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
        set_tests_properties(VIPTERRA.IntegrationTests PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
        set_target_properties(vipterra_integration_tests PROPERTIES FOLDER "Tests")
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench_main.cpp")
        add_executable(vipterra_benchmarks "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench_main.cpp")
        vipterra_configure_target(vipterra_benchmarks)
        target_link_libraries(vipterra_benchmarks PRIVATE vipterra_core)
        set_target_properties(vipterra_benchmarks PROPERTIES FOLDER "Tests")
    endif()
endif()
