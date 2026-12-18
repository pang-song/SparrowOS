# src/init/ravenfs/CMakeLists.txt
# =====================================================
# ravenfs_module —— RavenFS 裁剪版核心（**平台中立**）
#
# 契约：核心只认 `rfs_platform.h` 的 4 个钩子
#   platform_dma_alloc / platform_dma_free / platform_log / platform_time_now
# 每个世界各写一份实现 TU：
#   · init.elf  → src/init/ravenfs/rfs_platform_init.cpp（page_allocator_v2 + PHYACC_VA）
#   · panic.elf → src/panic/rfs_platform_panic.cpp（panic_pmem + bbs 物理窗）
#   · 宿主自测  → tests/host（aligned_alloc + CLOCK_REALTIME）
# 那两个平台 TU **不在这里**，它们各归自己的镜像；本库只装核心，
# 所以 init.elf / panic.elf 注入的是同一批 .o，链接进两个不同的世界。
# =====================================================

set(ravenfs_SOURCE
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_io.cpp         # 块 I/O 核心
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_mount.cpp      # 挂载/超级块
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_iplane.cpp     # inode 平面
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_nameplane.cpp  # 名字平面
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_alloc.cpp      # 分配器（fr 快照 / 块操作包装）
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_alloc_core.cpp # 纯内存核心（blk_group / fr_space / inode_space）
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_dentry.cpp     # 目录项
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_file.cpp       # 文件读写
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_extent.cpp     # 扩展区
    ${CMAKE_CURRENT_SOURCE_DIR}/entity.cpp         # entity 视图
)

add_library(ravenfs_module OBJECT ${ravenfs_SOURCE})

target_include_directories(ravenfs_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

# 宪法 §1.3 的标准 freestanding 选项组，见 cmake/interface-flags.cmake §6
target_link_libraries(ravenfs_module PRIVATE freestanding_module_flags)

# rfs_volume.cpp 是「裸设备 → 整盘/GPT 分区认卷」的 init/panic 入口，依赖
# init 世界的 blk::device + gpt::read_table + partition_device。它不进
# ravenfs_module：kernel.elf 的认卷走 kblk::gendisk 窗口，不该把 init 方言的
# GPT/分区块设备拖进内核镜像。init.elf / panic.elf 额外注入本库。
add_library(ravenfs_volume_module OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_volume.cpp
)
target_include_directories(ravenfs_volume_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)
target_link_libraries(ravenfs_volume_module PRIVATE freestanding_module_flags)
