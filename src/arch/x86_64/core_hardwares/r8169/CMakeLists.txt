# r8169（kernel.elf 侧）
#
# 共享核心（controller / phy / phy_fw / rmon / rx）与 init.elf 编的是同一批
# 源文件（src/arch/x86_64/core_hardwares/r8169/）；本模块额外编 kernel 平台
# 与 BDF/BAR 定位。init 侧的实验 wrapper 不在这里。
#
# 第一跳只做编译与「not present」分支；命令注册在下一步。
set(r8169_kernel_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_controller.cpp   # 控制器核心（寄存器/复位/TX）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_rmon.cpp         # RMON 计数器
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_rx.cpp           # RX 环 + 轮询收包
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_phy.cpp          # PHY bring-up / 下电
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_phy_fw.cpp       # PHY 固件播放（opcode 解释器）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_phy_fw_play_core.cpp # 通道/分页换算 + 回调注入
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kernel_env.cpp   # kernel 平台（DMA/MMIO/时间/日志）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kernel_locate.cpp # BDF → ECAM → BAR → UC 窗口
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kernel_fw.cpp     # initramfs 资产 → PHY 固件字节
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_kshell_commands.cpp # kshell `r8169 poll_test`
)

add_library(r8169_kernel_module OBJECT ${r8169_kernel_SOURCE})

target_include_directories(r8169_kernel_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../include
)

target_compile_options(r8169_kernel_module PRIVATE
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
