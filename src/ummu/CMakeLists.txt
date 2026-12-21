# UMMU 元数据层模块（VMA / proxy / 绑定）
set(Ummu_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/ummu.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/chunk_release.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/swap.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kswapd.cpp
)

add_library(Ummu_module OBJECT ${Ummu_SOURCE})

target_include_directories(Ummu_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

target_compile_options(Ummu_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4 -DPRINT_OUT
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
