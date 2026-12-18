# src/utils/CMakeLists.txt
# =====================================================
# utils 子系统里被 init.elf / panic.elf 同时链接的那批无平台 TU。
#
# 这里**不是** src/utils 的全部：kernel.elf 的打印/kshell/字体等一大堆
# TU 仍直接列在根 CMakeLists 的 kernel.elf 源文件清单里（它们只属于
# kernel 世界，塞进 OBJECT 库反而会把无关代码带进 panic.elf）。
#
# 收进来的判据只有一条：
#   · init.elf 和 panic.elf 现在都编同一份；
#   · 文件本身不 include 任何平台头（RTC 走 CMOS 端口、时间/日志/分配
#     一律经 rfs_platform.h 或参数回调），因此两个世界都能直接链。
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
