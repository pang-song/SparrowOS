# src/fs/bdev/CMakeLists.txt
# =====================================================
# Bdev_module —— 0.2.2.5 S2 块设备宿主核心（VFS 侧独立 OBJECT 库）
#
# 落点按 D0-5 归 VFS 模块：src/include/fs/bdev/（公共头）+ src/fs/bdev/（实现）；
# 不放 src/block（block 层只提供 gendisk/block_device/bio 通用值/驱动接口）。
#
# 组成：
#   · bdev_registry.cpp  全局侵入链 bdev 表 / dev_t 编码与 minor 分配 /
#                        伪 bdevfs sb / bdev inode 生命周期 / pin-unpin /
#                        最小观测计数器
#   · bdev_host.cpp      CONTENT_BLOCK content_host_ops（load/sync/evict/
#                        range/note_writable_map）、readpage_paddr、页缓存读写
#   · bdev_ops.cpp       inode_ops（readpage_paddr/read_kernel）与 file_ops
#                        （read/write/fsync/ioctl/release）
#
# 本模块不加 -DPRINT_OUT：不打印，错误经返回值（KURD/负 errno）上抛。
# =====================================================

set(Bdev_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_registry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_host.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_ops.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_nodes.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_devnodes.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/bdev_kshell_commands.cpp
)

add_library(Bdev_module OBJECT ${Bdev_SOURCE})

target_include_directories(Bdev_module PRIVATE
    /usr/include/efi/
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../block
)

target_compile_options(Bdev_module PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>: -nostdlib -ffreestanding -fno-use-cxa-atexit
    -fno-exceptions -fno-threadsafe-statics -fno-rtti -fno-PIC
    -mgeneral-regs-only -mno-red-zone -fno-stack-protector
    -DKERNEL_MODE -DPGLV_4 -DPRINT_OUT
    $<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
    $<$<CONFIG:Release>:-O2> >
)
