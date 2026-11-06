# 块层模块（gendisk / block_device / bio —— kernel.elf 世界）
# kblk_*.cpp 只含通用块层逻辑：不碰任何驱动专用头，可在宿主上原样编译跑单测。
# 例外：block_kshell_commands.cpp 是 kshell 侧的「使用者」，要枚举 NVMe 控制器
# 才能拿到 gendisk，所以它 include 驱动头（NVMe_surface.h）+ 内存分配头。
# 它不参与宿主单测，只进 kernel.elf。
set(Block_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_status.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_bio.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_block_device.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_gendisk_window.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_gendisk_split.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kblk_gendisk_pump.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/block_kshell_commands.cpp
)

add_library(Block_module OBJECT ${Block_SOURCE})

target_include_directories(Block_module PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_compile_options(Block_module PRIVATE
    -nostdlib
    -ffreestanding
    -fno-use-cxa-atexit
    -fno-exceptions
    -fno-threadsafe-statics
    -fno-builtin
    -fno-rtti
    -fno-PIC
    -mgeneral-regs-only
    -mno-red-zone
    -fno-stack-protector
    -DKERNEL_MODE
    -DPGLV_4
    -DPRINT_OUT
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2>
)
