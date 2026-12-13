# src/fs/tmpfs/CMakeLists.txt
# =====================================================
# Tmpfs_module —— tmpfs 后端（0.2.0 / M2）
#
# M2-1 交付：
#   · super.cpp   tmpfs_sb_info_t / super_ops（含 put_super）/ vfs_mount_tmpfs
#                 （根 inode + 根 dentry + 根挂载）；
#   · inode.cpp   tmpfs_inode_t 容器（inode + dir union）与 alloc/destroy_inode；
#                 tmpfs_inode_new 工厂；inode_ops / file_ops 两张 vtable；
#   · dir.cpp     tmpfs_dir_t / tmpfs_dirent_t（名字树 + 创建序链）的 find/add/del；
#   · namei.cpp   名字操作五回调：lookup / create / mkdir / unlink / rmdir。
#   · symlink.cpp 符号链接后端：symlink（目标写进页树）+ readlink（M5-1）。
#
# M2-2b 追加：
#   · pages.cpp        通用页数据面（read / write / truncate / release_all），
#                      只依赖 4 个 extern "C" 钩子，宿主单测可直接链接；
#   · pages_kernel.cpp 4 个钩子的 kernel 实现（FPA / PHYACC_VA / ktime）。
#
# 目录真相独立于 dcache（vfs_0_2_0_tmpfs_struct_draft.md §2 / §3.4）。
# =====================================================

set(Tmpfs_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/super.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/inode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/dir.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/namei.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/symlink.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/pages.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/pages_kernel.cpp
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
