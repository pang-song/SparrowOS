/* ────────────────────────────────────────────────────────────────────────
 * vfs/writeback.cpp — 通用 content host 页缓存回写 / 驱逐驱动（0.2.2.5 S1）
 *
 * 被测后端（未来的 bdev host）只需在 content_host_ops 末尾提供 sync（及可选
 * evict）；通用状态机（dirty 快照 / kOnDma+dma_gen+pin / 失败恢复 / evict 摘树
 * 与释放帧）收敛在本文件，不把 bdev 逻辑揉进 inode_host 或 tmpfs。
 *
 * 锁纪律（Docs/LockDiscipline.md §3.2 VFS/UMMU 行）：
 *   · 禁止 host.lock → ops->sync / FPA / AddressSpace / 睡眠；
 *   · host.lock 内只查树、改 chunk flags/pin、摘树；释放帧与 sync 都在锁外；
 *   · 回写驱动先调 ummu_mark_dirty_from_ptes（其内部 host.lock 快照 →
 *     锁外 AS scan/TLB 失效 → 回 host.lock 标脏，自身即两段式）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/writeback.h"

#include <new>

#include "abi/usercall_abi.h"           /* EINVAL / EIO */
#include "ummu/ummu.h"
#include "ummu/chunk_account.h"                  /* ummu_mark_dirty_from_ptes / fetch err */
#include "ummu/content_tree.h"
#include "memory/FreePagesAllocator.h"  /* 锁外释放帧 */
#include "util/lock.h"                  /* spinlock_interrupt_about_guard */

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;
constexpr uint32_t kWritebackBatch = 16;

uint64_t wb_align_up_sat(uint64_t v)
{
    if (v > UINT64_MAX - kPageMask) return UINT64_MAX;
    return (v + kPageMask) & ~kPageMask;
}

uint64_t wb_add_sat(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

struct wb_snap {
    uint64_t off = 0;
    chunk* c = nullptr;
    uint32_t gen = 0;   /* chunk_dma_begin 分配的 DMA generation */
};

struct wb_batch {
    wb_snap  items[kWritebackBatch];
    uint32_t count;
};

/* 锁内把候选 chunk 从 dirty 快照到 writeback 协议；返回本批数量并推进 cursor。
 * 不直接对外返回错误；容量由 wb_batch::items 固定为 kWritebackBatch。 */
uint32_t wb_collect_locked(content_host_t* host, uint64_t t_hi,
                           uint64_t* cursor, wb_batch* batch)
{
    uint32_t n = 0;
    if (*cursor >= t_hi) return 0;
    content_tree* tree = content_host_tree(host);
    const uint64_t scan_from = *cursor;
    const uint64_t len = t_hi - scan_from;

    tree->pages.for_each_range(scan_from, len, [&](uint64_t off, chunk& c) {
        if (n >= kWritebackBatch) return false;
        if (off >= t_hi) return false;
        const uint64_t cbytes = (c.order() > 18)
                                    ? kPageSize
                                    : (kPageSize << c.order());
        const uint64_t c_hi = wb_add_sat(off, cbytes);
        if (c_hi <= *cursor) return true;
        if (off >= t_hi) return false;

        /* 推进游标到本 chunk 之后（跳过不可回写条目也前进，避免死循环）。 */
        uint64_t next = c_hi < t_hi ? c_hi : t_hi;
        if (next > *cursor) *cursor = next;

        if (c.order() > 18) return true;
        if (c.state() != ummu::chunk_state::resident ||
            c.real_address == 0) {
            return true;
        }
        if (!c.has_flag(ummu::chunk_flags::kDirty) ||
            c.has_flag(ummu::chunk_flags::kOnDma)) {
            return true;
        }

        /* 锁内快照：置 on_dma(+gen+pin)、清 dirty；I/O 在锁外。 */
        uint32_t gen = 0;
        if (!chunk_dma_begin(&c, ummu::chunk_state::resident, &gen)) {
            return true;
        }
        ummu::chunk_account::set_dirty(&c, false);
        batch->items[n].off = off;
        batch->items[n].c = &c;
        batch->items[n].gen = gen;
        ++n;
        return true;
    });
    batch->count = n;
    return n;
}

void wb_finish_one(content_host_t* host, chunk* c, bool ok, uint32_t gen)
{
    spinlock_interrupt_about_guard g(host->lock);
    if (c == nullptr) return;
    if (!ok) {
        /* 失败恢复 dirty（与 I/O 期间可能的新脏位合并），保证下次重试。 */
        ummu::chunk_account::set_dirty(c, true);
    }
    /* 成功不清 kDirty：I/O 期间的新写可能已重新置脏。
     * chunk_dma_end 校验 generation 后清 on_dma 并归还内部 DMA pin。 */
    (void)chunk_dma_end(c, gen);
}

int wb_free_chunk_frame_and_record(content_host_t* host, uint64_t off,
                                   chunk* c)
{
    if (c == nullptr) return 0;
    ummu_chunk_release_info info{};
    const int rc = ummu_chunk_release(host, c, nullptr, &info);
    if (rc != 0 || info.status != ummu_chunk_release_status::released) {
        /* fail-closed：记录未删时按原 key 放回树里，不吞错误。 */
        spinlock_interrupt_about_guard g(host->lock);
        if (content_host_tree(host)->pages.find(off) != c)
            (void)content_host_tree(host)->pages.insert(off, c);
        return rc != 0 ? rc : -EAGAIN;
    }
    return 0;
}

} // namespace

int vfs_host_writeback_range(content_host_t* host,
                                uint64_t off_lo, uint64_t off_hi)
{
    if (host == nullptr) {
        return -EINVAL;
    }
    if (off_lo >= off_hi) {
        return 0;
    }
    if (host->ops == nullptr || host->ops->sync == nullptr) {
        /* 旧 ops / 无回写能力宿主：零行为变化。 */
        return 0;
    }

    const uint64_t t_lo = off_lo & ~kPageMask;
    const uint64_t t_hi = (off_hi == UINT64_MAX)
                              ? UINT64_MAX
                              : wb_align_up_sat(off_hi);
    if (t_lo >= t_hi) return 0;

    int first_err = 0;
    bool failed = false;

    /* 1) 路径 B：先扫 PTE dirty 位补标脏（两段式内部自持/释放 host.lock）。 */
    const int dk = ummu_mark_dirty_from_ptes(host, t_lo, t_hi);
    if (dk < 0) {
        first_err = dk;
        failed = true;
    }

    /* 2) 分批回写直到区间扫完。 */
    uint64_t cursor = t_lo;
    for (;;) {
        if (cursor >= t_hi) break;
        wb_batch batch{};
        uint32_t n = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            n = wb_collect_locked(host, t_hi, &cursor, &batch);
        }
        if (n == 0) break;   /* 区间剩余条目全部跳过/无候选 */

        for (uint32_t i = 0; i < n; ++i) {
            chunk* c = batch.items[i].c;
            const int sk = host->ops->sync(host, batch.items[i].off, c);
            const bool ok = sk >= 0;
            wb_finish_one(host, c, ok, batch.items[i].gen);
            if (!ok && !failed) {
                first_err = sk;
                failed = true;
            }
        }
    }

    return failed ? first_err : 0;
}

int vfs_host_evict_chunk(content_host_t* host, uint64_t off)
{
    if (host == nullptr || (off & kPageMask) != 0) {
        return -EINVAL;
    }

    /* 先确定 chunk 覆盖范围（读锁内短拷贝 order；不存在直接成功空操作）。 */
    uint64_t cbytes = kPageSize;
    chunk* probe = nullptr;
    {
        spinlock_interrupt_about_guard g(host->lock);
        uint64_t found_off = 0;
        chunk* c = content_host_tree(host)->pages.find_with_key(off, &found_off);
        if (c == nullptr || found_off != off) {
            return 0;
        }
        if (c->order() > 18) {
            return -EINVAL;
        }
        cbytes = kPageSize << c->order();
        probe = c;
    }
    (void)probe;

    /* 路径 B：驱逐前先扫该 chunk 覆盖页的 PTE D 位补脏。 */
    const int dk = ummu_mark_dirty_from_ptes(host, off, wb_add_sat(off, cbytes));
    if (dk < 0) return dk;

    /* 可能经历一次 sync；用循环处理“写回成功后复核”与竞态防护。 */
    for (;;) {
        if (host->ops == nullptr) {
            return -EOPNOTSUPP;
        }

        chunk* target = nullptr;
        bool need_sync = false;
        uint32_t dma_gen = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            chunk* c = content_host_tree(host)->pages.find_with_key(off, nullptr);
            if (c == nullptr) return 0;

            if (c->state() == ummu::chunk_state::borrowed) {
                return -EFAULT;
            }
            if (c->state() != ummu::chunk_state::resident ||
                c->real_address == 0) {
                return -EFAULT;
            }
            if (c->has_flag(ummu::chunk_flags::kOnDma) ||
                c->pin_count != 0) {
                /* busy：拒绝且不改任何状态。 */
                return -EFAULT;
            }

            if (c->has_flag(ummu::chunk_flags::kDirty)) {
                if (host->ops->sync == nullptr) {
                    return -EOPNOTSUPP;
                }
                if (!chunk_dma_begin(c, ummu::chunk_state::resident,
                                           &dma_gen)) {
                    return -EFAULT;
                }
                ummu::chunk_account::set_dirty(c, false);
                target = c;
                need_sync = true;
            } else {
                target = c;
            }
        }

        if (need_sync) {
            const int sk = host->ops->sync(host, off, target);
            const bool ok = sk >= 0;
            wb_finish_one(host, target, ok, dma_gen);
            if (!ok) return sk;   /* 失败不丢帧、dirty 已恢复 */
            /* 写回成功：回环重新校验（期间可能有新写置脏 / 新 pin / 摘除）。 */
            continue;
        }

        /* 干净页（或刚写回成功）：复核条件后摘树，锁外释放帧。 */
        chunk* removed = nullptr;
        {
            spinlock_interrupt_about_guard g(host->lock);
            uint64_t found_off = 0;
            chunk* c = content_host_tree(host)->pages.find_with_key(off,
                                                                   &found_off);
            if (c == nullptr || found_off != off) {
                return 0;
            }
            if (c->state() != ummu::chunk_state::resident ||
                c->real_address == 0) {
                return -EFAULT;
            }
            if (c->has_flag(ummu::chunk_flags::kOnDma) ||
                c->pin_count != 0 ||
                c->has_flag(ummu::chunk_flags::kDirty)) {
                /* 期间又变脏/被 pin/在途回写：保留，不丢帧。 */
                return 0;
            }
            removed = content_host_tree(host)->pages.erase(off);
        }
        const int frc = wb_free_chunk_frame_and_record(host, off, removed);
        return frc;
    }
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.2.5 S3：bdev shared 映射 msync / mprotect 标脏 helper
 * ════════════════════════════════════════════════════════════════════════ */

int vfs_host_msync_range(content_host_t* host, uint64_t off_lo,
                         uint64_t off_hi, bool invalidate)
{
    if (host == nullptr) return -EINVAL;
    if (off_lo >= off_hi) return 0;

    /* 路径 B：PTE D 扫描补脏（失败仍继续尝试回写已标脏页，但记录首错）。 */
    bool failed = false;
    const int dk = ummu_mark_dirty_from_ptes(host, off_lo, off_hi);
    if (dk < 0) failed = true;
    const int wk = vfs_host_writeback_range(host, off_lo, off_hi);
    if (wk < 0) failed = true;
    if (failed) return -EIO;

    if (!invalidate) return 0;

    /* MS_INVALIDATE：同步成功后先撤该 host 区间的 PTE/TLB（避免丢帧后用户
     * 仍持有指向已释放物理帧的 PTE），再对剩余 resident chunk 逐个 evict。
     * evict 自身对脏页先 sync 成功再丢（失败不丢帧），这里任何失败返回 -EIO。 */
    const int uk = ummu_host_unmap_range(host, off_lo, off_hi);
    if (uk < 0) return -EIO;

    constexpr uint32_t kEvictBatch = 16;
    uint64_t cursor = off_lo;
    for (;;) {
        ummu_resident_snap batch[kEvictBatch];
        const int n = ummu_host_scan_resident(host, off_lo, off_hi,
                                              &cursor, batch, kEvictBatch);
        if (n < 0) return -EIO;
        if (n == 0) break;
        for (int i = 0; i < n; ++i) {
            ummu_chunk_put(host, batch[i].c, 0);
            const int ek = vfs_host_evict_chunk(host, batch[i].off);
            if (ek < 0) return -EIO;
        }
        if (cursor >= off_hi) break;
    }
    return 0;
}

void vfs_host_note_writable_range(content_host_t* host, uint64_t off_lo,
                                  uint64_t off_hi)
{
    if (host == nullptr || host->ops == nullptr ||
        host->ops->note_writable_map == nullptr) {
        return;
    }
    if (off_lo >= off_hi) return;
    const uint64_t lo = off_lo & ~kPageMask;
    const uint64_t hi = (off_hi == UINT64_MAX) ? UINT64_MAX
                                               : wb_align_up_sat(off_hi);
    if (lo >= hi) return;

    constexpr uint32_t kBatch = 16;
    uint64_t cursor = lo;
    for (;;) {
        ummu_resident_snap batch[kBatch];
        const int n = ummu_host_scan_resident(host, lo, hi, &cursor,
                                              batch, kBatch);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            const uint64_t pages =
                (batch[i].c->order() > 18)
                    ? 1ULL
                    : (1ULL << batch[i].c->order());
            host->ops->note_writable_map(host, batch[i].off, batch[i].c,
                                         pages);
            /* scan 返回的 pin 由调用方消费一次（不新增 PTE）。 */
            ummu_chunk_put(host, batch[i].c, 0);
        }
        if (cursor >= hi) break;
    }
}
