#pragma once
/**
 * rfs_platform.h — 裁剪版 RavenFS 的平台钩子
 *
 * 核心（rfs_io / rfs_mount / rfs_file …）只调用这里的 3 个函数；
 * 每个世界提供自己的实现 TU：
 *   · init.elf  → src/init/ravenfs/rfs_platform_init.cpp
 *                 （page_allocator_v2::free_ram_explore + PHYACC_VA，state=dma）
 *   · panic.elf → 恒等窗 / 预留物理区（后续）
 *   · 宿主自测  → aligned_alloc + VA 当 PA（src/tests）
 *
 * 纪律：
 *   · 返回值只表示“拿到/没拿到”，不做重试；调用方负责回滚。
 *   · 分配的物理页必须**物理连续**，起点按 align 对齐；核心按 DMA 粒度使用。
 *   · log 允许格式化，不要求可重入（单线程世界）。
 */
#include <stdint.h>

namespace rfs {

struct dma_mem {
    void*    va    = nullptr;   ///< CPU 虚拟地址
    uint64_t pa    = 0;         ///< 设备 DMA 看到的物理地址
    uint64_t bytes = 0;         ///< 实际字节数（页对齐）

    constexpr bool valid() const { return va != nullptr; }
};

/// 分配 bytes 字节物理连续内存，起点按 align（2 的幂）对齐。
bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out);

/// 归还 platform_dma_alloc 的结果；传入无效值必须是 no-op。
void platform_dma_free(dma_mem m);

/// 世界日志出口（init.elf 走 init_printk；panic 走 panic 控制台；宿主走 printf）。
void platform_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace rfs
