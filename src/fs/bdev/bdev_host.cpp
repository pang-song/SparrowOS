/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev_host.cpp — bdev content_host_ops / readpage_paddr / 页缓存读写
 *
 * 0.2.2.5 S2（draft §2.1/§2.3/§2.4/§2.5/§3.2）：
 *   · bdev host 复用 inode_t（host 偏移 0，klass=CONTENT_BLOCK）与通用
 *     inode host 页缓存慢路径 helper（vfs_inode_host_page_load_or_found）；
 *   · readpage_paddr 只做 kblk 整页读（pbuf{pa,4096}；末页按容量截短、
 *     余下字节清零），不持 host.lock；
 *   · sync 按 kOnDma/pin 协议由通用回写驱动调用：锁外 kblk write 一页，
 *     LBA = off / lbs，失败返回负 errno；
 *   · evict 复用 S1 通用驱逐驱动（vfs_host_evict_chunk，经 sync 回写脏页）；
 *   · read/write 统一走页缓存（部分页写 read-modify-write；边界按 §2.5），
 *     写后仅在 host.lock 置 kDirty/kAccessed，不立即回写；
 *   · read_kernel（在 bdev_ops.cpp）用 FPA bounce 逐页读 kblk，不碰页缓存。
 *
 * 锁纪律（LockDiscipline §3.2 VFS/UMMU 行 + S2 bdev 表锁）：
 *   · host.lock 临界区只查/插树、改 flags/pin；FPA、kblk、memcpy 全在锁外；
 *   · 不持 host.lock / i_lock 调 kblk 或 FreePagesAllocator；
 *   · bdev 表锁不与 host.lock 嵌套（vfs_inode_get 短取 i_lock：登记边
 *     g_bdev_table_lock > i_lock）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "bdev_internal.h"

#include <new>     /* ::operator new / delete（chunk 记录） */
#include <stdint.h>
#include <cerrno>

#include "abi/usercall_abi.h"   /* errno V */
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h" /* PHYACC_VA */
#include "ummu/chunk.h"
#include "ummu/content_tree.h"
#include "ummu/host.h"
#include "ummu/ummu.h"
#include "ummu/chunk_account.h"          /* ummu_chunk_put */
#include "util/lock.h"
#include "vfs/writeback.h"      /* vfs_host_evict_chunk */
#include "vfs/vfs_types.h"

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;

inline inode_t* host_as_inode(content_host_t* h)
{
    return reinterpret_cast<inode_t*>(h);
}

inline uint64_t inode_size_snapshot(inode_t* ino)
{
    uint64_t size;
    spinlock_interrupt_about_guard g(ino->i_lock);
    size = ino->i_size;
    return size;
}

/* ── 低层 kblk 页读：把 page_off 这一页读进 pa/kva（不碰页缓存/统计）──
 * 返回 kblk status；末页按容量截短读取并清零余下字节。 */
kblk::status disk_read_page(bdev_entry_t* e, uint64_t page_off,
                            phyaddr_t pa, void* kva)
{
    if (e == nullptr || e->disk == nullptr || !e->whole.bound()) {
        return kblk::status::not_ready;
    }
    if (kva == nullptr || pa == 0) return kblk::status::bad_param;
    if ((page_off & kPageMask) != 0) return kblk::status::bad_param;
    if (page_off >= e->capacity_bytes) return kblk::status::out_of_range;

    const uint32_t lbs = e->lbs;
    if (lbs == 0 || lbs > 4096u || (4096u % lbs) != 0u) {
        return kblk::status::not_ready;
    }

    uint64_t page_bytes = e->capacity_bytes - page_off;
    if (page_bytes > kPageSize) page_bytes = kPageSize;
    if ((page_bytes % lbs) != 0 || page_bytes == 0) {
        return kblk::status::bad_param;
    }
    const uint64_t lbas = page_bytes / lbs;

    kblk::pbuf_t buf{};
    buf.pbase = static_cast<uint64_t>(pa);
    buf.size = kPageSize;
    const kblk::status st =
        e->whole.read(page_off / lbs, lbas, buf);
    if (st != kblk::status::ok) return st;

    if (page_bytes < kPageSize) {
        __builtin_memset(static_cast<uint8_t*>(kva) + page_bytes, 0,
                         kPageSize - page_bytes);
    }
    return kblk::status::ok;
}

/* ── range_ok：按 i_size 快照（与 inode_host 同口径）── */
bool bdev_host_range_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr || h->klass != CONTENT_BLOCK) return false;
    inode_t* ino = host_as_inode(h);
    const uint64_t size = inode_size_snapshot(ino);
    return off <= size && len <= size - off;
}

/* ── range_page_ok：仅校验页对齐与无溢出，不按 i_size 截断（D7/R-01）；
 * 允许映射越过容量末尾，越界页由缺页 chunk_load_or_found 拒绝（§2.5）。 */
bool bdev_host_range_page_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr || h->klass != CONTENT_BLOCK) return false;
    if ((off & kPageMask) != 0) return false;
    if (len > UINT64_MAX - off) return false;
    return true;
}

/* ── chunk_load_or_found：bdev host 复用通用 inode host 慢路径 helper ── */
int bdev_host_chunk_load_or_found(content_host_t* h, uint64_t off,
                                  chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (h == nullptr || h->klass != CONTENT_BLOCK) return -EINVAL;
    if ((off & kPageMask) != 0) return -EINVAL;
    inode_t* ino = host_as_inode(h);
    if (off >= inode_size_snapshot(ino)) return -EINVAL;

    bdev_stats_note_load_request();
    vfs_page_load_result res{};
    chunk* c = vfs_inode_host_page_load_or_found(h, ino, off, &res);
    if (c == nullptr) return res.rc;
    if (res.hit) bdev_stats_note_cache_hit();
    else bdev_stats_note_cache_miss();
    *out = c;
    return 0;
}

/* ── chunk_lookup_resident：只查现成 RESIDENT chunk 并 pin（premap 用）── */
int bdev_host_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                    chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (h == nullptr || h->klass != CONTENT_BLOCK) return -EINVAL;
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

/* release：统一计数归零时只通知 VFS 重查销毁条件（表持引用/共享 inode 不得
 * 被误删；inode_host_release 同口径）。inode 的 i_count 与 host.refcount 是
 * 同一计数，最后归零者才会走到这里或 vfs_inode_put；try_destroy 的 I_FREEING
 * gate 保证恰好一次销毁，不会与 VFS put 双触发。 */
void bdev_host_release(content_host_t* h)
{
    if (h == nullptr) return;
    vfs_inode_try_destroy(host_as_inode(h));
}

/* note_writable_map：可写 PTE 首次装入 / mprotect 转可写时短锁置 kDirty
 * （S1 公共出口契约：调用方不持 host.lock，不得反向调 AS/睡眠）。 */
void bdev_host_note_writable_map(content_host_t* h, uint64_t off, chunk* c,
                                 uint64_t pages)
{
    (void)off;
    (void)pages;
    if (h == nullptr || c == nullptr) return;
    spinlock_interrupt_about_guard g(h->lock);
    ummu::chunk_account::mark_dirty(c);
    c->add_flag(ummu::chunk_flags::kAccessed);
}

/* sync：把 off 处这一页写回背衬（调用方：无 host.lock、c 已 pin、
 * kOnDma 已置、kDirty 已清；失败由通用驱动恢复 kDirty）。 */
int bdev_host_sync(content_host_t* h, uint64_t off, chunk* c)
{
    if (h == nullptr || c == nullptr || (off & kPageMask) != 0) return -EINVAL;
    inode_t* ino = host_as_inode(h);
    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr || !e->whole.bound() ||
        e->lbs == 0) {
        return -EFAULT;
    }
    if (c->state() != ummu::chunk_state::resident || c->real_address == 0 ||
        c->order() != 0) {
        return -EFAULT;
    }
    if (off >= e->capacity_bytes) return -EINVAL;

    uint64_t page_bytes = e->capacity_bytes - off;
    if (page_bytes > kPageSize) page_bytes = kPageSize;
    const uint32_t lbs = e->lbs;
    if ((page_bytes % lbs) != 0 || page_bytes == 0) return -EINVAL;
    const uint64_t lbas = page_bytes / lbs;

    bdev_stats_note_writeback_attempt();

    kblk::pbuf_t buf{};
    buf.pbase = c->real_address;   /* FPA 4K 页，DMA 对齐 */
    buf.size = kPageSize;
    const kblk::status st = e->whole.write(off / lbs, lbas, buf);
    if (st != kblk::status::ok) {
        bdev_stats_note_writeback_error();
        return -EIO;
    }
    bdev_stats_note_writeback_success(page_bytes);
    return 0;
}

/* evict：契约槽（调用方可直接调；0.2.2.5 仅测试可调）。按 §3.2 复用 S1
 * 通用驱逐驱动：干净页摘树+释放帧；脏页先 sync 成功再丢；busy/BORROWED
 * 拒绝；失败不丢帧。调用方不得持 host.lock。 */
int bdev_host_evict(content_host_t* h, uint64_t off, chunk* c)
{
    if (h == nullptr || c == nullptr || h->klass != CONTENT_BLOCK ||
        (off & kPageMask) != 0) {
        return -EINVAL;
    }
    {
        spinlock_interrupt_about_guard g(h->lock);
        uint64_t found_off = 0;
        chunk* live = content_host_tree(h)->pages.find_with_key(off, &found_off);
        if (live == nullptr || found_off != off || live != c) {
            return -EINVAL;
        }
    }
    bdev_stats_note_evict_attempt();
    const int k = vfs_host_evict_chunk(h, off);
    if (k < 0) bdev_stats_note_evict_error();
    return k;
}

/* ── readpage_paddr：把 page_off 页从 kblk 读入 pa（inode_ops 槽）──
 * 可读写 VA 由 PA 自行经 PHYACC_VA 推出（回调不再重复接收 kva 参数）。 */
int bdev_readpage_paddr(inode_t* ino, uint64_t page_off, phyaddr_t pa)
{
    if (ino == nullptr || ino->host.klass != CONTENT_BLOCK) {
        return -static_cast<int>(EINVAL);
    }
    if ((page_off & kPageMask) != 0 || pa == 0) {
        return -static_cast<int>(EINVAL);
    }
    void* kva = reinterpret_cast<void*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    if (kva == nullptr) return -static_cast<int>(EINVAL);
    const uint64_t size = inode_size_snapshot(ino);
    if (page_off >= size) return -static_cast<int>(EINVAL);

    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr) {
        return -static_cast<int>(EIO);
    }

    bdev_stats_note_readpage_request();
    const kblk::status st = disk_read_page(e, page_off, pa, kva);
    if (st != kblk::status::ok) {
        bdev_stats_note_readpage_error();
        return -static_cast<int>(EIO);
    }
    return 0;
}

} // namespace

/* ── bdev inode 销毁时释放页缓存全部 chunk（锁内摘树、锁外统一状态分派）──
 * 0.2.3 阶段 4：RESIDENT 放帧、SWAPPED 还槽（统一 helper，绝不当 paddr），
 * kOnDma/FAULTING 不摘除，线程态 IF=1 等 page_wait 后再重试（IF=0 保守
 * 返回保留在途项，避免 UAF）。 */
void bdev_inode_free_pages(inode_t* ino)
{
    if (ino == nullptr) return;
    constexpr uint32_t kBatch = 32;
    for (;;) {
        uint64_t offs[kBatch];
        chunk* victims[kBatch];
        uint32_t n = 0;
        bool saw_busy = false;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            content_tree* tree = content_host_tree(&ino->host);
            tree->pages.for_each([&](uint64_t off, chunk& c) {
                if (n >= kBatch) return false;
                if (chunk_is_busy(c)) {
                    saw_busy = true;
                    return true;
                }
                offs[n] = off;
                victims[n++] = &c;
                return true;
            });
            for (uint32_t i = 0; i < n; ++i) {
                victims[i] = tree->pages.erase(offs[i]);
            }
        }
        for (uint32_t i = 0; i < n; ++i) {
            chunk* c = victims[i];
            if (c == nullptr) continue;
            ummu_chunk_release_info info{};
            const int rc = ummu_chunk_release(&ino->host, c, nullptr, &info);
            if (rc != 0) {
                /* fail-closed：释放失败（记录未删）放回树里并保留，返回保留
                 * 宿主对象（不静默丢记录/槽）。 */
                spinlock_interrupt_about_guard g(ino->host.lock);
                content_tree* tree = content_host_tree(&ino->host);
                if (tree->pages.find(offs[i]) != c)
                    (void)tree->pages.insert(offs[i], c);
                return;
            }
            if (info.status != ummu_chunk_release_status::released) {
                spinlock_interrupt_about_guard g(ino->host.lock);
                content_tree* tree = content_host_tree(&ino->host);
                if (tree->pages.find(offs[i]) != c)
                    (void)tree->pages.insert(offs[i], c);
                saw_busy = true;
            }
        }
        if (n != 0) continue;
        if (!saw_busy) {
            bool empty = false;
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                empty = (content_host_tree(&ino->host)->pages.nr_entries() == 0);
            }
            if (empty) return;
            continue;
        }
        uint64_t busy_off = 0;
        bool has_busy = false;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            content_host_tree(&ino->host)->pages.for_each(
                [&](uint64_t off, chunk& c) {
                    if (!chunk_is_busy(c)) return true;
                    busy_off = off;
                    has_busy = true;
                    return false;
                });
        }
        if (!has_busy) continue;
        if (ummu_chunk_release_wait(&ino->host, busy_off) < 0) return;
    }
}

/* ── 页缓存 read/write（显式偏移；fops read/write 也走这里）── */

int64_t bdev_read(inode_t* ino, uint64_t off, void* kbuf, uint64_t len)
{
    if (ino == nullptr || ino->host.klass != CONTENT_BLOCK) {
        return -static_cast<int>(EINVAL);
    }
    if (len == 0) return 0;
    if (kbuf == nullptr) return -static_cast<int>(EINVAL);

    const uint64_t size = inode_size_snapshot(ino);
    if (off >= size) return 0;   /* EOF：起点 >= capacity 返回 0 */

    uint64_t want = size - off;
    if (want > len) want = len;

    uint8_t* dst = static_cast<uint8_t*>(kbuf);
    uint64_t done = 0;
    while (done < want) {
        const uint64_t cur = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page = cur - page_off;
        uint64_t n = kPageSize - in_page;
        if (n > want - done) n = want - done;

        chunk* c = nullptr;
        const int brc = ino->host.ops->chunk_load_or_found(&ino->host, page_off, &c);
        if (brc < 0 || c == nullptr) {
            return -static_cast<int>(EIO);
        }
        const uint8_t* src = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        __builtin_memcpy(dst + done, src + in_page, n);
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            c->add_flag(ummu::chunk_flags::kAccessed);
        }
        ummu_chunk_put(&ino->host, c, 0);
        done += n;
    }
    return static_cast<int64_t>(done);
}

int64_t bdev_write(inode_t* ino, uint64_t off, const void* kbuf, uint64_t len)
{
    if (ino == nullptr || ino->host.klass != CONTENT_BLOCK) {
        return -static_cast<int>(EINVAL);
    }
    if (len == 0) return 0;
    if (kbuf == nullptr) return -static_cast<int>(EINVAL);
    if (off > UINT64_MAX - len) return -static_cast<int>(EFBIG);

    const uint64_t size = inode_size_snapshot(ino);
    if (off >= size) return -static_cast<int>(ENOSPC);

    uint64_t want = size - off;
    if (want > len) want = len;   /* 跨末尾短写至 capacity */

    const uint8_t* src = static_cast<const uint8_t*>(kbuf);
    uint64_t done = 0;
    while (done < want) {
        const uint64_t cur = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page = cur - page_off;
        uint64_t n = kPageSize - in_page;
        if (n > want - done) n = want - done;

        /* 部分页写 = read-modify-write：miss 时 chunk_load_or_found 必然从盘
         * 读入原页（readpage_paddr），不能像 tmpfs 那样清零新建。 */
        chunk* c = nullptr;
        const int brc = ino->host.ops->chunk_load_or_found(&ino->host, page_off, &c);
        if (brc < 0 || c == nullptr) {
            return -static_cast<int>(EIO);
        }
        uint8_t* dst = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        __builtin_memcpy(dst + in_page, src + done, n);
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            ummu::chunk_account::mark_dirty(c);
            c->add_flag(ummu::chunk_flags::kAccessed);
        }
        ummu_chunk_put(&ino->host, c, 0);
        done += n;
    }
    return static_cast<int64_t>(done);
}

int bdev_host_mem_wiring(content_host_t* h, uint32_t budget_pages,
                         content_mem_wiring_result* out)
{
    if (h == nullptr || h->klass != CONTENT_BLOCK) return -EINVAL;
    return ummu_host_mem_wiring_common(h, budget_pages, out);
}

/* ── content_host_ops 表（末尾可选槽追加；旧结构体形状不变）── */
namespace {
const content_host_ops g_bdev_host_ops = {
    .chunk_load_or_found = bdev_host_chunk_load_or_found,
    .release             = bdev_host_release,
    .range_ok            = bdev_host_range_ok,
    .range_page_ok       = bdev_host_range_page_ok,
    .chunk_lookup_resident = bdev_host_chunk_lookup_resident,
    .note_writable_map   = bdev_host_note_writable_map,
    .sync                = bdev_host_sync,
    .evict               = bdev_host_evict,
    .mem_wiring          = bdev_host_mem_wiring,
};
} // namespace

const content_host_ops* bdev_host_ops()
{
    return &g_bdev_host_ops;
}

/* bdev_ops.cpp 用：读页实现暴露给 inode_ops/inode_ops 静态表（内部符号）。 */
int bdev_readpage_paddr_entry(inode_t* ino, uint64_t page_off, phyaddr_t pa)
{
    return bdev_readpage_paddr(ino, page_off, pa);
}

kblk::status bdev_disk_read_page_for_read_kernel(bdev_entry_t* e,
                                                 uint64_t page_off,
                                                 phyaddr_t pa, void* kva)
{
    return disk_read_page(e, page_off, pa, kva);
}
