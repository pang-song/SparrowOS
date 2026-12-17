#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/writeback.h — 通用 content host 页缓存回写 / 驱逐驱动（0.2.2.5 S1）
 *
 * 职责：提供与具体后端解耦的页缓存状态机驱动——
 *   · vfs_host_writeback_range：按 host 偏移区间 [off_lo, off_hi) 扫描 PTE
 *     dirty 位补标脏，再按 sync 协议（kDirty/kWriteback/pin 快照 → 锁外
 *     ops->sync → 回锁收尾）分批回写；
 *   · vfs_host_evict_chunk：单 chunk 驱逐（干净页摘树 + 释放帧；脏页先按
 *     sync 协议回写成功再丢；busy/BORROWED 拒绝，失败不丢帧）。
 *
 * 本切片（0.2.2.5 S1）只交付 helper 与宿主单测：不接 VFS syscall、不新增
 * bdev host、不启动后台驱逐线程。
 *
 * 锁/上下文契约（详见 Docs/LockDiscipline.md §3.2 VFS/UMMU 行）：
 *   · 调用方不得持 host.lock / i_lock / vm.lock / AddressSpace::lock；须处于
 *     可睡眠线程态（SHADOW / IF=1），因为内部会调 ops->sync（块 I/O）与
 *     AddressSpace::scan_clear_pte_dirty（TLB shootdown）。
 *   · host.lock 内只做页树查找 / flags / pin 快照与摘树；kblk / FPA 分配释放 /
 *     AddressSpace / 睡眠一律在锁外。
 *   · sync 回调以「c 已 pin、kWriteback 已置、kDirty 已清」的协议调用，且
 *     调用方不持 host.lock；失败恢复 kDirty/清 kWriteback/还 pin，并返回首错。
 *   · 失败返回错误 KURD（优先透传 ops->sync / mark_dirty 的首错；参数错误用
 *     ummu_fetch_page_error 复用既有 VMM/UMMU FETCH_PAGE 拓扑）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include <abi/os_error_definitions.h>   /* KURD_t */
#include "ummu/host.h"                  /* content_host_t / chunk */

/* 按 host 区间 [off_lo, off_hi) 回写脏页：
 *   1) 先调 ummu_mark_dirty_from_ptes(host, off_lo, off_hi) 补抓 PTE D 位；
 *   2) host.lock 内分批收集候选（RESIDENT && real_address!=0 && kDirty &&
 *      !kWriteback，且与区间相交）；锁内清 kDirty、置 kWriteback、pin++；
 *   3) 放锁逐个调 host->ops->sync(host, off, c)；
 *   4) 成功回锁清 kWriteback、pin--（不清 I/O 期间新置的 kDirty）；失败清
 *      kWriteback、恢复 kDirty、pin--，记录首错，继续处理后续候选；
 *   5) 循环分批直到区间扫完，返回首错或成功（无 sync 回调时 no-op 成功）。
 * 区间边界按页向下/向上取整；off_lo >= off_hi 成功空操作。 */
KURD_t vfs_host_writeback_range(content_host_t* host,
                                uint64_t off_lo, uint64_t off_hi);

/* 单 chunk 驱逐（off 为 page_index key / chunk 基址，4K 对齐）：
 *   · 先对该 chunk 覆盖范围做 PTE D 扫描标脏（ummu_mark_dirty_from_ptes）；
 *   · host.lock 内校验：不存在 → 成功空操作；kWriteback / pin_count!=0 /
 *     BORROWED / 非 RESIDENT → 拒绝并返回错误，树/帧/flags 不变；
 *   · 脏页：按回写协议清 kDirty/置 kWriteback/pin++ → 锁外 sync → 成功回锁
 *     清 kWriteback/pin-- 后继续；失败恢复 kDirty/清 kWriteback/pin-- 并返回
 *     错误，绝不先丢帧（R-09）；
 *   · 干净页（或脏页写回成功后）：复核仍可回收且无新脏/新 pin，host.lock 内
 *     erase(off) 摘树，锁外 FreePagesAllocator::free(pa, bytes, exact=true)
 *     释放帧并 delete chunk；若写回期间又被置脏/被 pin 则保留不丢。 */
KURD_t vfs_host_evict_chunk(content_host_t* host, uint64_t off);

/* ── 0.2.2.5 S3：bdev shared 映射 msync / mprotect 标脏 helper ──
 *
 * vfs_host_msync_range(host, off_lo, off_hi, invalidate)：
 *   · 调用方持目标 inode 的 i_rwsem 写独占（或单线程边界）且不持 host.lock；
 *   · 先 ummu_mark_dirty_from_ptes（PTE D 扫描）再 vfs_host_writeback_range
 *     同步回写；失败返回负 errno（-EIO）；
 *   · invalidate=true（MS_INVALIDATE）：回写成功后先 ummu_host_unmap_range
 *     清该 host 区间的 PTE/TLB，再对剩余干净 resident chunk 逐个
 *     vfs_host_evict_chunk 丢弃；写回失败/evict 失败返回错误、绝不先丢帧。
 * 返回 0 成功或负 errno。 */
int vfs_host_msync_range(content_host_t* host, uint64_t off_lo,
                         uint64_t off_hi, bool invalidate);

/* vfs_host_note_writable_range(host, off_lo, off_hi)：
 *   mprotect 把 bdev shared 映射段由只读转可写时（D0-1 首次可写映射路径），
 *   在 protect_low_half_range 成功后对范围内 resident chunk 调
 *   host->ops->note_writable_map 置 kDirty；不分配、不整窗保守标脏。
 *   调用方不持 host.lock/vm.lock/AS 锁；内部 scan pin 后逐块回调再 put。 */
void vfs_host_note_writable_range(content_host_t* host, uint64_t off_lo,
                                  uint64_t off_hi);
