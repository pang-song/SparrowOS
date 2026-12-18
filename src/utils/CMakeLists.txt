# src/utils/CMakeLists.txt
# =====================================================
# src/utils 源目录只保留纯叶子通用工具；本档定义的两个 OBJECT 库是
# init.elf / panic.elf / kernel.elf 共用的「三世界平台中立」源码集合，
# 源文件已按语义归属分散到各自帐篷（x86_arch / log / debug / memory /
# boot_cfg_praser / utils），这里只做跨世界编组，不再代表目录归属。
#
# boot_util_module：init / kernel / panic 共用的一批无平台 TU；
# boot_cfg_view_module：三端逐字节一致的 blob 只读视图 + knob_* 助手。
# =====================================================

set(boot_util_SOURCE
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/x86_arch/cmos_rtc.cpp          # CMOS 只读（RTC 绝对时间锚点）
    ${CMAKE_CURRENT_SOURCE_DIR}/uuid.cpp              # UUID 文本/二进制（RavenFS 卷标识）
    ${CMAKE_CURRENT_SOURCE_DIR}/crc32.cpp             # CRC32：RavenFS SB/fr + GPT
    ${CMAKE_SOURCE_DIR}/src/debug/fullmemdump.cpp       # 全量物理 RAM → vmcore
    ${CMAKE_SOURCE_DIR}/src/memory/vm_interval_pages.cpp # vm_interval::to_pages_info
    ${CMAKE_SOURCE_DIR}/src/log/vprintkv2.cpp         # 三世界共用 formatter（零依赖）
)

add_library(boot_util_module OBJECT ${boot_util_SOURCE})

target_include_directories(boot_util_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

# 宪法 §1.3 的标准 freestanding 选项组，见 cmake/interface-flags.cmake §6
target_link_libraries(boot_util_module PRIVATE freestanding_module_flags)

# ── /boot.cfg 的共享只读解析 + 取值助手（init / kernel / panic 三端同一批 .o）──
# 去中心化后（Docs/boot_cfg_decentralize_draft.md 段④）只剩两件东西：
#   · boot_blob_praser.cpp：blob 线格式的只读解析器（三端必须逐字节一致）；
#   · boot_cfg_view.cpp   ：knob_bool / knob_int / knob_token / knob_text 薄助手。
# 集中式 boot_cfg_core.cpp（schema → boot_cfg_t）已拆除；新增键不再改任何中心表。
set(boot_cfg_view_SOURCE
    ${CMAKE_SOURCE_DIR}/src/boot_cfg_praser/boot_blob_praser.cpp
    ${CMAKE_SOURCE_DIR}/src/boot_cfg_praser/boot_cfg_view.cpp
)

add_library(boot_cfg_view_module OBJECT ${boot_cfg_view_SOURCE})

target_include_directories(boot_cfg_view_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(boot_cfg_view_module PRIVATE freestanding_module_flags)
