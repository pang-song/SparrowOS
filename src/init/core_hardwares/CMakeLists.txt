# src/init/core_hardwares/CMakeLists.txt
# =====================================================
# init 侧的硬件子系统。分两类，判据写在每个库的注释里：
#
#   平台中立（init.elf 与 panic.elf 注入同一批 .o）
#     · nvme_boot_module —— 轮询 NVMe 驱动本体（platform 钩子外部注入）
#     · block_module      —— GPT 只读解析 + 分区块设备视图
#
#   仅 init.elf（UEFI 世界才有这些前置条件）
#     · e1000e_module     —— e1000e 探针 / PCH bringup / TX 冒烟
#     · init_gop_module   —— UEFI GOP 帧缓冲
#
# 与 kernel.elf 的 NVMe_module（src/arch/x86_64/core_hardwares/NVMe/，
# 中断 + 调度 + MSI-X 世界）是两套互不相干的实现，名字刻意不撞。
# =====================================================

# ── 轮询 NVMe 驱动本体（平台中立）──────────────────────
# 只认 nvme::platform / nvme::scan_platform 两个抽象；BAR0 映射、DMA、
# 时间、日志全部由调用者的平台实现提供。init 侧是 nvme_init_env.cpp，
# panic 侧是 panic_nvme.cpp。
set(nvme_boot_SOURCE
    # 命令构造层与 kernel.elf 共用同一批纯函数源文件（见
    # src/include/arch/x86_64/core_hardwares/NVMe/cmd_build.h）。
    # 驱动本体（队列/寄存器/平台钩子）仍各自独立，不共享。
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/NVMe/cmd_admin_identify.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/NVMe/cmd_admin_features.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/NVMe/cmd_admin_queue.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/NVMe/cmd_io_rw.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/NVMe/cmd_io_maint.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_prp.cpp         # PRP1/PRP2
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_controller.cpp  # 控制器寄存器/队列
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_io.cpp          # 分片/边界
    ${CMAKE_CURRENT_SOURCE_DIR}/nvme_pci_scan.cpp    # ACPI/PCIe 找盘（DMAR + MCFG→ECAM→BAR0）
)

add_library(nvme_boot_module OBJECT ${nvme_boot_SOURCE})

target_include_directories(nvme_boot_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(nvme_boot_module PRIVATE freestanding_module_flags)

# ── 块层：GPT + 分区视图（平台中立）────────────────────
# 纯数据结构解析（CRC32 来自 boot_util_module，UUID 同样）。
set(block_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/gpt.cpp              # GPT 只读解析
    ${CMAKE_CURRENT_SOURCE_DIR}/partition_device.cpp # GPT 分区块设备视图
)

add_library(block_module OBJECT ${block_SOURCE})

target_include_directories(block_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(block_module PRIVATE freestanding_module_flags)

# ── e1000e（仅 init.elf）──────────────────────────────
# 依赖 UEFI 世界的 PCIe 定位与 init_platform，panic 侧不上网，故不共享。
set(e1000e_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_probe.cpp       # 硬件契约探针
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_init_env.cpp    # init 平台 + PCIe 定位
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_controller.cpp  # 单队列 TX/RX
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_pch_bringup.cpp # I219/PCH 生命周期
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_tx_hello.cpp    # 第一帧 TX 冒烟
)

add_library(e1000e_module OBJECT ${e1000e_SOURCE})

target_include_directories(e1000e_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(e1000e_module PRIVATE freestanding_module_flags)

# ── r8169（init.elf）──────────────────────────────────
# 共享核心（controller / phy / phy_fw / rmon / rx）已搬到
# src/arch/x86_64/core_hardwares/r8169/，由 init.elf 与 kernel.elf 各自编译
# 同一份源；本文件只列 init 侧实验 wrapper 与平台适配器。
# 第一跳：只读寄存器版面探针 + scan 面平台适配器。同样依赖 UEFI 世界的
# PCIe 定位，panic 侧不上网。
set(r8169_SOURCE
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_controller.cpp # 控制器核心
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_rmon.cpp       # RMON 计数器
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_rx.cpp         # RX 环 + 轮询收包
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy.cpp        # PHY 正规 bring-up / 下电
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy_fw.cpp     # PHY 固件播放（opcode 解释器）
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy_fw_play_core.cpp # 通道/分页换算 + 回调注入
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_probe.cpp     # 硬件契约探针
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_locate.cpp    # 定位 + BAR 版面 + 开窗
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_reset_experiment.cpp # 复位判据（实体机实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_clock_ruler.cpp # 时基尺子（W-T1 + W-T4 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_tx_timeline.cpp # 完成语义（W-C1 + W-W1 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_tx_hello.cpp   # 首帧 TX 冒烟（3 轮幂等）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_fwd_window.cpp # 对端转发窗口（W-W3 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_rx_window.cpp  # 轮询收包闭环（W-R1 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_rx_reset.cpp    # 同轮复位后重收（W-R3 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_jumbo.cpp        # 9K 巨帧收发（W-J1 实验）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_phy_fw_play.cpp # 固件播放的 init 半边（取文件/通道换算）
    ${CMAKE_CURRENT_SOURCE_DIR}/r8169_init_env.cpp  # init 平台（scan 面 + 驱动面）
)

add_library(r8169_module OBJECT ${r8169_SOURCE})

target_include_directories(r8169_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(r8169_module PRIVATE freestanding_module_flags)

# ── UEFI GOP 帧缓冲（仅 init.elf）──────────────────────
# 唯一一个直接 include <efi.h> 的 init 模块（只为 PixelBlueGreenRed... 枚举），
# 走 gnu_efi_headers 的纯头文件接口，不链 libefi。
add_library(init_gop_module OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/init_gop.cpp
)

target_include_directories(init_gop_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(init_gop_module PRIVATE
    freestanding_module_flags
    gnu_efi_headers
)
