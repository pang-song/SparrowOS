# kemalloc OBJECT 库（Phase 0 + Phase 1）。
#
# 核心 TU（sc / slab / kemalloc）与宿主测试共用同一份源码；本目标只登记
# 内核态编译（含 port_kernel.cpp）。本阶段**不**把 kemalloc_module 注入
# kernel.elf 链接（M2/Phase 6 才接），此处仅保证内核 flags 下可编译。

set(KEMALLOC_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/sc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/slab.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/meta_pool.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/pagemap.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bins.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/extent.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cache.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/sweeper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kemalloc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/port_kernel.cpp
)

add_library(kemalloc_module OBJECT ${KEMALLOC_SOURCE})

target_include_directories(kemalloc_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

target_compile_options(
    kemalloc_module PRIVATE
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
