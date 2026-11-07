# NVMe 驱动模块
# 包含 NVMe 控制器初始化、命令提交、中断处理、关机下线
set(NVMe_SOURCE
    # 纯函数命令构造层（三端共用，init/panic 的 nvme_boot_module 也编译同一批源文件）
    ${CMAKE_CURRENT_SOURCE_DIR}/cmd_admin_identify.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cmd_admin_features.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cmd_admin_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cmd_io_rw.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cmd_io_maint.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/NVMe_init_and_shutdown.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/NVMe_init_thread.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/NVMe_interrupts.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/NVMe_utils.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/get_set_features.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/io_queue_cmd.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/PRPs.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_gendisk.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_gendisk_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_gendisk_reap.cpp
    # kshell `nvme list / nvme regs`（只读诊断；不进 init/panic 世界）
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_kshell_commands.cpp
)

add_library(NVMe_module OBJECT ${NVMe_SOURCE})

target_include_directories(NVMe_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../include
)

target_compile_options(NVMe_module PRIVATE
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
