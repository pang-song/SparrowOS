/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file.cpp — private_file_t 懒播种宿主实现（H-4 / §5.3）
 *
 * 职责（全部在 VFS 侧，不依赖 tmpfs 私有结构）：
 *   · vfs_private_file_create：参数/i_size 校验、vfs_inode_get 源 inode、
 *     真构造 private_file_t、填 klass/ops/tree 并发 publish；不分配 chunk/frame、
 *     不读内容；失败成对回滚（put 源引用 + delete）。
 *   · chunk_load_or_found：get-or-fill + pin（实现见 private_file_load.cpp）；
 *       - host.lock 内查 tree.pages 快路径：RESIDENT（real_address!=0 且
 *         非 kOnDma）→ pin++ 返回；
 *         非驻留（SWAPPED/FAULTING）或 kOnDma → 锁外 ummu_host_wait_page_ready
 *         被动换入/等待后重查；坏 alias（BORROWED 源非 RESIDENT）→ -EFAULT；
 *       - 未命中：锁外分配 1 页（order=0，user_anonymous，exact）并清零整页；
 *         file_bytes > off 时经 vfs_inode_read_kernel 从源 inode 读入
 *         min(4K, file_bytes - off) 字节（C9：不分配源页、不回填源页缓存，
 *         D13），其余页尾保持 0（不泄漏源文件后续字节）；
 *       - chunk 记录在锁外 new，锁内二次检查后插入并 pin_count=1；竞争输掉
 *         则回收本地帧/记录并 pin 胜者；插入失败成对回收。
 *   · release：由 ummu 在 host.lock 释放后调用；批量摘 chunk（锁内收集/摘除
 *     → 锁外按 state 统一走 ummu_chunk_release：RESIDENT 放帧 / SWAPPED 还槽 /
 *     BORROWED 归还借用并 delete；busy 等 page_wait 后重试）→ pages.clear →
 *     finalize（摘源反指链 / unpublish / put 源 inode / delete）；失败 fail-closed。
 *   · sync 不实现：私有窗口写只进私有 chunk，绝不回写源 inode。
 *
 * 锁纪律（Docs/LockDiscipline.md / §5.1）：
 *   · host.lock 只做 tree.pages 查/插/pin 与摘除；FPA 分配/释放、清零、
 *     源 inode 读取（含其内部 i_lock/host.lock）全部在锁外；
 *   · release 不反向重入 host.lock（判定/摘除各取一次短锁，放锁后才调
 *     FPA free / vfs_inode_put / delete）。
 *
 * 错误码：统一 0 / 负 errno；页加载失败归并见各函数契约（源读取失败
 *   归并 -EIO 等），不回写源 inode。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete（chunk 记录） */
#include <stdint.h>
#include <cerrno>

#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "vfs/inode_read.h"
#include "ummu/chunk.h"                 /* chunk / ummu::chunk_state */
#include "ummu/ensure.h"                /* ummu_host_get / ummu_host_put */
#include "ummu/ummu.h"                  /* ummu_fetch_page_* / publish */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "util/lock.h"                  /* spinlock_interrupt_about_guard */
#include "boot/panic_v2.h"              /* release 失败 fail-fast 诊断 */


#include "private_file_internal.h"

using namespace private_file_detail;

void free_frame(phyaddr_t pa)
{
    if (pa == 0) return;
    (void)FreePagesAllocator::free(pa, kPageSize, /*exact=*/true);
}

/* S4：摘除源 inode 反指链（i_lock 内只做链操作；未入链幂等）。
 * 调用方不得持 private.host.lock / source.host.lock。 */
static void private_file_unlink_source_chain(private_file_t* pf)
{
    if (pf == nullptr || pf->source_inode == nullptr) return;
    inode_t* src = pf->source_inode;
    spinlock_interrupt_about_guard ig(src->i_lock);
    (void)src->i_private_files.erase(*pf);
}

/* 最终销毁（只有在所有 chunk/在途 BORROWED 别名都退休后才调用）。 */
void private_file_finalize(private_file_t* pf)
{
    if (pf == nullptr) return;
    inode_t* src = pf->source_inode;
    /* P2 断言：pending 表与 orphan_borrowed 必须在最终销毁前同时收口；
     * 违反说明漏退休/计数错，fail-closed 带诊断，绝不静默丢弃表项。 */
    const uint64_t pending_n = pf->pending_borrowed.nr_entries();
    if (pending_n != 0 || pf->orphan_borrowed != 0) {
        panic_v2(nullptr,
                 "private_file_finalize invariant violated: host=%p "
                 "source_ino=%llu pending=%llu orphan_borrowed=%u",
                 static_cast<void*>(&pf->host),
                 static_cast<unsigned long long>(
                     src != nullptr ? src->i_ino : 0),
                 static_cast<unsigned long long>(pending_n),
                 static_cast<unsigned>(pf->orphan_borrowed));
    }
    /* S2/S4：release_pending 期间保持源 inode 反指链可见（诊断/reclaim
     * 一致）；最终销毁前在 put 源 inode 之前幂等摘链，确保
     * vfs_inode_try_destroy 看到的 i_private_files 已收口。调用上下文
     * （release 尾部 / retire 回调锁外）不持任何 host 锁，允许取 i_lock。 */
    private_file_unlink_source_chain(pf);
    ummu_content_tree_unpublish(&pf->tree);
    pf->source_inode = nullptr;
    if (src != nullptr) vfs_inode_put(src);
    delete pf;
}

struct pf_release_batch {
    chunk* chunks[kReleaseBatch];
    uint64_t keys[kReleaseBatch];
    chunk* borrow_now[kReleaseBatch];
    chunk* release_now[kReleaseBatch];
    uint64_t release_keys[kReleaseBatch];
    unsigned n = 0, bn = 0, rn = 0;
    bool saw_busy = false;
    bool pending_err = false;
};

/* 锁内收集 + erase（for_each 期间禁止 erase）并按 state 分类到本批：
 *   · BORROWED：摘除并按既有 S4 延迟退休协议分类（pin/map=0 → borrow_now；
 *     否则 orphan_borrowed++，保留源 borrow_count 等归零回调）；
 *   · kOnDma / FAULTING busy：本轮不摘除，置 saw_busy 交给调用方 wait/defer；
 *   · 其它（RESIDENT/SWAPPED）：摘除进 release_now，锁外统一
 *     ummu_chunk_release 分派（RESIDENT 放帧 / SWAPPED 还槽，绝不混用）。 */
void pf_release_detach_batch_locked(private_file_t* pf, pf_release_batch* b)
{
    spinlock_interrupt_about_guard g(pf->host.lock);
    chunk* cand[kReleaseBatch];
    unsigned cn = 0;
    pf->tree.pages.for_each([&](uint64_t key, chunk& c) {
        if (cn >= kReleaseBatch) return false;
        if (c.state() != ummu::chunk_state::borrowed && chunk_is_busy(c)) {
            b->saw_busy = true;
            return true;
        }
        b->keys[cn] = key;
        cand[cn++] = &c;
        return true;
    });
    for (unsigned i = 0; i < cn; ++i) {
        chunk* c = cand[i];
        const bool is_borrowed =
            (c != nullptr && c->state() == ummu::chunk_state::borrowed);
        const bool immediate = is_borrowed && c->pin_count == 0 &&
                               c->map_count == 0;
        bool pending_added = false;
        if (is_borrowed && !immediate) {
            /* P0：detached-but-not-retired alias 挂起表；插入必须在摘树
             * 同一 host.lock 临界区内完成，键为 chunk* 身份。 */
            if (!pf_pending_add_locked(pf, c)) {
                b->pending_err = true;
                continue;   /* 保留在树中，不制造无主记录 */
            }
            pending_added = true;
        }
        chunk* erased = pf->tree.pages.erase(b->keys[i]);
        b->chunks[i] = erased;
        if (erased == nullptr) {
            if (pending_added) pf_pending_remove_locked(pf, c);
            continue;
        }
        c = erased;
        ++b->n;
        if (c->state() == ummu::chunk_state::borrowed) {
            if (immediate) {
                /* 立即退休路径不挂起；清 kDetached 令牌后删。 */
                c->clear_flag(ummu::chunk_flags::kDetached);
                b->borrow_now[b->bn++] = c;
            } else {
                /* 在途 pin / 残留 PTE：挂入 pending 表，保留源 borrow_count
                 * 等 pin/map 归零后由统一 claim 退休。 */
                c->add_flag(ummu::chunk_flags::kDetached);
                ++pf->orphan_borrowed;
            }
        } else {
            b->release_keys[b->rn] = b->keys[i];
            b->release_now[b->rn++] = c;
        }
    }
}

/* BORROWED 释放回调：归还源 borrow_count 后 delete（绝不 FPA free 源帧/槽）。 */
struct pf_release_borrow_ctx {
    inode_t* src = nullptr;
};

void pf_release_borrow_cb(void* ctx, chunk* c)
{
    if (c == nullptr) return;
    inode_t* src = static_cast<pf_release_borrow_ctx*>(ctx) != nullptr
                       ? static_cast<pf_release_borrow_ctx*>(ctx)->src
                       : nullptr;
    if (src != nullptr && c->state() == ummu::chunk_state::borrowed) {
        spinlock_interrupt_about_guard sg(src->host.lock);
        chunk* bsrc = chunk_borrow_source(*c);
        if (bsrc != nullptr && bsrc->borrow_count > 0) {
            --bsrc->borrow_count;
        }
    }
    c->clear_flag(ummu::chunk_flags::kDetached);
    delete c;
}

/* 锁外统一分派：borrow_now 经 retire_borrowed 只归还借用；release_now 经
 * ummu_chunk_release（RESIDENT 放帧、SWAPPED 还槽、BORROWED 防御）。不持
 * private.host.lock / source.host.lock 调用 helper（回调内短暂取源锁）。
 *
 * fail-closed：release_now 返回负 errno（SWAPPED 还槽失败等）或非 released
 * 时记录未被删除——按原 key 放回 private_file 树并返回负 errno，调用方据此
 * 保留宿主对象，绝不吞错误或丢槽。 */
int pf_release_dispose_batch(inode_t* src, content_host_t* host,
                             pf_release_batch* b)
{
    for (unsigned i = 0; i < b->bn; ++i) {
        pf_release_borrow_ctx ctx{src};
        ummu_chunk_release_ops ops{};
        ops.ctx = &ctx;
        ops.retire_borrowed = pf_release_borrow_cb;
        ummu_chunk_release_info info{};
        const int rc = ummu_chunk_release(nullptr, b->borrow_now[i], &ops,
                                          &info);
        if (rc != 0) return rc;
    }
    for (unsigned i = 0; i < b->rn; ++i) {
        chunk* c = b->release_now[i];
        if (c == nullptr) continue;
        ummu_chunk_release_info info{};
        const int rc = ummu_chunk_release(host, c, nullptr, &info);
        if (rc != 0 || info.status != ummu_chunk_release_status::released) {
            spinlock_interrupt_about_guard g(host->lock);
            if (host_as_private_file(host)->tree.pages.find(b->release_keys[i]) != c)
                (void)host_as_private_file(host)->tree.pages.insert(
                    b->release_keys[i], c);
            return rc != 0 ? rc : -EAGAIN;
        }
    }
    return 0;
}

/* ── release：host.refcount 归零时由 ummu 在 host.lock 释放后调用 ──
 * 顺序：批量摘 chunk（锁内收集/摘除）→ 锁外按 state 走 ummu_chunk_release
 * （RESIDENT 放帧 / SWAPPED 还槽 / BORROWED 归还借用并 delete）→ pages.clear
 * → finalize（摘反指链 / unpublish / vfs_inode_put(source_inode) / delete）。
 * S4：BORROWED 别名若有在途 pin_count>0，不立即归还源 borrow_count、不
 * delete 该别名；记入 orphan_borrowed 并延迟最终销毁（release_pending），
 * 由最后一个 pin 归零时的 ummu_chunk_put → retire_borrowed 回调收尾。
 * 不反向重入 host.lock；释放统一按 state 分派，绝不把 SWAPPED 槽编码当物理帧 free。 */
void private_file_release(content_host_t* h)
{
    if (h == nullptr) return;
    private_file_t* pf = host_as_private_file(h);

    /* 契约防御：归零后调用才允许释放；refcount/rmap 非空属调用方违约，
     * 不 delete 对象（与 pure_mem_release 口径一致）。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (host_refcount_load(&pf->host) != 0 || !pf->host.rmap.empty())
            return;
        pf->release_active = true;
    }

    inode_t* src = pf->source_inode;

    /* 分批摘除：锁内收集 + erase（for_each 期间禁止 erase），锁外统一分派。
     * 在途 kOnDma/FAULTING 不摘除，经 ummu_chunk_release_wait（线程态 IF=1
     * 等 page_wait）落地后再重试；等待失败（如 IF=0 返回 -EAGAIN）时宿主
     * 计数已归零、无主可重试：复位 release_active 后带诊断 panic，绝不静默滞留。 */
    for (;;) {
        pf_release_batch b{};
        pf_release_detach_batch_locked(pf, &b);
        if (b.pending_err) {
            panic_v2(nullptr,
                     "private_file_release pending table insert failed: "
                     "host=%p source_ino=%llu",
                     static_cast<void*>(h),
                     static_cast<unsigned long long>(
                         src != nullptr ? src->i_ino : 0));
        }
        if (b.n != 0) {
            const int drc = pf_release_dispose_batch(src, h, &b);
            if (drc != 0) {
                /* fail-closed 记录已放回树，但宿主计数已为 0：PRIVATE host_ref
                 * 拒绝 0→1，且不存在新的 put 入口来重试 release；静默 return
                 * 会永久滞留宿主、source inode 引用与未归还的 swap 槽（WIP
                 * 缺陷）。按 inode 销毁公共不变量 fail-fast：先复位状态再带
                 * 诊断 panic，绝不静默滞留。 */
                uint64_t entries = 0;
                uint32_t orphans = 0;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    pf->release_active = false;
                    orphans = pf->orphan_borrowed;
                    pf->tree.pages.for_each([&](uint64_t, chunk&) {
                        ++entries;
                        return true;
                    });
                }
                panic_v2(nullptr,
                         "private_file_release invariant violated: dispose "
                         "failed rc=%d host=%p source_ino=%llu entries=%llu "
                         "orphan_borrowed=%u",
                         drc, static_cast<void*>(h),
                         static_cast<unsigned long long>(
                             src != nullptr ? src->i_ino : 0),
                         static_cast<unsigned long long>(entries),
                         static_cast<unsigned>(orphans));
            }
        }
        if (b.saw_busy) {
            uint64_t busy_off = 0;
            bool has_busy = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                pf->tree.pages.for_each([&](uint64_t off, chunk& c) {
                    if (!chunk_is_busy(c)) return true;
                    busy_off = off;
                    has_busy = true;
                    return false;
                });
            }
            if (!has_busy) continue;
            const int wr = ummu_chunk_release_wait(h, busy_off);
            if (wr < 0) {
                /* 同 dispose 失败：无法在此上下文等待/重试，归零后无主。
                 * 复位状态并带诊断 fail-fast，不静默滞留。 */
                uint64_t entries = 0;
                uint32_t orphans = 0;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    pf->release_active = false;
                    orphans = pf->orphan_borrowed;
                    pf->tree.pages.for_each([&](uint64_t, chunk&) {
                        ++entries;
                        return true;
                    });
                }
                panic_v2(nullptr,
                         "private_file_release wait failed: rc=%d host=%p "
                         "source_ino=%llu busy_off=%llu entries=%llu "
                         "orphan_borrowed=%u",
                         wr, static_cast<void*>(h),
                         static_cast<unsigned long long>(
                             src != nullptr ? src->i_ino : 0),
                         static_cast<unsigned long long>(busy_off),
                         static_cast<unsigned long long>(entries),
                         static_cast<unsigned>(orphans));
            }
            continue;
        }
        if (b.n == 0) break;
    }

    {
        spinlock_interrupt_about_guard g(h->lock);
        pf->tree.pages.clear();
    }

    /* S2/S4：反指链不在此处摘；延迟退休期间保持可见，最终 destroy 前由
     * private_file_finalize() 幂等摘除（避免 release_pending 窗口内
     * i_private_files 提前消失导致 reclaim/诊断漏看）。 */

    bool finalize = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        pf->release_active  = false;
        pf->release_pending = true;
        finalize = (pf->orphan_borrowed == 0);
    }
    if (finalize) private_file_finalize(pf);
}

int private_file_mem_wiring(content_host_t* h, uint32_t budget_pages,
                            content_mem_wiring_result* out)
{
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) return -EINVAL;
    return ummu_host_mem_wiring_common(h, budget_pages, out);
}

namespace {
const content_host_ops g_private_file_host_ops = {
    .chunk_load_or_found = private_file_chunk_load_or_found,
    .release             = private_file_release,
    .range_ok            = private_file_range_ok,
    .range_page_ok       = nullptr,   /* D1/R-01：private_file 仍走 window_size */
    .chunk_lookup_resident = private_file_chunk_lookup_resident,
    .chunk_load_or_found_ro = private_file_chunk_load_or_found_ro,
    .retire_borrowed        = private_file_retire_borrowed,
    .chunk_cow_break        = private_file_chunk_cow_break,
    .borrow_map_commit      = private_file_borrow_map_commit,
    .mem_wiring             = private_file_mem_wiring,
    .borrowed_pending_find_locked  = pf_pending_find_locked,
    .borrowed_pending_claim_locked = pf_pending_claim_locked,
};
} // namespace

const content_host_ops* vfs_private_file_host_ops()
{
    return &g_private_file_host_ops;
}

/* ── 创建工厂 ── */
int vfs_private_file_create(inode_t* src, const private_file_window& win,
                            private_file_mode_t mode, content_host_t** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (src == nullptr) return -EINVAL;
    if (mode != PRIVATE_FILE_ELF_TAIL && mode != PRIVATE_FILE_USER_MAP) {
        return -EINVAL;
    }
    if (win.window_bytes == 0 || (win.window_bytes & kPageMask) != 0) {
        return -EINVAL;
    }
    if ((win.source_off & kPageMask) != 0) return -EINVAL;
    if (win.file_bytes > win.window_bytes) return -EINVAL;
    if (win.source_off > ~0ull - win.file_bytes) return -EINVAL;

    /* i_size 快照（i_lock）；不在持 host.lock 时读取。
     * D7/R-02：USER_MAP 且 file_bytes == 0（空文件 / offset >= i_size 的
     * 越 EOF 映射）允许 source_off 超过当前 i_size，仍已校验对齐/无溢出；
     * 越 EOF 页由 chunk_load_or_found 在缺页时拒绝并走 kill 口径。
     * ELF_TAIL 与 file_bytes>0 保持既有「source_off+file_bytes <= i_size」约束。 */
    if (!(mode == PRIVATE_FILE_USER_MAP && win.file_bytes == 0)) {
        uint64_t src_size = 0;
        {
            spinlock_interrupt_about_guard g(src->i_lock);
            src_size = src->i_size;
        }
        if (win.source_off > src_size ||
            win.file_bytes > src_size - win.source_off) {
            return -EINVAL;
        }
    }

    vfs_inode_get(src);
    private_file_t* pf = new private_file_t{};
    if (pf == nullptr) {
        vfs_inode_put(src);
        return -ENOMEM;
    }

    pf->host.refcount    = &pf->own_refcount;  /* 绑定到自身真实计数器 */
    pf->own_refcount     = 1;                 /* 创建引用 */
    pf->host.window_size = win.window_bytes;
    pf->host.klass       = CONTENT_PRIVATE_FILE;
    pf->host.page_state  = page_state_t::user_anonymous;
    pf->host.ops         = vfs_private_file_host_ops();
    pf->tree.klass       = static_cast<uint8_t>(CONTENT_PRIVATE_FILE);
    pf->tree.host        = &pf->host;
    /* RAM 背衬（私有写段/owned 页）→ swapout；publish 前定值。 */
    pf->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;
    pf->source_inode     = src;
    pf->source_off       = win.source_off;
    pf->file_bytes       = win.file_bytes;
    pf->mode             = mode;

    if (!ummu_content_tree_publish(&pf->tree)) {
        pf->source_inode = nullptr;
        delete pf;
        vfs_inode_put(src);
        return -ENOMEM;
    }

    bool linked = false;
    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        linked = src->i_private_files.push_back(*pf);
    }
    if (!linked) {
        ummu_content_tree_unpublish(&pf->tree);
        pf->source_inode = nullptr;
        delete pf;
        vfs_inode_put(src);
        return -ENOMEM;
    }

    *out = &pf->host;
    return 0;
}
