/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_premap.cpp — private_file_t MAP_PRIVATE 只读提前罩
 *
 * 原样搬迁自 private_file.cpp（C1 纯移动，C2 行为等价重构降嵌套）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "private_file_internal.h"

using namespace private_file_detail;

namespace {

struct pf_premap_range {
    uint64_t scan_lo;
    uint64_t scan_hi;
    uint64_t source_off;
    uint64_t eff_bytes;
    uint64_t full_file;
};

struct pf_premap_slot {
    uint64_t pf_off;
    uint64_t vbase;
    uint64_t vend;
    pgaccess prot;
};

/* 单页资格：resident order=0 整页、落在扫描区间与 [0, eff_bytes/file_bytes) 内。 */
bool pf_premap_eligible(const chunk* sc, uint64_t c_off,
                        const pf_premap_range& rg)
{
    if (sc == nullptr || sc->state() != ummu::chunk_state::resident ||
        sc->real_address == 0 || sc->order() != 0) {
        return false;
    }
    const uint64_t c_lo = c_off;
    const uint64_t c_hi =
        (c_lo > UINT64_MAX - kPageSize) ? UINT64_MAX : c_lo + kPageSize;
    if (c_lo < rg.scan_lo || c_hi > rg.scan_hi) return false;
    const uint64_t pf_off = c_lo - rg.source_off;
    return pf_off <= rg.eff_bytes - kPageSize &&
           pf_off <= rg.full_file - kPageSize;
}

/* 单页映射：phys/边界校验、强制只读、ummu_chunk_map（pin 恰消费一次）。 */
void pf_premap_map_one(private_file_t* pf, AddressSpace* as, chunk* alias,
                       const pf_premap_slot& slot)
{
    const uint64_t phys = chunk_phys_base(*alias);
    const uint64_t va = slot.vbase + slot.pf_off;
    if (phys == 0 || va < slot.vbase || va > slot.vend ||
        slot.vend - va < kPageSize) {
        ummu_chunk_put(&pf->host, alias, 0);
        return;
    }
    pgaccess ro = slot.prot;
    ro.is_writeable = 0;   /* 借用别名永远只读映射 */
    ummu_chunk_map_req req{};
    req.as        = as;
    req.host      = &pf->host;
    req.c         = alias;
    req.vbase     = va;
    req.phys_base = phys;
    req.npages    = 1;
    req.prot      = ro;
    req.host_off  = slot.pf_off;
    ummu_chunk_map_result mr{};
    /* ummu_chunk_map 进入映射阶段后无论成败恰好消费一次 pin；单页
     * 失败只跳过该页（alias 记录保留给后续 #PF/失效回收），不使
     * 整个 mmap 失败。 */
    (void)ummu_chunk_map(&req, &mr);
}

} // namespace

/* ── S3a：MAP_PRIVATE 只读提前罩 ──
 * 扫描源 inode 在 pf 窗口内现成 RESIDENT order=0 且整页有效的 chunk，
 * 在 pf 树里建立 BORROWED alias 并映射只读 PTE。非驻留/partial/越 EOF 页
 * 跳过留给 #PF 懒路径；不分配/不读盘源页；单页失败 best-effort 跳过。
 * 锁纪律：扫描 helper 锁内只快照+pin；借用协议在 helper 内按
 * i_lock > source.host.lock > private.host.lock；ummu_chunk_map 在锁外调
 * AS；所有 pin 都必须消费一次。调用方不得持 vm.lock / host.lock。 */
int vfs_private_premap_resident(private_file_t* pf,
                                const vfs_premap_window& win, pgaccess prot)
{
    AddressSpace* const as = win.as;
    const uint64_t vbase = win.vbase;
    const uint64_t bytes = win.bytes;
    const uint64_t vend = win.vend;
    if (pf == nullptr || as == nullptr ||
        pf->host.klass != CONTENT_PRIVATE_FILE ||
        pf->source_inode == nullptr || bytes == 0 ||
        (vbase & kPageMask) != 0 || (bytes & kPageMask) != 0 ||
        (vend & kPageMask) != 0 || vbase > vend) {
        return -EINVAL;
    }

    uint64_t eff_bytes = bytes;
    if (eff_bytes > pf->host.window_size) eff_bytes = pf->host.window_size;
    if (eff_bytes > vend - vbase) eff_bytes = vend - vbase;
    if (eff_bytes < kPageSize) return 0;

    const uint64_t full_file = pf->file_bytes & ~kPageMask;
    uint64_t hi_off = full_file < eff_bytes ? full_file : eff_bytes;
    if (hi_off < kPageSize) return 0;

    inode_t* src = pf->source_inode;
    uint64_t src_size = 0;
    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        src_size = src->i_size;
    }
    const uint64_t src_avail =
        (src_size > pf->source_off) ? (src_size - pf->source_off) : 0;
    if (hi_off > (src_avail & ~kPageMask)) hi_off = src_avail & ~kPageMask;
    if (hi_off < kPageSize) return 0;

    const uint64_t scan_lo = pf->source_off;
    const uint64_t scan_hi = pf->source_off + hi_off;
    const pf_premap_range rg{scan_lo, scan_hi, pf->source_off, eff_bytes,
                             full_file};
    constexpr uint32_t kBatch = 32;
    ummu_resident_snap snaps[kBatch];
    uint64_t cursor = scan_lo;
    uint64_t last_cursor = 0;

    for (;;) {
        const int n = ummu_host_scan_resident(
            &src->host, scan_lo, scan_hi, &cursor, snaps, kBatch);
        if (n < 0) return n;
        if (n == 0) break;

        for (uint32_t i = 0; i < static_cast<uint32_t>(n); ++i) {
            chunk* sc = snaps[i].c;   /* 已 pin，本路径必须消费一次 */
            chunk* alias = nullptr;
            uint64_t pf_off = 0;
            const bool eligible = pf_premap_eligible(sc, snaps[i].off, rg);
            if (eligible) {
                pf_off = snaps[i].off - pf->source_off;
                bool fatal = false;
                alias = private_file_borrow_alias(pf, pf_off, &fatal);
                (void)fatal;   /* best-effort：失败/不可借用跳过本页 */
            }

            /* 消费源 chunk 的扫描 pin。 */
            if (sc != nullptr) ummu_chunk_put(&src->host, sc, 0);

            if (alias == nullptr) continue;
            const pf_premap_slot slot{pf_off, vbase, vend, prot};
            pf_premap_map_one(pf, as, alias, slot);
        }

        if (cursor >= scan_hi) break;
        if (cursor <= last_cursor) break;   /* 防御：游标不前进则终止 */
        last_cursor = cursor;
    }

    return 0;
}
