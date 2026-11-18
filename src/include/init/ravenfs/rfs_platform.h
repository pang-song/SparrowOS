#pragma once
/**
 * rfs_platform.h — 裁剪版 RavenFS 的平台钩子
 *
 * 核心（rfs_io / rfs_mount / rfs_file …）只调用这里的 4 个函数；
 * 每个世界提供自己的实现 TU：
 *   · init.elf  → src/init/ravenfs/rfs_platform_init.cpp
 *                 （page_allocator_v2::free_ram_explore + PHYACC_VA，state=dma；
 *                  时间走 init_time_now，与 fullmemdump 同一个墙钟）
 *   · panic.elf → src/panic/rfs_platform_panic.cpp
 *                 （panic_pmem_alloc + bbs 物理窗，mark=panic_property；
 *                  时间走 panic_time_now，与 panic 的取证时间戳同一个源）
 *   · 宿主自测  → aligned_alloc + VA 当 PA + CLOCK_REALTIME（src/tests）
 *
 * 纪律：
 *   · 返回值只表示“拿到/没拿到”，不做重试；调用方负责回滚。
 *   · 分配的物理页必须**物理连续**，起点按 align 对齐；核心按 DMA 粒度使用。
 *   · log 允许格式化，不要求可重入（单线程世界）。
 */
#include <stdint.h>
#include "util/wall_clock.h"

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

/**
 * 取当前墙钟时间点：**一次调用 = 一个相干瞬间**（宏观 POSIX 秒 + 秒内纳秒），
 * 规格与 fullmemdump 的 `fmd_time_fn` 同一份，见 `util/wall_clock.h`。
 *
 * 为什么必须由平台层给：FS 核心（rfs_dentry / rfs_file …）是裁剪出来的纯逻辑，
 * 它不知道自己在 init.elf、panic.elf 还是宿主编译的测试里跑，也不该知道 RTC /
 * TSC / HPET 的存在。核心只做一件事：拿到时间点就填 inode 的
 *   mtime/ctime/atime（秒） + m_ns_stamp/c_ns_stamp/a_ns_stamp（纳秒余数）。
 * 两处必须一起写——只写秒会让纳秒字段留着上一位主人的残值。
 *
 * 契约：
 *   · 秒与纳秒必须来自同一平台时钟的同一次采样；调用方**不得**自己拼两个来源。
 *   · `posix_s == 0` = 本世界没有墙钟（RTC 读失败 / 未锚定）→ inode 时间戳写 0，
 *     不要编"当前时间"，也不要拿 1970 当合法值参与排序。
 *   · `nanoseconds == 0` = 只有秒级精度，不是"正好整秒"。
 *   · 允许懒初始化（首次调用才读 RTC 并锚定），因此第一次调用可能比后续慢；
 *     不要求可重入/可并发——单线程世界，调用点不加锁。
 *   · 失败不返回错误码：取不到就是 0，FS 侧不因时间戳失败而回滚元数据。
 */
void platform_time_now(wall_clock_point_t* out);

/**
 * init 世界专用：归还 FS 专用堆（g_fs_heap）的物理页。
 *
 * page_allocator_v2 的页状态账本跨世界交接（init → kernel 共用同一份
 * all_pages_arr）；FS 堆页若一直挂在 dma 态，kernel 接班后永远拿不回来。
 * 调用时机 = sink 收尾、`ravenfs_entity_t` 析构之后（堆内分配必须已全部归还）。
 * 仍有残留时拒绝返还（宁可漏在 dma 态，不把活页交给 page_allocator）。
 *
 * panic / 宿主世界不实现也不调用本函数。
 */
void fs_heap_teardown();

} // namespace rfs
