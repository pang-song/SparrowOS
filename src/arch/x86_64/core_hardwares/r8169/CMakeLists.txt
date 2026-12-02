# r8169（kernel.elf 侧：RTL8168H 设备对象 v1 + kshell 命令面）
#
# 一个 OBJECT 库：生命周期的四个 TU + kshell 命令。硬件契约头在
# src/include/arch/x86_64/core_hardwares/r8169/，跨世界共享，不在这里编。
#
# 数据面本跳只有 TX；RX 尚未设计（设计方 2026-12-01 口径）。MSI-X only。

function(r8169_apply_kernel_flags target)
    target_include_directories(${target} PRIVATE
        /usr/include/efi/
        ${CMAKE_SOURCE_DIR}/src/include
    )
    target_compile_options(${target} PRIVATE
        -nostdlib
        -ffreestanding
        -fno-use-cxa-atexit
        -fno-exceptions
        -fno-threadsafe-statics
        -fno-rtti
        -fno-PIC
        -mgeneral-regs-only
        -mno-red-zone
        -fno-stack-protector
        -DKERNEL_MODE
        -DPGLV_4
        $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
        $<$<CONFIG:Release>:-O2>
    )
endfunction()

set(r8169_kernel_layer_SOURCE
    # lifecycle = 构造 / identify / locate / quiesce / online / offline
    # mmio      = read_reg / write_reg / flush_mmio
    # phy       = GPHY_OCP / 固件播放 / 自协商 / 链路
    # tx        = TX 环建立 / 提交 / 回收 / 等待 / 拆除
    # rx        = RX 环建立 / 轮询取证 / tally / 拆除（D0）
    # isr       = MSI-X only 的中断面 + ISR 本体
    # commands  = kshell `r8169` 命令面
    # job       = 后台 TX 阻塞压测作业（独立 kthread + 作业登记）
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_lifecycle.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_mmio.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_phy.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_tx.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_rx.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_isr.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kshell_job.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kshell_commands.cpp
)

add_library(r8169_kernel_module OBJECT ${r8169_kernel_layer_SOURCE})
r8169_apply_kernel_flags(r8169_kernel_module)
