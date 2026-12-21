#pragma once
#include <stdint.h>

/*
 * memory/vm_stat.h — 全局单一真相 VM/Swap 事件计数器（0.2.3 阶段 7，R5）
 *
 * 只做「全局事件计数与只读快照」：不扫树、不造第二套页表账本。
 *   · 内部计数器全部 64-bit 原子（__atomic_*），写入点在各子系统短临界区
 *     内完成（host.lock / swap_storage_t::lock / 全局 swap 表锁）或单写者；
 *     同一字段只有一个 update helper，消费侧只读快照；
 *   · mem_total/mem_free 直接取 FreePagesAllocator 的原子计数（水位与
 *     meminfo 同源，不在本模块另存 free）；
 *   · 所有页计数单位 = 4K 页；字节字段 = 页数 × 4096；
 *   · SwapCached 恒 0：本设计「换入即还槽」（swapin 成功同刻归还槽），
 *     磁盘副本作废；保留字段仅对齐 Linux /proc/meminfo 键语义；
 *   · SwapTotal = Σ active storage (pages_count_ - 1)（不含槽 0 保留头）；
 *     SwapFree = Σ active storage free_slots_；
 *   · Cached = CONTENT_INODE + CONTENT_BLOCK 树中 RESIDENT && real_address!=0
 *     的 chunk 按 2^order 折算；不含 BORROWED / SWAPPED / anon / private；
 *   · Dirty = 全部内容树中 RESIDENT && real_address!=0 && kDirty 的 4K 页；
 *   · Writeback = RESIDENT && kOnDma 的出站 DMA 页（文件 sync + swapout）；
 *     SWAPPED && kOnDma（换入读）不计；
 *   · pswpin/pswpout = 成功提交换入/换出的累计 4K 页；
 *   · kswapd_steal = mem_wiring 实际回收成功的 4K 页（drop 与 swapout 成功；
 *     不含普通 munmap/truncate/teardown 释放）。
 */

struct vm_stat_snapshot {
    /* 页单位（4K） */
    uint64_t mem_total_pages;
    uint64_t mem_free_pages;
    uint64_t mem_available_pages;
    uint64_t swap_total_pages;
    uint64_t swap_free_pages;
    uint64_t swap_cached_pages;
    uint64_t cached_pages;
    uint64_t dirty_pages;
    uint64_t writeback_pages;
    uint64_t pswpin_pages;
    uint64_t pswpout_pages;
    uint64_t kswapd_steal_pages;
    /* 字节单位（= pages << 12） */
    uint64_t mem_total_bytes;
    uint64_t mem_free_bytes;
    uint64_t mem_available_bytes;
    uint64_t swap_total_bytes;
    uint64_t swap_free_bytes;
    uint64_t swap_cached_bytes;
    uint64_t cached_bytes;
    uint64_t dirty_bytes;
    uint64_t writeback_bytes;
};

void vm_stat_snapshot_read(struct vm_stat_snapshot* out);

/* ── 单一字段更新 helper（调用方持对应子系统锁；内部无锁原子）── */
void vm_stat_swap_total_add(uint64_t pages);
void vm_stat_swap_total_sub(uint64_t pages);
void vm_stat_swap_free_add(uint64_t pages);
void vm_stat_swap_free_sub(uint64_t pages);
void vm_stat_cached_add(uint64_t pages);
void vm_stat_cached_sub(uint64_t pages);
void vm_stat_dirty_add(uint64_t pages);
void vm_stat_dirty_sub(uint64_t pages);
void vm_stat_writeback_add(uint64_t pages);
void vm_stat_writeback_sub(uint64_t pages);
void vm_stat_pswpin_add(uint64_t pages);
void vm_stat_pswpout_add(uint64_t pages);
void vm_stat_kswapd_steal_add(uint64_t pages);

/* 仅宿主单测/运行期测试复用时清零全局事件计数（不用于生产观测）。 */
void vm_stat_reset_for_test();
