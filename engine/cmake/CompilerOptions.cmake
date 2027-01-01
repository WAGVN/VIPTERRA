# ==============================================================================
# VIPTERRA 跨平台编译选项配置
# 职责：统一 C++17 标准、UTF-8 编码、数学宏与各平台警告级别
# ==============================================================================

# 为自研目标应用统一的编译参数与定义
function(vipterra_configure_target TARGET_NAME)
    # 强制使用 C++17，且不依赖编译器扩展
    target_compile_features(${TARGET_NAME} PUBLIC cxx_std_17)
    set_target_properties(${TARGET_NAME} PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )

    # GLM 数学库全局约定：弧度制 + Vulkan 深度范围 [0, 1] + 启用实验扩展（四元数等）
    target_compile_definitions(${TARGET_NAME} PUBLIC
        GLM_FORCE_RADIANS
        GLM_FORCE_DEPTH_ZERO_TO_ONE
        GLM_ENABLE_EXPERIMENTAL
        SOL_ALL_SAFETIES_ON=1
    )

    if(WIN32)
        target_compile_definitions(${TARGET_NAME} PUBLIC
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            _CRT_SECURE_NO_WARNINGS
            VIPTERRA_PLATFORM_WINDOWS=1
        )
    elseif(APPLE)
        target_compile_definitions(${TARGET_NAME} PUBLIC
            VIPTERRA_PLATFORM_MACOS=1
        )
    else()
        target_compile_definitions(${TARGET_NAME} PUBLIC
            VIPTERRA_PLATFORM_LINUX=1
        )
    endif()

    # 分编译器设置警告与编码
    if(MSVC)
        target_compile_options(${TARGET_NAME} PRIVATE
            /utf-8          # 统一按 UTF-8 解析源文件与中文注释
            /W4             # 开启高警告级别
            /MP             # 多核并行编译
            /bigobj         # 避免 sol2/nlohmann 模板实例化超出 COFF 节数限制
            /Zc:__cplusplus # 正确报告 __cplusplus 宏值
            /permissive-    # 严格标准一致性
            /wd4100         # 允许未使用的回调参数（接口占位常见）
            /wd4201         # 允许 GLM/Vulkan 中的匿名结构体
            /wd4324         # 允许因对齐产生的填充提示
        )
        if(VIPTERRA_RELEASE_PDB)
            target_compile_options(${TARGET_NAME} PRIVATE $<$<CONFIG:Release>:/Zi /FS>)
            get_target_property(_target_type ${TARGET_NAME} TYPE)
            if(_target_type STREQUAL "EXECUTABLE" OR _target_type STREQUAL "SHARED_LIBRARY")
                target_link_options(${TARGET_NAME} PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
            endif()
        endif()
    else()
        target_compile_options(${TARGET_NAME} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wno-unused-parameter
            -Wno-missing-field-initializers
        )
        if(VIPTERRA_ENABLE_ASAN)
            target_compile_options(${TARGET_NAME} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${TARGET_NAME} PRIVATE -fsanitize=address,undefined)
        elseif(VIPTERRA_ENABLE_TSAN)
            target_compile_options(${TARGET_NAME} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
            target_link_options(${TARGET_NAME} PRIVATE -fsanitize=thread)
        endif()
    endif()

    if(VIPTERRA_ENABLE_LTO)
        include(CheckIPOSupported)
        check_ipo_supported(RESULT _ipo_supported OUTPUT _ipo_error)
        if(_ipo_supported)
            set_property(TARGET ${TARGET_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        endif()
    endif()
endfunction()
