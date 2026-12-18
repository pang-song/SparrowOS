# src/utils/CMakeLists.txt
# =====================================================
# src/utils 源目录只保留纯叶子通用工具；本档定义 boot_util_module
# （init.elf / panic.elf / kernel.elf 共用的平台中立源码集合）。
# 源文件已按语义归属分散到各自帐篷（x86_arch / log / debug / memory /
# utils），这里只做跨世界编组，不再代表目录归属。
# boot_cfg_view_module 的 CMake 定义已随源码落在 src/boot_cfg_parser/。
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
