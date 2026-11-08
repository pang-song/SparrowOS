# cmake/r8169_core_sources.cmake
# =====================================================
# r8169 共享核心源清单 —— **唯一一份**。
#
# 约束（见 Docs/r8169/interrupt_test_draft.md §12）：
#   · 这里的文件必须保持「纯轮询、无锁、无线程、无中断」；
#   · 只依赖 r8169::platform 抽象，不得 include Scheduler / Interrupt /
#     lock / ktime / printk / shell / efi 等世界头；
#   · init.elf、panic.elf、kernel.elf 三个世界都从这里取同一批源文件，
#     各自用自己的编译选项与 platform 实现（同一份源码，三套 .o）。
#
# 新增共享文件只改这一处；只服务 kernel 的文件必须放进
# src/arch/x86_64/core_hardwares/r8169/kernel/，不得混进来。
# =====================================================

set(R8169_CORE_SOURCES
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_controller.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_bring_up.cpp   # bring-up 顺序（复位/PHY/环启动）
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_rmon.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_rx.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy_fw.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_phy_fw_play_core.cpp
)
