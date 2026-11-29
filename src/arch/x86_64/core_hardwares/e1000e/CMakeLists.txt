# e1000e（kernel.elf 侧：82574 家族 TX 闭环 + H1 PHY 复用层）
#
# 一个 OBJECT 库：设备对象实现 + PHY 家族 profile + kshell 命令面。
# 硬件契约头在 src/include/arch/x86_64/core_hardwares/e1000e/，跨世界共享，
# 不在这里编。
#
# H1 起 PHY 差异走 `phy_access.hpp` 的 family_ops：`phy_mdic.cpp` 是共用
# MDIC 传输，`family_82574.cpp` 是第一个 profile；H2 的 `family_pch.cpp`
# 按同样形状加入，共用层（`device_v1_*.cpp`）不动。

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
    # 设备对象按职责拆成六个 TU（纯移动，无逻辑变化）。拆分边界：
    #   lifecycle = 构造 / identify / locate / 只读挂载 / quiesce / probe / offline
    #   mmio      = read_reg / write_reg / flush_mmio（唯一直接碰窗口的函数）
    #   phy       = PHY 段 + 链路观测 + `e1000e phy*` 底座
    #   tx        = TX 环建立 / 提交 / 回收 / 等待 / 拆除
    #   rx        = RX 环建立 / 轮询排空 / 拆除
    #   isr       = MSI 面 + ISR 本体
    # `device_v1_internal.hpp` 是私有共用片段（不是 src/include 的契约头）。
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_lifecycle.cpp    # 设备对象：阶段推进 + 只读临时挂载
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_mmio.cpp         # 设备对象：寄存器窗口访问器
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_phy.cpp          # 设备对象：PHY 段 / 链路观测
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_tx.cpp           # 设备对象：TX 环与数据面
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_rx.cpp           # 设备对象：RX 环（R0 轮询）
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1_isr.cpp          # 设备对象：MSI + ISR
    ${CMAKE_CURRENT_SOURCE_DIR}/phy_mdic.cpp               # H1：共用 MDIC 传输 + BMCR 上电 + PHY ID
    ${CMAKE_CURRENT_SOURCE_DIR}/family_82574.cpp           # H1：82574/82583 profile + 4 个 ops
    ${CMAKE_CURRENT_SOURCE_DIR}/family_pch.cpp             # H2a：I219 PCH profile（HV 只读地址规则）
    ${CMAKE_CURRENT_SOURCE_DIR}/family_pch_nvm.cpp         # R0.5：I219 NVM 字读（flash 窗口，SPT+）
    # kshell `e1000e` 命令面：一条重命令一个文件，共享声明在
    # e1000e_kshell_internal.hpp（本目录私有）；commands.cpp 只留分发与注册。
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_commands.cpp # 总述 + 顶层分发 + 命令表
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_job.cpp      # 单设备单作业状态机 + 静态文本环
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_support.cpp  # 设备句柄 / 解析 / 自动定位 / 帧缓冲
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_online.cpp   # online / offline
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_tx.cpp       # tx / txhold
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_hello.cpp    # hello（25 B 契约帧）
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_burst.cpp    # burst（环回收压测）
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_rx.cpp       # rx（R0 / D0 裸轮询）
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_diag.cpp     # status / jobs / regs / phy*
)

add_library(e1000e_kernel_module OBJECT ${e1000e_kernel_layer_SOURCE})
e1000e_apply_kernel_flags(e1000e_kernel_module)
