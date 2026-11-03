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
    ${CMAKE_CURRENT_SOURCE_DIR}/cmos_rtc.cpp          # CMOS 只读（RTC 绝对时间锚点）
    ${CMAKE_CURRENT_SOURCE_DIR}/uuid.cpp              # UUID 文本/二进制（RavenFS 卷标识）
    ${CMAKE_CURRENT_SOURCE_DIR}/crc32.cpp             # CRC32：RavenFS SB/fr + GPT
    ${CMAKE_CURRENT_SOURCE_DIR}/fullmemdump.cpp       # 全量物理 RAM → vmcore
    ${CMAKE_CURRENT_SOURCE_DIR}/vm_interval_pages.cpp # vm_interval::to_pages_info
    ${CMAKE_CURRENT_SOURCE_DIR}/vprintkv2.cpp         # 三世界共用 formatter（零依赖）
)

add_library(boot_util_module OBJECT ${boot_util_SOURCE})

target_include_directories(boot_util_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

# 宪法 §1.3 的标准 freestanding 选项组，见 cmake/interface-flags.cmake §6
target_link_libraries(boot_util_module PRIVATE freestanding_module_flags)
