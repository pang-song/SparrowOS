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
 *       清零，锁外调 i_op->readpage(ino, off, PHYACC_VA(pa))；再在
 *       `i_lock > host.lock` 内复核 i_size 并二次检查插入 chunk；
 *   · release：host.refcount 归零时只通知 VFS 做双引用销毁检查
 *       vfs_inode_try_destroy(ino)，绝不直接 delete inode。
 *
 * 锁纪律（LockDiscipline §3.2 / §五）：
 *   · host.lock 只做 tree.pages 查/插与 pin_count；分配/清零/readpage 都在
 *     锁外；H-3 起插入前复核 i_size 与插入在同一 `i_lock > host.lock`
 *     临界区（既有 VFS 锁序），不再先释放 i_lock 再单独拿 host.lock；
 *   · release 由 ummu 在 host.lock 释放之后调用，这里不再持有 host.lock。
 *
 * 失败 KURD（D14 测试期）：复用现有 UMMU FETCH_PAGE 类 reason（见 ummu.h
 * ummu_fetch_page_*），不自造新 module/event/reason 拓扑；
 * TODO(0.2 收尾: KURD 统一编排清算) —— 届时把 readpage 负 errno 映射成正式
 * KURD 并保留原始 errno 进日志（本 TU 无 PRINT_OUT，先以注释记录语义）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete（chunk 记录） */
#include <stdint.h>

#include "vfs/inode.h"
#include "ummu/chunk.h"                 /* chunk / ummu::chunk_state */
#include "ummu/ummu.h"                  /* ummu_fetch_page_success/error */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "abi/usercall_abi.h"           /* ENOSPC_V / ENOMEM_V / ERANGE_V */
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
 * page_miss_alloc 优先、readpage_paddr 优先、kUptodate 置位），bdev host
 * 以 CONTENT_BLOCK 复用同一 helper。 */
chunk* vfs_inode_host_page_load_or_found(content_host_t* h, inode_t* ino,
                                         uint64_t off, KURD_t* out_kurd,
                                         bool* out_hit)
{
    if (out_hit != nullptr) *out_hit = false;
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || ino == nullptr) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return nullptr;
    }
    if ((off & kPageMask) != 0) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    /* 1) i_size 快照（忽略 window_size）。off 必须落在 [0, i_size) 内。 */
    if (off >= inode_size_snapshot(ino)) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    /* 2) host.lock 内查树快路径。 */
    chunk* hit_chunk = nullptr;
    bool saw_nonresident = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* hit = ino->tree.pages.find(off);
        if (hit != nullptr) {
            if (hit->state() == ummu::chunk_state::resident && hit->real_address != 0) {
                ++hit->pin_count;       /* 交出引用：调用方负责 put */
                hit_chunk = hit;
            } else {
                /* TODO(H-6): SWAPPED / FAULTING / SWAP_IN 的换入/等待分支。 */
                saw_nonresident = true;
            }
        }
    }
    if (hit_chunk != nullptr) {
        if (out_hit != nullptr) *out_hit = true;
        *out_kurd = ummu_fetch_page_success();
        return hit_chunk;
    }
    if (saw_nonresident) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
        return nullptr;
    }

    /* 3) H-3：优先走后端可选回调（tmpfs 与 write/fallocate 共用公共 helper，
     * 负责 max_pages 逻辑容量检查/预占、帧分配清零、插树、失败回滚与 i_size
     * 复核）；槽为空时回退到通用 readpage 路径，不阻塞其他后端创建。 */
    if (ino->i_op != nullptr && ino->i_op->page_miss_alloc != nullptr) {
        int err = 0;
        chunk* c = ino->i_op->page_miss_alloc(ino, off, &err);
        if (c != nullptr) {
            *out_kurd = ummu_fetch_page_success();
            return c;
        }
        uint16_t reason = UMMU_FETCH_PAGE_NOT_BACKED;
        if (err == -static_cast<int>(ENOSPC_V) ||
            err == -static_cast<int>(ENOMEM_V)) {
            reason = UMMU_FETCH_PAGE_ALLOC_FAILED;
        } else if (err == -static_cast<int>(ERANGE_V) ||
                   err == -static_cast<int>(EINVAL_V)) {
            reason = UMMU_FETCH_PAGE_BAD_OFFSET;
        }
        /* 原始负 errno = err。TODO(0.2 收尾: KURD 统一编排清算)：届时映射成
         * 正式 KURD 并把原始 errno 记入日志；当前测试期复用现有 FETCH_PAGE
         * 通用 reason，不自造新拓扑。 */
        *out_kurd = ummu_fetch_page_error(reason);
        return nullptr;
    }

    /* 4) 通用回退（后端没有 page_miss_alloc 槽）：锁外分配一页、清零，
     * 再锁外调 readpage 填充。按现有 tmpfs 文件页约定用 user_file
     * （order=0 exact）。0.2.2.5 S1：优先可选 readpage_paddr（同时给 pa/kva），
     * 槽为空回退旧 readpage。 */
    const bool has_readpage_paddr =
        (ino->i_op != nullptr && ino->i_op->readpage_paddr != nullptr);
    const bool has_readpage =
        (ino->i_op != nullptr && ino->i_op->readpage != nullptr);
    if (!has_readpage_paddr && !has_readpage) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_INODE_UNSUPPORTED);
        return nullptr;
    }

    KURD_t alloc_kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_file, alloc_kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        alloc_kurd.result != result_code::SUCCESS) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    void* kva = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    /* 新分配的帧是字节区：整页清零，readpage 只允许填 [0, min(4K, size-off))。 */
    __builtin_memset(kva, 0, kPageSize);

    const int rc = has_readpage_paddr
                       ? ino->i_op->readpage_paddr(ino, off, pa, kva)
                       : ino->i_op->readpage(ino, off, kva);
    if (rc < 0) {
        /* 原始负 errno = rc。TODO(0.2 收尾: KURD 统一编排清算)：届时映射成
         * 正式 KURD 并把 rc 记入日志；当前测试期统一 FETCH_PAGE/PAGE_NOT_BACKED。 */
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
        return nullptr;
    }

    /* 5) chunk 记录在锁外先分配（失败即还帧）。 */
    chunk* nc = new chunk{};
    if (nc == nullptr) {
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    nc->real_address  = static_cast<uint64_t>(pa);
    nc->set_order(0);
    nc->set_state(ummu::chunk_state::resident);
    /* 成功插入后页内容已就绪；未能插入的 nc 随之 delete，不影响树。 */
    nc->add_flag(ummu::chunk_flags::kUptodate);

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
                    again->real_address != 0) {
                    ++again->pin_count;     /* 竞争赢家：pin 它，回收本地帧 */
                    winner = again;
                    what = ins_t::present;
                } else {
                    what = ins_t::nonresident;
                }
            } else if (ino->tree.pages.insert(off, nc)) {
                nc->pin_count = 1;
                winner = nc;
                what = ins_t::inserted;
                /* 注：无 page_miss_alloc 槽的后端不做逻辑容量记账；tmpfs 已走
                 * 上面的公共 helper 在 sb->s_lock 下计费。 */
            }
        }
    }

    if (what == ins_t::inserted) {
        *out_kurd = ummu_fetch_page_success();
        return winner;
    }
    /* 未入树：记录与帧成对回收（present 时返回已 pin 的胜者）。 */
    delete nc;
    free_frame(pa);
    if (what == ins_t::present) {
        if (out_hit != nullptr) *out_hit = true;
        *out_kurd = ummu_fetch_page_success();
        return winner;
    }
    if (what == ins_t::bad_size) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
    } else if (what == ins_t::nonresident) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    } else {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
    }
    return nullptr;
}

/* ── Inode 页缓存 chunk_load_or_found（§5.4 / §5.6.1）──
 *
 * 成功返回已 pin 的 RESIDENT chunk，*out_kurd = FETCH_PAGE success；
 * 失败返回 nullptr 并写错误 KURD，不产生 pin。 */
chunk* inode_host_chunk_load_or_found(content_host_t* h, uint64_t off,
                                      KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_INODE) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return nullptr;
    }
    inode_t* ino = host_as_inode(h);
    return vfs_inode_host_page_load_or_found(h, ino, off, out_kurd, nullptr);
}

/* ── S1：只查现成 RESIDENT chunk 并 pin（MAP_SHARED 提前映射）──
 * 不分配新页、不读盘、不触发 page_miss_alloc / readpage。
 * i_size 与 host.lock 按既有锁序 `i_lock > host.lock` 复核；仅
 * `RESIDENT && real_address != 0` 返回并 pin，洞 / 非驻留 / BORROWED 返回
 * nullptr + PAGE_NOT_BACKED；越 i_size 返回 BAD_OFFSET。失败不产生 pin。 */
chunk* inode_host_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                       KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_INODE) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return nullptr;
    }
    if ((off & kPageMask) != 0) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    inode_t* ino = host_as_inode(h);
    spinlock_interrupt_about_guard ig(ino->i_lock);
    if (off >= ino->i_size) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }
    spinlock_interrupt_about_guard g(h->lock);
    chunk* hit = ino->tree.pages.find(off);
    if (hit != nullptr && hit->state() == ummu::chunk_state::resident &&
        hit->real_address != 0) {
        ++hit->pin_count;
        *out_kurd = ummu_fetch_page_success();
        return hit;
    }
    *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    return nullptr;
}

/* ── S1：MAP_SHARED 提前映射（扫描 inode 现成 RESIDENT chunk → 装 PTE）──
 *
 * best-effort：不分配、不读盘；单页/块映射失败只跳过该块，由后续 #PF 兜底。
 * 锁纪律：ummu_host_scan_resident 锁内只快照+pin、锁外调 ummu_chunk_map
 * （AS 叶锁）；不持任何 host.lock / i_lock 调 AddressSpace。映射前在
 * i_lock 下复核当前 i_size（页偏移 < i_size 才映射），避免 truncate 缩边后
 * 把越界页提前装进 PTE；所有跳过/未映射的 pin 都经 ummu_chunk_put(...,0) 归还。 */
KURD_t vfs_inode_premap_resident(AddressSpace* as, ummu_interval_t* iv,
                                 content_host_t* host, uint64_t host_off,
                                 uint64_t bytes, uint64_t vend, pgaccess prot)
{
    /* S5：MAP_SHARED 提前映射同路径适用于 CONTENT_BLOCK（bdev 页缓存与
     * inode 页缓存共用 inode_t/host，只是 ops/klass 不同）。 */
    if (as == nullptr || iv == nullptr || host == nullptr ||
        (host->klass != CONTENT_INODE && host->klass != CONTENT_BLOCK) ||
        bytes == 0 ||
        (host_off & kPageMask) != 0 || (bytes & kPageMask) != 0 ||
        (vend & kPageMask) != 0) {
        return ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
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
        return ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
    }

    const uint64_t b_va_lo = binding->vbase;
    uint64_t b_va_hi = binding->vbase + binding->bytes;
    if (vend < b_va_hi) b_va_hi = vend;
    if (b_va_hi <= b_va_lo) {
        return ummu_fetch_page_success();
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
        return ummu_fetch_page_success();
    }

    constexpr uint32_t kBatch = 32;
    ummu_resident_snap snaps[kBatch];
    uint64_t cursor = host_map_lo;

    for (;;) {
        KURD_t sk{};
        const uint32_t n = ummu_host_scan_resident(
            host, host_map_lo, scan_hi, &cursor, snaps, kBatch, &sk);
        if (error_kurd(sk)) {
            return sk;
        }
        if (n == 0) break;

        for (uint32_t i = 0; i < n; ++i) {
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

    return ummu_fetch_page_success();
}

/* ── release：双引用销毁协调（D8）。不能在 host.lock 内调用（ummu 已在锁外）──
 * 不得 delete inode；只通知 VFS 重查 i_count/i_nlink/host.refcount。 */
void inode_host_release(content_host_t* h)
{
    if (h == nullptr) return;
    inode_t* ino = host_as_inode(h);
    vfs_inode_try_destroy(ino);
}

namespace {
const content_host_ops g_inode_host_ops = {
    .chunk_load_or_found = inode_host_chunk_load_or_found,
    .release             = inode_host_release,
    .range_ok            = inode_host_range_ok,
    .range_page_ok       = inode_host_range_page_ok,
    .chunk_lookup_resident = inode_host_chunk_lookup_resident,
};
} // namespace

const content_host_ops* vfs_inode_host_ops()
{
    return &g_inode_host_ops;
}
