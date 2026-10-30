# serial — 三端共用轮询串口（16550）
#
# OBJECT 库：同一份实现同时注入 kernel.elf / init.elf / panic.elf。
# 宪法 §1.3：每个子系统一个 OBJECT 库，各自按需注入镜像。
# 本模块刻意不依赖任何其它模块（无调度、无日志环、无 libc），
# 故 panic.elf 这种"没有运行时"的世界也能直接链。
set(serial_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/serial_port.cpp
)

add_library(serial_module OBJECT ${serial_SOURCE})

target_include_directories(serial_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_compile_options(serial_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-builtin -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
