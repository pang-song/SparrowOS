# r8169（kernel.elf 侧）
#
# 本目录分成两层，依赖方向只有一条：kernel 层 → 共享核心。
#
#   r8169_core_kernel   —— 共享核心（纯轮询、无锁、无线程、无中断）
#                          源清单唯一一份：cmake/r8169_core_sources.cmake
#   r8169_kernel_module —— kernel 专有层（平台适配、BDF/BAR 定位、
#                          kshell 命令；后续 MSI-X / ISR / worker 也进这里）
#
# 两道守卫：
#   · 共享核心编 R8169_CORE_TU；核心 .cpp 里若出现 R8169_KERNEL_LAYER 直接 #error；
#   · kernel 专有层编 R8169_KERNEL_LAYER；kernel/ 下的头文件若被核心包含直接 #error。
# 另有 Tools/r8169-guard/check.sh 做 include / 符号级检查。

include(${CMAKE_SOURCE_DIR}/cmake/r8169_core_sources.cmake)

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
        -DPRINT_OUT
        $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
        $<$<CONFIG:Release>:-O2>
    )
endfunction()

# ── 共享核心（kernel.elf 世界的一份 .o）────────────────────────
add_library(r8169_core_kernel OBJECT ${R8169_CORE_SOURCES})
r8169_apply_kernel_flags(r8169_core_kernel)
target_compile_definitions(r8169_core_kernel PRIVATE R8169_CORE_TU=1)

# ── kernel 专有层 ──────────────────────────────────────────────
set(r8169_kernel_layer_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_env.cpp     # kernel 平台（DMA/MMIO/时间/日志）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_locate.cpp  # BDF → ECAM → BAR → UC 窗口
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_fw.cpp      # initramfs 资产 → PHY 固件字节
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_online.cpp   # online/offline 生命周期（M0.2，无中断）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_msix_decode.cpp     # MSI-X cap 纯解码（宿主可测）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_msix.cpp     # MSI-X 管线（M0.3 建，M1b arm）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_isr.cpp      # 唯一中断向量（M1b：TX 先、RX 后）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_board.cpp           # 共享画板（堆 + 静态指针，M0.4）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_l2.cpp        # L2 帧事件环（M1a）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_rx_sub.cpp    # 四个 RX 订阅者（M1a）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_rxlog.cpp     # 每类纯文本落盘（M1a）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_rx.cpp       # rx_worker 骨架（M0.4）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_tx.cpp       # TX 通道（M2a：零拷贝 + per-entry waitq）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_tx_stress.cpp # TX 单压作业（H1：tx burst）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_icmp.cpp     # ICMP echo 载荷（M2a 首个 TX 用例）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_fullup.cpp   # 完全体 bring-up（M2a）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kernel_dump.cpp     # 全量内存转储线程（M2c）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel/r8169_kshell_commands.cpp # kshell `r8169`
)

add_library(r8169_kernel_module OBJECT ${r8169_kernel_layer_SOURCE})
r8169_apply_kernel_flags(r8169_kernel_module)
target_compile_definitions(r8169_kernel_module PRIVATE R8169_KERNEL_LAYER=1)
