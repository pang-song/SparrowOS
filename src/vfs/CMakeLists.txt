# VFS 子系统模块（0.2.0 内核层）
#
# 当前有测试夹具 test/tmpfs_test.cpp（M0-3 空壳：只注册 `tmpfs_test`
# 一条命令 + help 文本；子命令在 M2 才实现）、core 对象（M1-1 object.cpp）、
# 全局 dcache / inode_hash（M1-2）、view/mount/path（M1-3）与路径解析
# （M2-3a namei.cpp）、打开/建目录/删除/读写助手（M2-3b open.cpp）、
# 每进程 fd 红黑树（M3-1 fd_table.cpp）。
# 子挂载与 tmpfs 后端在 M2 追加。
set(Vfs_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/object.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/inode_host.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/writeback.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/inode_read.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/private_file.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dcache.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/inode_hash.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/view.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/mount.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/namei.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/namespace.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/cwd.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/open.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/readdir.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/fd_table.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/kshell_view.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/initramfs_dissolve.cpp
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
