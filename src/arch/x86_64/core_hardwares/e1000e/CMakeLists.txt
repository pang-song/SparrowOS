# e1000e（kernel.elf 侧，第一跳：QEMU 82574L 上跑通 TX）
#
# 只有一个 OBJECT 库：设备对象实现 + kshell 命令面。硬件契约头在
# src/include/arch/x86_64/core_hardwares/e1000e/，跨世界共享，不在这里编。
#
# 第一跳刻意不接中断 / RX / NVM / PHY；将来加这些文件时按「一个子系统
# 一个逻辑变更」拆，不要把 IRQ 和 RX 塞进同一个 commit。

function(e1000e_apply_kernel_flags target)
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

set(e1000e_kernel_layer_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1.cpp              # 设备对象：locate/quiesce/tx_setup/TX 数据面
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_commands.cpp # kshell `e1000e`
)

add_library(e1000e_kernel_module OBJECT ${e1000e_kernel_layer_SOURCE})
e1000e_apply_kernel_flags(e1000e_kernel_module)
