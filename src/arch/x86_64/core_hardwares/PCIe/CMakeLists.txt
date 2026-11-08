# PCIe 枚举与配置模块
set(PCIe_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/PCIe.cpp
    # ECAM 只读访问器（BDF → 已映射窗口，32 位唯一读原语）
    ${CMAKE_CURRENT_SOURCE_DIR}/pcie_config.cpp
    # type-0 BAR 版面探测（关 DMA/解码 → 全 1 → 恢复）
    ${CMAKE_CURRENT_SOURCE_DIR}/pcie_type0_bars.cpp
    # kshell `lspci`（-f raw|parse|both / -v..-vvv / -B）
    ${CMAKE_CURRENT_SOURCE_DIR}/pcie_kshell_commands.cpp
)

add_library(PCIe_module OBJECT ${PCIe_SOURCE})

target_include_directories(PCIe_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../include
)

target_compile_options(PCIe_module PRIVATE
    -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics
    -fno-builtin -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4 -DPRINT_OUT
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2>
)
