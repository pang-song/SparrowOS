# 创建内存管理模块的对象文件，用于内核空间
# 包含内核池内存管理、物理内存段管理等相关功能的实现文件
set(MEMORY_SOURCE 
    ${CMAKE_CURRENT_SOURCE_DIR}/page_frame_state_mgr.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kpoolmemmgr.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/arch/x86_64/AddresSpace.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/arch/x86_64/AddresSpace_lowhalf.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/arch/x86_64/KspacMapMgr.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/out_surfaces.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/PhyAddrAccessor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/FreePagesAllocator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/FreePagesAllocator_BCB.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/FreePagesAllocator_BCB_exact.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/vm_pressure.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/vm_stat.cpp
)

add_library(Mem_module OBJECT ${MEMORY_SOURCE})

# kemalloc 主干（Phase 0/1）：仅登记编译目标，本阶段不注入 kernel.elf。
add_subdirectory(kemalloc)

# 设置私有包含目录，指定编译时需要的头文件搜索路径
# 包括上层目录的include目录和当前目录下的includes目录
target_include_directories(Mem_module PRIVATE
"/usr/include/efi/"
${CMAKE_CURRENT_SOURCE_DIR}/../include
    )

    # 设置编译选项，添加-fPIC选项以生成位置无关代码
    target_compile_options(
        Mem_module PRIVATE 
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
        #-fno-asynchronous-unwind-tables
         -DKERNEL_MODE
         -DPGLV_4
         -DPRINT_OUT
         $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
         $<$<CONFIG:Release>:-O2>
         
    )

