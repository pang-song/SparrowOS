/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_host.cpp — inode_t 作为 content_host 的 ops 实现（H-2 / D8 / D10 / §5.4）
 *
 * 职责（全部在 VFS 侧，不反向依赖 tmpfs）：
 *   · range_ok：读 i_lock 下 i_size 快照，忽略 host.window_size（D10）；
 *   · chunk_load_or_found：Inode 页缓存 get-or-fill + pin；
 *       RESIDENT 命中 → pin++；非驻留 → PAGE_NOT_BACKED（TODO H-6）；
 *       miss → H-3 优先调后端可选回调 i_op->page_miss_alloc（tmpfs 与
 *       write/fallocate 共用公共 chunk helper，含 max_pages 逻辑容量计费）；
 *       槽为空（其他后端）走通用回退：锁外分配 1 页（order=0，exact）并
 *       清零，锁外调 i_op->readpage_paddr(ino, off, pa)；再在
 *       `i_lock > host.lock` 内复核 i_size 并二次检查插入 chunk；
 *   · release：统一计数（i_count 与 host.refcount 同一计数）归零时只通知 VFS
 *       做销毁检查 vfs_inode_try_destroy(ino)，绝不直接 delete inode。
 *
 * 锁纪律（LockDiscipline §3.2 / §五）：
 *   · host.lock 只做 tree.pages 查/插与 pin_count；分配/清零/readpage_paddr 都在
 *     锁外；H-3 起插入前复核 i_size 与插入在同一 `i_lock > host.lock`
 *     临界区（既有 VFS 锁序），不再先释放 i_lock 再单独拿 host.lock；
 *   · release 由 ummu 在 host.lock 释放之后调用，这里不再持有 host.lock。
 *
 * 错误码：统一 0 / 负 errno。page_miss_alloc 的 -ENOSPC/-ENOMEM 归并
 * -ENOMEM，-ERANGE/-EINVAL 归并 -EINVAL，非驻留归并 -EFAULT，readpage_paddr
 * 失败归并 -EIO（原始错误由后端在其源点记录）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete（chunk 记录） */
#include <stdint.h>
#include <cerrno>

#include "vfs/inode.h"
#include "ummu/chunk.h"                 /* chunk / ummu::chunk_state */
#include "ummu/ummu.h"
#include "ummu/chunk_account.h"                  /* ummu_fetch_page_success/error */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "abi/usercall_abi.h"           /* ENOSPC / ENOMEM / ERANGE */
#include "util/lock.h"                  /* spinlock_interrupt_about_guard */

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;

inline inode_t* host_as_inode(content_host_t* h)
{
    /* inode_t.host 是首成员（偏移 0；inode.h static_assert 兜底）。 */
    return reinterpret_cast<inode_t*>(h);
}

/* i_size 快照（i_lock）。调用方不得持 host.lock 进入本函数。 */
inline uint64_t inode_size_snapshot(inode_t* ino)
{
    uint64_t size;
    spinlock_interrupt_about_guard g(ino->i_lock);
    size = ino->i_size;
    return size;
}

void free_frame(phyaddr_t pa)
{
    if (pa == 0) return;
    (void)FreePagesAllocator::free(pa, kPageSize, /*exact=*/true);
}

} // namespace

/* ── D10：inode host 窗口唯一权威是 inode.i_size，忽略 host.window_size ── */
bool inode_host_range_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr) return false;
    inode_t* ino = host_as_inode(h);
    const uint64_t size = inode_size_snapshot(ino);
    return off <= size && len <= size - off;
}

/* ── D1 / R-01：页粒度窗口校验（ummu_bind 的 range_ok 失败后回退）──
 * 只校验页对齐与 off+len 无溢出，**不按 i_size 截断**（D7：允许映射最后
 * 部分页/超过文件最后页；越 EOF 页由 chunk_load_or_found 在缺页时拒绝）。 */
bool inode_host_range_page_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr) return false;
    if ((off & kPageMask) != 0) return false;
    if (len > UINT64_MAX - off) return false;
    return true;
}

/* ── 通用 inode host 页缓存慢路径（0.2.2.5 S2 从原函数原样抽出）──
 * 调用方已完成 h/ino 非空与 klass 校验；off 由本函数做对齐检查。
 * 行为与原 inode_host_chunk_load_or_found 完全一致（含错误 reason 映射、
 * page_miss_alloc 优先、readpage_paddr、kUptodate 置位），bdev host
 * 以 CONTENT_BLOCK 复用同一 helper。 */
chunk* vfs_inode_host_page_load_or_found(content_host_t* h, inode_t* ino,
                                         uint64_t off,
                                         vfs_page_load_result* out)
{
    if (out == nullptr) return nullptr;
    out->hit = false;
    if (h == nullptr || ino == nullptr) {
        out->rc = -EINVAL;
        return nullptr;
    }
    if ((off & kPageMask) != 0) {
        out->rc = -EINVAL;
        return nullptr;
    }

    for (;;) {
        /* 1) i_size 快照（忽略 window_size）。off 必须落在 [0, i_size) 内。 */
        if (off >= inode_size_snapshot(ino)) {
            out->rc = -EINVAL;
            return nullptr;
        }

        /* 2) host.lock 内查树快路径 + R2 状态分派：
         *    RESIDENT 非 busy → pin 返回；SWAPPED/FAULTING/on_dma → 锁外
         *    ummu_host_wait_page_ready 换入/等待后重查；BORROWED → -EFAULT。 */
        chunk* hit_chunk = nullptr;
        bool need_resolve = false;
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* hit = ino->tree.pages.find(off);
            if (hit != nullptr) {
                if (hit->state() == ummu::chunk_state::resident &&
                    hit->real_address != 0 &&
                    !hit->has_flag(ummu::chunk_flags::kOnDma)) {
                    ++hit->pin_count;       /* 交出引用：调用方负责 put */
                    chunk_mark_accessed(hit);
                    hit_chunk = hit;
                } else if (hit->state() == ummu::chunk_state::borrowed) {
                    out->rc = -EFAULT;
                    return nullptr;
                } else {
                    need_resolve = true;
                }
            }
        }
        if (hit_chunk != nullptr) {
            out->hit = true;
            out->rc = 0;
            return hit_chunk;
        }
        if (need_resolve) {
            const int wr = ummu_host_wait_page_ready(h, off);
            if (wr < 0) {
                out->rc = wr;
                return nullptr;
            }
            continue;   /* 换入/等待完成后重查（SWAPPED/on_dma/FAULTING） */
        }

        /* 3) H-3：优先走后端可选回调（tmpfs 与 write/fallocate 共用公共 helper，
         * 负责 max_pages 逻辑容量检查/预占、帧分配清零、插树、失败回滚与 i_size
         * 复核）；槽为空时回退到通用 readpage_paddr 路径，不阻塞其他后端创建。 */
        if (ino->i_op != nullptr && ino->i_op->page_miss_alloc != nullptr) {
            int err = 0;
            chunk* c = ino->i_op->page_miss_alloc(ino, off, &err);
            if (c != nullptr) {
                out->rc = 0;
                return c;
            }
            int rc = -EFAULT;
            if (err == -static_cast<int>(ENOSPC) ||
                err == -static_cast<int>(ENOMEM)) {
                rc = -ENOMEM;
            } else if (err == -static_cast<int>(ERANGE) ||
                       err == -static_cast<int>(EINVAL)) {
                rc = -EINVAL;
            }
            out->rc = rc;
            return nullptr;
        }

        /* 4) 通用回退（后端没有 page_miss_alloc 槽）：锁外分配一页、清零，
         * 再锁外调唯一的 readpage_paddr 填充。按现有 tmpfs 文件页约定用
         * user_file（order=0 exact）。 */
        const bool has_readpage_paddr =
            (ino->i_op != nullptr && ino->i_op->readpage_paddr != nullptr);
        if (!has_readpage_paddr) {
            out->rc = -EOPNOTSUPP;
            return nullptr;
        }

        phyaddr_t pa = 0;
        int alloc_rc = FreePagesAllocator::alloc(
            kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_file, &pa);
        if (alloc_rc < 0 || pa == 0) {
            out->rc = -ENOMEM;
            return nullptr;
        }
        void* kva = reinterpret_cast<void*>(
            static_cast<uintptr_t>(PHYACC_VA(pa)));
        /* 新分配的帧是字节区：整页清零，readpage_paddr 只允许填 [0, min(4K, size-off))。 */
        __builtin_memset(kva, 0, kPageSize);

        const int rc = ino->i_op->readpage_paddr(ino, off, pa);
        if (rc < 0) {
            /* 后端 readpage_paddr 失败的原始负 errno 归并 -EIO（见 ops 回调契约）。 */
            free_frame(pa);
            out->rc = -EIO;
            return nullptr;
        }

        /* 5) chunk 记录在锁外先分配（失败即还帧）。 */
        chunk* nc = new chunk{};
        if (nc == nullptr) {
            free_frame(pa);
            out->rc = -ENOMEM;
            return nullptr;
        }
        nc->real_address  = static_cast<uint64_t>(pa);
        nc->set_order(0);
        nc->set_state(ummu::chunk_state::resident);
        /* 成功插入后页内容已就绪；未能插入的 nc 随之 delete，不影响树。 */
        nc->add_flag(ummu::chunk_flags::kUptodate);
        nc->add_flag(ummu::chunk_flags::kAccessed);

        /* 6) H-3：复核 i_size 与二次检查插入放在同一 `i_lock > host.lock` 临界区
         * （既有 VFS 锁序），与 tmpfs_truncate「先改 i_size 再回收」收敛：若期间
         * 被 truncate 缩到 off 之外，直接丢帧失败，不留下越过 i_size 的 chunk。 */
        enum class ins_t { inserted, present, nonresident, bad_size, failed };
        ins_t what = ins_t::failed;
        chunk* winner = nullptr;
        {
            spinlock_interrupt_about_guard ig(ino->i_lock);
            if (off >= ino->i_size) {
                what = ins_t::bad_size;
            } else {
                spinlock_interrupt_about_guard g(h->lock);
                chunk* again = ino->tree.pages.find(off);
                if (again != nullptr) {
                    if (again->state() == ummu::chunk_state::resident &&
                        again->real_address != 0 &&
                        !again->has_flag(ummu::chunk_flags::kOnDma)) {
                        ++again->pin_count;     /* 竞争赢家：pin 它，回收本地帧 */
                        chunk_mark_accessed(again);
                        winner = again;
                        what = ins_t::present;
                    } else {
                        what = ins_t::nonresident;
                    }
                } else if (ino->tree.pages.insert(off, nc)) {
                    ummu::chunk_account::note_inserted(h->klass, nc);
                    nc->pin_count = 1;
                    winner = nc;
                    what = ins_t::inserted;
                    /* 注：无 page_miss_alloc 槽的后端不做逻辑容量记账；tmpfs 已走
                     * 上面的公共 helper 在 sb->s_lock 下计费。 */
                }
            }
        }

        if (what == ins_t::inserted) {
            out->rc = 0;
            return winner;
        }
        /* 未入树：记录与帧成对回收（present 时返回已 pin 的胜者）。 */
        delete nc;
        free_frame(pa);
        if (what == ins_t::present) {
            out->hit = true;
            out->rc = 0;
            return winner;
        }
        if (what == ins_t::nonresident) {
            continue;   /* 期间出现非驻留记录：回顶调 wait/swap-in 重查 */
        }
        if (what == ins_t::bad_size) {
            out->rc = -EINVAL;
        } else {
            out->rc = -ENOMEM;
        }
        return nullptr;
    }
}

/* ── Inode 页缓存 chunk_load_or_found（§5.4 / §5.6.1）──
 *
 * 返回 0 成功（*out 为已 pin 的 RESIDENT chunk）；失败返回负 errno
 * （-EINVAL / -EFAULT / -ENOMEM / -EOPNOTSUPP / -EIO）且不产生 pin。 */
int inode_host_chunk_load_or_found(content_host_t* h, uint64_t off,
                                   chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (h == nullptr || h->klass != CONTENT_INODE) return -EINVAL;
    inode_t* ino = host_as_inode(h);
    vfs_page_load_result res{};
    chunk* c = vfs_inode_host_page_load_or_found(h, ino, off, &res);
    if (c == nullptr) return res.rc;
    *out = c;
    return 0;
}

/* ── S1：只查现成 RESIDENT chunk 并 pin（MAP_SHARED 提前映射）──
 * 不分配新页、不读盘、不触发 page_miss_alloc / readpage_paddr。
 * i_size 与 host.lock 按既有锁序 `i_lock > host.lock` 复核；仅
 * `RESIDENT && real_address != 0` 返回并 pin，洞 / 非驻留 / BORROWED 返回
 * nullptr + PAGE_NOT_BACKED；越 i_size 返回 BAD_OFFSET。失败不产生 pin。 */
int inode_host_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                    chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (h == nullptr || h->klass != CONTENT_INODE) return -EINVAL;
    if ((off & kPageMask) != 0) return -EINVAL;

    inode_t* ino = host_as_inode(h);
    spinlock_interrupt_about_guard ig(ino->i_lock);
    if (off >= ino->i_size) return -EINVAL;
    spinlock_interrupt_about_guard g(h->lock);
    chunk* hit = ino->tree.pages.find(off);
    if (hit != nullptr && hit->state() == ummu::chunk_state::resident &&
        hit->real_address != 0 &&
        !hit->has_flag(ummu::chunk_flags::kOnDma)) {
        ++hit->pin_count;
        *out = hit;
        return 0;
    }
    return -EFAULT;
}

/* ── S1：MAP_SHARED 提前映射（扫描 inode 现成 RESIDENT chunk → 装 PTE）──
 *
 * best-effort：不分配、不读盘；单页/块映射失败只跳过该块，由后续 #PF 兜底。
 * 锁纪律：ummu_host_scan_resident 锁内只快照+pin、锁外调 ummu_chunk_map
 * （AS 叶锁）；不持任何 host.lock / i_lock 调 AddressSpace。映射前在
 * i_lock 下复核当前 i_size（页偏移 < i_size 才映射），避免 truncate 缩边后
 * 把越界页提前装进 PTE；所有跳过/未映射的 pin 都经 ummu_chunk_put(...,0) 归还。 */
int vfs_inode_premap_resident(const vfs_inode_premap_req& req, pgaccess prot)
{
    AddressSpace* const as = req.as;
    ummu_interval_t* const iv = req.iv;
    content_host_t* const host = req.host;
    const uint64_t host_off = req.host_off;
    const uint64_t bytes = req.bytes;
    const uint64_t vend = req.vend;
    /* S5：MAP_SHARED 提前映射同路径适用于 CONTENT_BLOCK（bdev 页缓存与
     * inode 页缓存共用 inode_t/host，只是 ops/klass 不同）。 */
    if (as == nullptr || iv == nullptr || host == nullptr ||
        (host->klass != CONTENT_INODE && host->klass != CONTENT_BLOCK) ||
        bytes == 0 ||
        (host_off & kPageMask) != 0 || (bytes & kPageMask) != 0 ||
        (vend & kPageMask) != 0) {
        return -EINVAL;
    }

    /* 只处理本次 bind 建立的 binding（vbase/bytes/host_off 精确匹配）。 */
    binding_t* binding = nullptr;
    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        if (it->host == host && it->host_off == host_off &&
            it->bytes == bytes) {
            binding = &*it;
            break;
        }
    }
    if (binding == nullptr) {
        return -EINVAL;
    }

    const uint64_t b_va_lo = binding->vbase;
    uint64_t b_va_hi = binding->vbase + binding->bytes;
    if (vend < b_va_hi) b_va_hi = vend;
    if (b_va_hi <= b_va_lo) {
        return 0;
    }
    uint64_t eff_bytes = b_va_hi - b_va_lo;
    if (eff_bytes > bytes) eff_bytes = bytes;

    inode_t* ino = host_as_inode(host);
    uint64_t size_snap = 0;
    {
        spinlock_interrupt_about_guard ig(ino->i_lock);
        size_snap = ino->i_size;
    }
    const uint64_t size_pages_end =
        (size_snap > UINT64_MAX - kPageMask)
            ? UINT64_MAX
            : ((size_snap + kPageMask) & ~kPageMask);

    const uint64_t host_map_lo = host_off;
    const uint64_t host_map_hi = host_off + eff_bytes;
    uint64_t scan_hi = host_map_hi < size_pages_end ? host_map_hi : size_pages_end;
    if (scan_hi <= host_map_lo) {
        return 0;
    }

    constexpr uint32_t kBatch = 32;
    ummu_resident_snap snaps[kBatch];
    uint64_t cursor = host_map_lo;

    for (;;) {
        const int n = ummu_host_scan_resident(
            host, host_map_lo, scan_hi, &cursor, snaps, kBatch);
        if (n < 0) return n;
        if (n == 0) break;

        for (uint32_t i = 0; i < static_cast<uint32_t>(n); ++i) {
            chunk* c = snaps[i].c;   /* 已 pin，本路径必须消费一次 */
            if (c->state() != ummu::chunk_state::resident || c->real_address == 0 ||
                c->order() > 18) {
                ummu_chunk_put(host, c, 0);
                continue;
            }
            const uint64_t cbytes = 4096ull << c->order();
            const uint64_t c_lo = snaps[i].off;
            const uint64_t c_hi =
                (c_lo > UINT64_MAX - cbytes) ? UINT64_MAX : c_lo + cbytes;

            uint64_t lo = c_lo > host_map_lo ? c_lo : host_map_lo;
            uint64_t hi = c_hi < host_map_hi ? c_hi : host_map_hi;

            /* 映射前复核当前 i_size（truncate 边缘；不持 i_lock 调 AS）。 */
            uint64_t cur_size = 0;
            {
                spinlock_interrupt_about_guard ig(ino->i_lock);
                cur_size = ino->i_size;
            }
            const uint64_t cur_pages_end =
                (cur_size > UINT64_MAX - kPageMask)
                    ? UINT64_MAX
                    : ((cur_size + kPageMask) & ~kPageMask);
            if (hi > cur_pages_end) hi = cur_pages_end;
            if (hi <= lo || (lo & kPageMask) != 0 || (hi & kPageMask) != 0) {
                ummu_chunk_put(host, c, 0);
                continue;
            }

            const uint64_t va = b_va_lo + (lo - host_map_lo);
            if (va < b_va_lo || va + (hi - lo) > b_va_hi) {
                ummu_chunk_put(host, c, 0);
                continue;
            }
            const uint64_t cphys = c->real_address & ~(cbytes - 1);
            const uint64_t phys = cphys + (lo - c_lo);

            ummu_chunk_map_req req{};
            req.as        = as;
            req.host      = host;
            req.c         = c;
            req.vbase     = va;
            req.phys_base = phys;
            req.npages    = (hi - lo) >> 12;
            req.prot      = prot;
            req.host_off  = lo;

            /* ummu_chunk_map 进入映射阶段后无论成败都恰好消费一次 pin；
             * 单块失败不使整个 mmap 失败，由后续 #PF 兜底。 */
            ummu_chunk_map_result mr{};
            (void)ummu_chunk_map(&req, &mr);
        }

        if (cursor >= scan_hi) break;
    }

    return 0;
}

/* ── release：统一计数销毁协调（D8 / 9C-IV）。不能在 host.lock 内调用
 * （ummu 已在锁外）。不得 delete inode；只通知 VFS 重查统一计数 i_count /
 * i_nlink / private_files / dying。i_count 同时是 host.refcount，只有最后
 * 归零者走到这里或 vfs_inode_put，I_FREEING gate 保证唯一销毁。 */
void inode_host_release(content_host_t* h)
{
    if (h == nullptr) return;
    inode_t* ino = host_as_inode(h);
    vfs_inode_try_destroy(ino);
}

/* 0.2.3 阶段5：inode 宿主树级回收入口（tmpfs swapout / RavenFS writeback_drop
 * 由 tree.reclaim_policy 决定；公共 CLOCK/unmap-first/swapout 在 ummu helper）。 */
int inode_host_mem_wiring(content_host_t* h, uint32_t budget_pages,
                          content_mem_wiring_result* out)
{
    if (h == nullptr || h->klass != CONTENT_INODE) return -EINVAL;
    return ummu_host_mem_wiring_common(h, budget_pages, out);
}

/* 源 inode 回收前解除 BORROWED alias（阶段6）：沿用 S4 借闸（i_borrow_hold）
 * 覆盖「撤借 → 源页 latch」整窗（只短持 i_lock 增减计数，不跨 I/O）：
 *   · 关闸后调用 vfs_private_invalidate_borrowed_range 撤全部 alias PTE/TLB
 *     （R1 快照保活 + 同步 ACK）并退休/归还 borrow_count；
 *   · 仍在闸门内复核源 chunk 活态、pin==0、borrow_count==0、!busy，取得
 *     chunk_dma_begin(resident) latch 后才释放闸门并返回 gen；调用方沿用该
 *     latch 做 unmap-first + latched swapout（新 alias 建立同时复核源 !on_dma）；
 *   · 若 orphan alias pin 未清导致 borrow_count>0 / chunk 已不适用：返回
 *     -EBUSY 且不遗留 latch（本轮安全跳过，源页保持 RESIDENT）。
 * 调用方不持 host.lock，线程态 IF=1。 */
int inode_host_reclaim_unborrow(content_host_t* h, uint64_t off_lo,
                                uint64_t off_hi, uint32_t* out_dma_gen)
{
    if (out_dma_gen == nullptr) return -EINVAL;
    *out_dma_gen = 0;
    if (h == nullptr || h->klass != CONTENT_INODE) return -EINVAL;
    if (off_lo >= off_hi) return 0;
    inode_t* ino = host_as_inode(h);

    {
        spinlock_interrupt_about_guard ig(ino->i_lock);
        __atomic_add_fetch(&ino->i_borrow_hold, 1u, __ATOMIC_ACQ_REL);
    }

    const int rc = vfs_private_invalidate_borrowed_range(ino, off_lo, off_hi);

    bool latched = false;
    uint32_t gen = 0;
    if (rc == 0) {
        spinlock_interrupt_about_guard sg(ino->host.lock);
        uint64_t found_off = 0;
        chunk* c = ino->tree.pages.find_with_key(off_lo, &found_off);
        if (c != nullptr && found_off == off_lo &&
            c->state() == ummu::chunk_state::resident &&
            c->real_address != 0 && !chunk_is_busy(*c) &&
            c->pin_count == 0 && c->borrow_count == 0 &&
            c->order() <= 18) {
            if (chunk_dma_begin(c, ummu::chunk_state::resident, &gen)) {
                latched = true;
            }
        }
    }

    {
        spinlock_interrupt_about_guard ig(ino->i_lock);
        uint32_t cur = __atomic_load_n(&ino->i_borrow_hold, __ATOMIC_ACQUIRE);
        while (cur > 0 &&
               !__atomic_compare_exchange_n(&ino->i_borrow_hold, &cur,
                                            cur - 1u, false,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
        }
    }

    if (rc < 0) return rc;
    if (!latched) return -EBUSY;
    *out_dma_gen = gen;
    return 0;
}

namespace {
const content_host_ops g_inode_host_ops = {
    .chunk_load_or_found = inode_host_chunk_load_or_found,
    .release             = inode_host_release,
    .range_ok            = inode_host_range_ok,
    .range_page_ok       = inode_host_range_page_ok,
    .chunk_lookup_resident = inode_host_chunk_lookup_resident,
    .mem_wiring          = inode_host_mem_wiring,
    .reclaim_unborrow    = inode_host_reclaim_unborrow,
};
} // namespace

const content_host_ops* vfs_inode_host_ops()
{
    return &g_inode_host_ops;
}
