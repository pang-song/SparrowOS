# e1000e（kernel.elf 侧：82574 家族 TX 闭环 + H1 PHY 复用层）
#
# 一个 OBJECT 库：设备对象实现 + PHY 家族 profile + kshell 命令面。
# 硬件契约头在 src/include/arch/x86_64/core_hardwares/e1000e/，跨世界共享，
# 不在这里编。
#
# H1 起 PHY 差异走 `phy_access.hpp` 的 family_ops：`phy_mdic.cpp` 是共用
# MDIC 传输，`family_82574.cpp` 是第一个 profile；H2 的 `family_pch.cpp`
# 按同样形状加入，共用层（device_v1.cpp）不动。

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
    ${CMAKE_CURRENT_SOURCE_DIR}/device_v1.cpp              # 设备对象：locate/quiesce/PHY 段/tx_setup/TX 数据面
    ${CMAKE_CURRENT_SOURCE_DIR}/phy_mdic.cpp               # H1：共用 MDIC 传输 + BMCR 上电 + PHY ID
    ${CMAKE_CURRENT_SOURCE_DIR}/family_82574.cpp           # H1：82574/82583 profile + 4 个 ops
    ${CMAKE_CURRENT_SOURCE_DIR}/family_pch.cpp             # H2a：I219 PCH profile（HV 只读地址规则）
    ${CMAKE_CURRENT_SOURCE_DIR}/e1000e_kshell_commands.cpp # kshell `e1000e`
)

add_library(e1000e_kernel_module OBJECT ${e1000e_kernel_layer_SOURCE})
e1000e_apply_kernel_flags(e1000e_kernel_module)
