# src/boot_cfg_parser/CMakeLists.txt
# ── /boot.cfg 的共享只读解析 + 取值助手（init / kernel / panic 三端同一批 .o）──
# 去中心化后（Docs/boot_cfg_decentralize_draft.md 段④）只剩两件东西：
#   · boot_blob_parser.cpp：blob 线格式的只读解析器（三端必须逐字节一致）；
#   · boot_cfg_view.cpp   ：knob_bool / knob_int / knob_token / knob_text 薄助手。
# 集中式 boot_cfg_core.cpp（schema → boot_cfg_t）已拆除；新增键不再改任何中心表。
set(boot_cfg_view_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/boot_blob_parser.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/boot_cfg_view.cpp
)

add_library(boot_cfg_view_module OBJECT ${boot_cfg_view_SOURCE})

target_include_directories(boot_cfg_view_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(boot_cfg_view_module PRIVATE freestanding_module_flags)
