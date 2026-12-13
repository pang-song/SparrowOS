# src/fs/tmpfs/CMakeLists.txt
# =====================================================
# Tmpfs_module —— tmpfs 后端（0.2.0 / M2）
#
# M2-1 交付：
#   · super.cpp   tmpfs_sb_info_t / super_ops（含 put_super）/ vfs_mount_tmpfs
#                 （根 inode + 根 dentry + 根挂载）；
#   · inode.cpp   tmpfs_inode_t 容器（inode + dir union）与 alloc/destroy_inode；
#                 inode_ops / file_ops 两张 vtable（成员在 M2-2 填）；
#   · dir.cpp     tmpfs_dir_t / tmpfs_dirent_t（名字树 + 创建序链）的 find/add/del。
#
# 目录真相独立于 dcache（vfs_0_2_0_tmpfs_struct_draft.md §2 / §3.4）。
# =====================================================

set(Tmpfs_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/super.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/inode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dir.cpp
)

add_library(Tmpfs_module OBJECT ${Tmpfs_SOURCE})

target_include_directories(Tmpfs_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

# 与 Vfs_module 同模板，但**不加 -DPRINT_OUT**：
# 本模块不打印，错误经返回值（-errno）上抛。
target_compile_options(Tmpfs_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
