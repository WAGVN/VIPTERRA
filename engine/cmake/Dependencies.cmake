# ==============================================================================
# VIPTERRA 第三方依赖统一管理（FetchContent）
# 说明：采用零外部 Vulkan SDK 方案，全平台自动拉取 Vulkan-Headers 与 glslang
# ==============================================================================

include(FetchContent)

# 加快依赖拉取速度：关闭不必要的更新检查，仅浅克隆目标标签/提交
set(FETCHCONTENT_QUIET OFF)

# ------------------------------------------------------------------------------
# 1. GLFW 3.4：跨平台窗口、输入与 Vulkan Surface 管理
# ------------------------------------------------------------------------------
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG 3.4
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 2. GLM 1.0.1：header-only 线性代数数学库
# ------------------------------------------------------------------------------
set(GLM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
set(GLM_ENABLE_CXX_17 ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG 1.0.1
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 3. Vulkan-Headers（提前浅克隆，避免 NVRHI 内部完整历史克隆耗时过久）
# ------------------------------------------------------------------------------
FetchContent_Declare(
    vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.4.352
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(vulkan_headers)

# ------------------------------------------------------------------------------
# 4. NVRHI：渲染硬件接口抽象（全平台默认启用 Vulkan 后端）
# ------------------------------------------------------------------------------
set(NVRHI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_VULKAN ON CACHE BOOL "" FORCE)
set(NVRHI_WITH_DX12 OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_VALIDATION ON CACHE BOOL "" FORCE)
set(NVRHI_WITH_RTXMU OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_AFTERMATH OFF CACHE BOOL "" FORCE)
set(NVRHI_WITH_NVAPI OFF CACHE BOOL "" FORCE)
set(NVRHI_INSTALL OFF CACHE BOOL "" FORCE)
set(NVRHI_FETCH_VULKAN_HEADERS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    nvrhi
    GIT_REPOSITORY https://github.com/NVIDIAGameWorks/nvrhi.git
    GIT_TAG 648f745142a929a1a61c91799a3be1f6969bbcf8
)

# ------------------------------------------------------------------------------
# 5. glslang：内嵌 GLSL 450 -> SPIR-V 编译器（免装外部 Vulkan SDK）
# ------------------------------------------------------------------------------
set(ENABLE_SPIRV ON CACHE BOOL "" FORCE)
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(ENABLE_PCH OFF CACHE BOOL "" FORCE)
set(ENABLE_EXCEPTIONS ON CACHE BOOL "" FORCE)
set(ENABLE_RTTI ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    glslang
    GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
    GIT_TAG vulkan-sdk-1.4.350.0
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 6. miniaudio 0.11.22：跨平台单头文件 3D 音频库
# ------------------------------------------------------------------------------
FetchContent_Declare(
    miniaudio
    GIT_REPOSITORY https://github.com/mackron/miniaudio.git
    GIT_TAG 0.11.22
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 7. JoltPhysics v5.3.0：轻量高性能 3D 物理引擎
#    注意：关闭 OVERRIDE_CXX_FLAGS、IPO、静态CRT、FP异常，确保与引擎异常/RTTI统一
# ------------------------------------------------------------------------------
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)
set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
set(CPP_EXCEPTIONS_ENABLED ON CACHE BOOL "" FORCE)
set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(TARGET_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(TARGET_HELLO_WORLD OFF CACHE BOOL "" FORCE)
set(TARGET_PERFORMANCE_TEST OFF CACHE BOOL "" FORCE)
set(TARGET_SAMPLES OFF CACHE BOOL "" FORCE)
set(TARGET_VIEWER OFF CACHE BOOL "" FORCE)
set(JPH_ENABLE_VULKAN OFF CACHE BOOL "" FORCE)
if(DEFINED VIPTERRA_ENABLE_AVX2)
    set(USE_AVX2 ${VIPTERRA_ENABLE_AVX2} CACHE BOOL "" FORCE)
    set(USE_AVX  ${VIPTERRA_ENABLE_AVX2} CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(
    JoltPhysics
    GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
    GIT_TAG v5.3.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR Build
)

# ------------------------------------------------------------------------------
# 7. Lua 5.4.8：手动构建静态库 vipterra_lua（排除独立程序与测试文件）
# ------------------------------------------------------------------------------
FetchContent_Declare(
    lua_src
    GIT_REPOSITORY https://github.com/lua/lua.git
    GIT_TAG v5.4.8
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 8. sol2 v3.5.0：现代 C++17 Lua 绑定库（header-only）
# ------------------------------------------------------------------------------
FetchContent_Declare(
    sol2
    GIT_REPOSITORY https://github.com/ThePhD/sol2.git
    GIT_TAG v3.5.0
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 9. tinygltf v2.9.7：glTF 2.0 加载/写出（附带 stb_image / stb_image_write）
# ------------------------------------------------------------------------------
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE BOOL "" FORCE)
set(TINYGLTF_HEADER_ONLY ON CACHE BOOL "" FORCE)
set(TINYGLTF_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    tinygltf
    GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
    GIT_TAG v2.9.7
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 10. nlohmann/json v3.11.3：场景/预制体/项目配置/JSON-RPC 序列化
# ------------------------------------------------------------------------------
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 11. Dear ImGui v1.91.9b-docking（仅链接至编辑器目标，不进入核心库）
# ------------------------------------------------------------------------------
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b-docking
    GIT_SHALLOW TRUE
)

# ------------------------------------------------------------------------------
# 12. doctest v2.4.11：轻量级 C++ 单元测试框架
# ------------------------------------------------------------------------------
set(DOCTEST_WITH_TESTS OFF CACHE BOOL "" FORCE)
set(DOCTEST_WITH_MAIN_IN_STATIC_LIB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.11
    GIT_SHALLOW TRUE
)

# 统一拉取并激活有标准 CMake 的依赖
FetchContent_MakeAvailable(
    glfw
    glm
    nvrhi
    glslang
    JoltPhysics
    nlohmann_json
    doctest
)

# 仅下载源码（手动定义目标，防止 sol2/tinygltf 自带 CMake 误探测系统环境）
set(SOL2_BUILD_LUA OFF CACHE BOOL "" FORCE)
set(SOL2_TESTS OFF CACHE BOOL "" FORCE)
set(SOL2_EXAMPLES OFF CACHE BOOL "" FORCE)
foreach(_src_only_dep miniaudio lua_src sol2 tinygltf imgui)
    FetchContent_GetProperties(${_src_only_dep})
    if(NOT ${_src_only_dep}_POPULATED)
        FetchContent_Populate(${_src_only_dep})
    endif()
endforeach()

# ---------- 构建 Lua 5.4.8 静态库（严格筛选 33 个核心源文件） ----------
if(NOT TARGET vipterra_lua)
    set(VIPTERRA_LUA_SOURCES
        ${lua_src_SOURCE_DIR}/lapi.c
        ${lua_src_SOURCE_DIR}/lauxlib.c
        ${lua_src_SOURCE_DIR}/lbaselib.c
        ${lua_src_SOURCE_DIR}/lcode.c
        ${lua_src_SOURCE_DIR}/lcorolib.c
        ${lua_src_SOURCE_DIR}/lctype.c
        ${lua_src_SOURCE_DIR}/ldblib.c
        ${lua_src_SOURCE_DIR}/ldebug.c
        ${lua_src_SOURCE_DIR}/ldo.c
        ${lua_src_SOURCE_DIR}/ldump.c
        ${lua_src_SOURCE_DIR}/lfunc.c
        ${lua_src_SOURCE_DIR}/lgc.c
        ${lua_src_SOURCE_DIR}/linit.c
        ${lua_src_SOURCE_DIR}/liolib.c
        ${lua_src_SOURCE_DIR}/llex.c
        ${lua_src_SOURCE_DIR}/lmathlib.c
        ${lua_src_SOURCE_DIR}/lmem.c
        ${lua_src_SOURCE_DIR}/loadlib.c
        ${lua_src_SOURCE_DIR}/lobject.c
        ${lua_src_SOURCE_DIR}/lopcodes.c
        ${lua_src_SOURCE_DIR}/loslib.c
        ${lua_src_SOURCE_DIR}/lparser.c
        ${lua_src_SOURCE_DIR}/lstate.c
        ${lua_src_SOURCE_DIR}/lstring.c
        ${lua_src_SOURCE_DIR}/lstrlib.c
        ${lua_src_SOURCE_DIR}/ltable.c
        ${lua_src_SOURCE_DIR}/ltablib.c
        ${lua_src_SOURCE_DIR}/ltm.c
        ${lua_src_SOURCE_DIR}/lundump.c
        ${lua_src_SOURCE_DIR}/lutf8lib.c
        ${lua_src_SOURCE_DIR}/lvm.c
        ${lua_src_SOURCE_DIR}/lzio.c
    )
    add_library(vipterra_lua STATIC ${VIPTERRA_LUA_SOURCES})
    target_include_directories(vipterra_lua PUBLIC ${lua_src_SOURCE_DIR})
    if(MSVC)
        target_compile_options(vipterra_lua PRIVATE /w)
    else()
        target_compile_options(vipterra_lua PRIVATE -w)
        if(NOT WIN32)
            target_compile_definitions(vipterra_lua PRIVATE LUA_USE_POSIX)
        endif()
    endif()
    set_target_properties(vipterra_lua PROPERTIES FOLDER "ThirdParty")
endif()

# ---------- 封装 sol2 接口目标 ----------
if(NOT TARGET vipterra_sol2)
    add_library(vipterra_sol2 INTERFACE)
    target_include_directories(vipterra_sol2 INTERFACE ${sol2_SOURCE_DIR}/include)
    target_link_libraries(vipterra_sol2 INTERFACE vipterra_lua)
endif()

# ---------- 封装 miniaudio 头文件目标 ----------
if(NOT TARGET vipterra_miniaudio_headers)
    add_library(vipterra_miniaudio_headers INTERFACE)
    target_include_directories(vipterra_miniaudio_headers INTERFACE ${miniaudio_SOURCE_DIR})
endif()

# ---------- 封装 tinygltf（含 stb_image / stb_image_write）头文件目标 ----------
if(NOT TARGET vipterra_tinygltf_headers)
    add_library(vipterra_tinygltf_headers INTERFACE)
    target_include_directories(vipterra_tinygltf_headers INTERFACE ${tinygltf_SOURCE_DIR})
endif()

# ---------- 构建 Dear ImGui 静态库（仅供编辑器使用！） ----------
if(NOT TARGET vipterra_imgui)
    add_library(vipterra_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    )
    target_include_directories(vipterra_imgui PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    target_link_libraries(vipterra_imgui PUBLIC glfw)
    if(MSVC)
        target_compile_options(vipterra_imgui PRIVATE /w)
    else()
        target_compile_options(vipterra_imgui PRIVATE -w)
    endif()
    set_target_properties(vipterra_imgui PROPERTIES FOLDER "ThirdParty")
endif()
