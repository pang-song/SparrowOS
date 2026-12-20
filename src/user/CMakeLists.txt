# 用户态系统调用子系统模块（x86 强相关入口骨架 + 各域系统调用实现）
set(User_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/syscall.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/usys_mm.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/usys_vfs.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/usys_process.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/user_mem.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/ummu_fault_default.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/uproc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/elf_image.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/process_map.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/process_create.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/proc_report.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/group_terminate.cpp
)

add_library(User_module OBJECT ${User_SOURCE})

target_include_directories(User_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

target_compile_options(User_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4 -DPRINT_OUT
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
