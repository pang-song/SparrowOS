/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_host.cpp — inode_t 作为 content_host 的 ops 实现（H-2 / D8 / D10 / §5.4）
 *
 * 职责（全部在 VFS 侧，不反向依赖 tmpfs）：
 *   · range_ok：读 i_lock 下 i_size 快照，忽略 host.window_size（D10）；
 *   · chunk_load_or_found：Inode 页缓存 get-or-fill + pin；
 *       RESIDENT 命中 → pin++；非驻留 → PAGE_NOT_BACKED（TODO H-6）；
 *       miss → 锁外分配 1 页（order=0，exact）并清零，锁外调
 *       ino->i_op->readpage(ino, off, PHYACC_VA(pa))；成功后复核 i_size，
 *       再 host.lock 内二次检查插入 chunk；
 *   · release：host.refcount 归零时只通知 VFS 做双引用销毁检查
 *       vfs_inode_try_destroy(ino)，绝不直接 delete inode。
 *
 * 锁纪律（LockDiscipline §3.2 / §五）：
 *   · host.lock 只做 tree.pages 查/插与 pin_count；分配/清零/readpage 都在
 *     锁外；i_lock 快照与 host.lock 临界区不嵌套（顺序先 i_lock、放锁后才
 *     host.lock；try_destroy 内部 i_lock > host.lock 是既有 VFS 锁序）；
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
#include "ummu/chunk.h"                 /* chunk / UMMU_CHUNK_RESIDENT */
#include "ummu/ummu.h"                  /* ummu_fetch_page_success/error */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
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
    if ((off & kPageMask) != 0) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    inode_t* ino = host_as_inode(h);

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
            if (hit->state == UMMU_CHUNK_RESIDENT && hit->real_address != 0) {
                ++hit->pin_count;       /* 交出引用：调用方负责 put */
                hit_chunk = hit;
            } else {
                /* TODO(H-6): SWAPPED / FAULTING / SWAP_IN 的换入/等待分支。 */
                saw_nonresident = true;
            }
        }
    }
    if (hit_chunk != nullptr) {
        *out_kurd = ummu_fetch_page_success();
        return hit_chunk;
    }
    if (saw_nonresident) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
        return nullptr;
    }

    /* 3) miss：锁外分配一页、清零，再锁外调 readpage 填充。
     * 按现有 tmpfs 文件页约定用 user_file（order=0 exact；H-3 页路径收敛时
     * 统一页状态口径）。 */
    if (ino->i_op == nullptr || ino->i_op->readpage == nullptr) {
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

    const int rc = ino->i_op->readpage(ino, off, kva);
    if (rc < 0) {
        /* 原始负 errno = rc。TODO(0.2 收尾: KURD 统一编排清算)：届时映射成
         * 正式 KURD 并把 rc 记入日志；当前测试期统一 FETCH_PAGE/PAGE_NOT_BACKED。 */
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
        return nullptr;
    }

    /* 4) readpage 可能在锁外睡眠/被 truncate 并发：回锁前复核 i_size，
     * 已缩到 off 之外则丢掉本地帧，绝不留下越界 chunk。 */
    if (off >= inode_size_snapshot(ino)) {
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    /* 5) host.lock 内二次检查并插入。chunk 记录在锁外先分配（失败即还帧）。 */
    chunk* nc = new chunk{};
    if (nc == nullptr) {
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    nc->in_window_off = off;
    nc->real_address  = static_cast<uint64_t>(pa);
    nc->order         = 0;
    nc->state         = UMMU_CHUNK_RESIDENT;

    chunk* winner = nullptr;
    bool inserted = false;
    bool nonresident_race = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* again = ino->tree.pages.find(off);
        if (again != nullptr) {
            if (again->state == UMMU_CHUNK_RESIDENT &&
                again->real_address != 0) {
                ++again->pin_count;     /* 竞争赢家：pin 它，回收本地帧 */
                winner = again;
            } else {
                nonresident_race = true;
            }
        } else if (ino->tree.pages.insert(nc)) {
            nc->pin_count = 1;
            winner = nc;
            inserted = true;
            /* TODO(H-3: tmpfs sb 逻辑容量计费接入公共 chunk helper)。
             * 本跳不做 max_pages/nr_pages 计费与 tmpfs 页路径收敛；当前尚无
             * uelf binding 指向 inode host，运行期路径不可达，不计费不产生
             * 错误账目。H-3 在此处按 common helper 一并接入。 */
        }
    }

    if (winner == nullptr) {
        delete nc;
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(
            nonresident_race ? UMMU_FETCH_PAGE_NOT_BACKED
                             : UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    if (!inserted) {
        /* 输掉竞争：本地记录与帧成对回收，返回胜者（已 pin）。 */
        delete nc;
        free_frame(pa);
    }
    *out_kurd = ummu_fetch_page_success();
    return winner;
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
};
} // namespace

const content_host_ops* vfs_inode_host_ops()
{
    return &g_inode_host_ops;
}
