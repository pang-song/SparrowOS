# SpDB RX 前端（e1000e 的正式 sink 归属地）
#
# 设计正本：Docs/NIC_I219/e1000e_rx_formal_draft.md §4。
# 只做「sink 投递 → 槽环 → 单消费者阻塞/唤醒」；不解析载荷、不做位图。

set(spdb_net_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/spdb_rx.cpp
)

add_library(spdb_net_module OBJECT ${spdb_net_SOURCE})

target_include_directories(spdb_net_module PRIVATE
    /usr/include/efi/
    ${CMAKE_SOURCE_DIR}/src/include
)

target_compile_options(spdb_net_module PRIVATE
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
