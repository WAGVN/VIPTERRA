# ==============================================================================
# MiniCraft 发布宿主：无控制台窗口的 GUI 子系统 exe，图标与版本资源已内嵌
# 仅链接 vipterra_core（VIPTERRA_ENABLE_EDITOR=0, VIPTERRA_SHIPPING=1）；
# 最终单文件 exe 由 vipterra_pack 把本宿主与 assets/shaders 合并生成。
# ==============================================================================

if(NOT WIN32)
    return()
endif()

set(MINICRAFT_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/packaging/MiniCraft.ico")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/packaging/MiniCraft.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/MiniCraft.rc"
    @ONLY
)

add_executable(MiniCraftHost
    "${CMAKE_SOURCE_DIR}/engine/runtime/main_runtime.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/MiniCraft.rc"
)
vipterra_configure_target(MiniCraftHost)
target_link_libraries(MiniCraftHost PRIVATE VIPTERRA::Core)
target_compile_definitions(MiniCraftHost PRIVATE VIPTERRA_ENABLE_EDITOR=0 VIPTERRA_SHIPPING=1)
set_target_properties(MiniCraftHost PROPERTIES
    OUTPUT_NAME "MiniCraftHost"
    WIN32_EXECUTABLE TRUE
    FOLDER "Games/MiniCraft"
)
if(MSVC)
    # 入口保持标准 main()，仅把 PE 子系统切为 Windows GUI，避免双击发布游戏时弹出黑色控制台
    target_link_options(MiniCraftHost PRIVATE "/ENTRY:mainCRTStartup")
endif()
