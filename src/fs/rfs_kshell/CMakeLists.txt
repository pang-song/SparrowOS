# src/fs/rfs_kshell/CMakeLists.txt
# =====================================================
# rfs_kshell_module —— kshell `rfs_trimmed` 命令层（M1：list/vol/mount/umount）
#
# 组成：
#   · rfs_platform_kernel.cpp  RavenFS 四平台钩子的 kernel.elf 实现（FPA+PHYACC /
#                              printk / ktime 墙钟）；
#   · rfs_blkdev_kblk.{h,cpp}  blk::device（init 方言）→ 一个 kblk::block_device
#                              窗口的适配器；
#   · rfs_trimmed_handles.{h,cpp} 1024 槽句柄表（generation + slot，所有盘符共用）；
#   · rfs_trimmed_state.{h,cpp} 26 盘符槽 / 4 卷上限 / pin 配对 / dead 语义；
#   · rfs_trimmed_kshell.cpp   命令面 + 注册；
#   · rfs_log_backend.{h,cpp}  kshell 日志卷后端（M2：状态机 + 卷租约，暂不接环）；
#   · rfs_log_kshell.cpp       `log status` / `log mount` 命令。
#
# GPT 解析器只有一份（src/block/gpt.h，不在 src/include 下），故显式加
# src/block 到私有 include 路径；不复制 CRC/端序实现。
# uuid.cpp 也编进本库：ravenfs_module 的 rfs_volume.cpp 引用 uuid::equal，
# 而 kernel.elf 没有链 init 侧的 boot_util_module；本模块同时用它格式化
# SB UUID 文本。符号只此一份。
# =====================================================

set(rfs_kshell_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_platform_kernel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_lock_kernel.cpp   # RavenFS 锁钩子（kmutex/krwlock）
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_blkdev_kblk.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_trimmed_handles.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_trimmed_state.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_trimmed_kshell.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_trimmed_dump.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_log_backend.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_log_kshell.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_aux_log.cpp
    ${CMAKE_SOURCE_DIR}/src/utils/uuid.cpp
)

add_library(rfs_kshell_module OBJECT ${rfs_kshell_SOURCE})

target_include_directories(rfs_kshell_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
    ${CMAKE_SOURCE_DIR}/src/block        # gpt.h（kernel 侧只读 GPT 解析）
)

# 宪法 §1.3 的标准 freestanding 选项组，见 cmake/interface-flags.cmake §6
target_link_libraries(rfs_kshell_module PRIVATE freestanding_module_flags)
