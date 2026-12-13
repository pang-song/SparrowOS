# VFS 子系统模块（0.2.0 内核层）
#
# 当前只有测试夹具 test/tmpfs_test.cpp（M0-3 空壳：只注册 `tmpfs_test`
# 一条命令 + help 文本；子命令在 M2 才实现）。VFS core 对象与 tmpfs 后端
# 分别在 M1 / M2 追加进本模块。
set(Vfs_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/object.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test/tmpfs_test.cpp
)

add_library(Vfs_module OBJECT ${Vfs_SOURCE})

target_include_directories(Vfs_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

# 与 Scheduler_module 同模板，但**不加 -DPRINT_OUT**：
# 本模块只通过 handler 的 exec_log_slice& out 输出，不直接用 kout。
target_compile_options(Vfs_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
