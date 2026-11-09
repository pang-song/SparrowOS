# interface-flags.cmake — 可复用编译选项 INTERFACE 库
# ====================================================
# 使用方式：target_link_libraries(my_target PRIVATE <name>)

# 1. 内核基础编译选项
add_library(kspace_base_flags INTERFACE)
target_compile_options(kspace_base_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -Wall -Wextra
    -ffreestanding
    -fno-exceptions
    -fno-rtti
    -fno-PIC
    -fno-stack-protector
    >
)

# 2. x86 架构专用编译选项
add_library(x86_kflags INTERFACE)
target_compile_options(x86_kflags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -mgeneral-regs-only
    -mno-red-zone
    >
)

# 3. 预处理器宏定义
add_library(cpp_macro INTERFACE)
target_compile_definitions(cpp_macro INTERFACE
    KERNEL_MODE
    PGLV_4
)

# 4. NASM 汇编器选项
add_library(nasm_flags INTERFACE)
target_compile_options(nasm_flags INTERFACE
    $<$<COMPILE_LANGUAGE:ASM_NASM>:-felf64>
)

# 5. 全局头文件路径
add_library(kspace_global_includes INTERFACE)
target_include_directories(kspace_global_includes INTERFACE
    "${CMAKE_SOURCE_DIR}/src/include"
)

# 6. 子系统 OBJECT 库的标准 freestanding 选项
#
#    宪法 §1.3：每个子系统 = OBJECT 库，各自按需注入 kernel/init/panic。
#    init/panic 侧的平台中立模块（nvme_boot / block / ravenfs / boot_mm /
#    boot_util）共用这一组，模块 CMakeLists 因此只剩「源文件清单 + 一行
#    target_link_libraries」，不再各自复制 15 行选项。
#
#    两点刻意不包含：
#      · -DPRINT_OUT —— 这些模块只经平台钩子（nvme::platform::log /
#        rfs::platform_log）输出，不直接编 kout/printk 的 PRINT_OUT 分支；
#        哪个模块真需要，自己在模块档里 target_compile_definitions 加。
#      · -msse2 —— init.elf 的 GPR-only 豁免（宪法 §1.3 例外）只覆盖
#        init.elf 自己编的 TU；模块 .o 要能原样链进 panic.elf，必须守
#        -mgeneral-regs-only。
add_library(freestanding_module_flags INTERFACE)
target_compile_options(freestanding_module_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics
    -fno-builtin -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2 -g -gdwarf-4>
    -fno-asynchronous-unwind-tables
    >
)
