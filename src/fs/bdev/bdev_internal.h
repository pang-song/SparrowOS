#pragma once

#include <cerrno>

/* fs/bdev/bdev_internal.h — bdev 模块内部跨 TU 声明（不对外暴露）
 * 落点：src/fs/bdev/；不属于公共头，不放进 src/include。 */

#include <stdint.h>
#include <cerrno>

#include "fs/bdev/bdev.h"

/* ── registry 侧内部辅助 ── */
void bdev_inode_free_pages(inode_t* ino);

/* ── 观测计数器递增（原子 relaxed；bdev_registry.cpp 实现）── */
void bdev_stats_note_load_request();
void bdev_stats_note_cache_hit();
void bdev_stats_note_cache_miss();
void bdev_stats_note_readpage_request();
void bdev_stats_note_readpage_error();
void bdev_stats_note_writeback_attempt();
void bdev_stats_note_writeback_success(uint64_t bytes);
void bdev_stats_note_writeback_error();
void bdev_stats_note_fsync();
void bdev_stats_note_release();
void bdev_stats_note_evict_attempt();
void bdev_stats_note_evict_error();

/* ── bdev_host.cpp 暴露给 bdev_ops.cpp 的内部实现 ── */
int bdev_readpage_paddr_entry(inode_t* ino, uint64_t page_off, phyaddr_t pa,
                              void* kva);
kblk::status bdev_disk_read_page_for_read_kernel(bdev_entry_t* e,
                                                 uint64_t page_off,
                                                 phyaddr_t pa, void* kva);
