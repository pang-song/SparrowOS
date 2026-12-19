/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file.cpp — private_file_t 懒播种宿主实现（H-4 / §5.3）
 *
 * 职责（全部在 VFS 侧，不依赖 tmpfs 私有结构）：
 *   · vfs_private_file_create：参数/i_size 校验、vfs_inode_get 源 inode、
 *     真构造 private_file_t、填 klass/ops/tree 并发 publish；不分配 chunk/frame、
 *     不读内容；失败成对回滚（put 源引用 + delete）。
 *   · chunk_load_or_found：get-or-fill + pin；
 *       - host.lock 内查 tree.pages 快路径：RESIDENT → pin++ 返回；
 *         非驻留（SWAPPED/FAULTING/SWAP_IN）→ PAGE_NOT_BACKED（TODO H-6）；
 *       - 未命中：锁外分配 1 页（order=0，user_anonymous，exact）并清零整页；
 *         file_bytes > off 时经 vfs_inode_read_kernel 从源 inode 读入
 *         min(4K, file_bytes - off) 字节（C9：不分配源页、不回填源页缓存，
 *         D13），其余页尾保持 0（不泄漏源文件后续字节）；
 *       - chunk 记录在锁外 new，锁内二次检查后插入并 pin_count=1；竞争输掉
 *         则回收本地帧/记录并 pin 胜者；插入失败成对回收。
 *   · release：由 ummu 在 host.lock 释放后调用；批量摘 chunk（锁内收集/摘除
 *     → 锁外按 state 回收帧并 delete）→ pages.clear → unpublish → put 源 inode
 *     → delete。非驻留当前留 TODO(H-6: swap-release)，不把槽编码当物理帧 free。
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
    ummu_content_tree_unpublish(&pf->tree);
    pf->source_inode = nullptr;
    if (src != nullptr) vfs_inode_put(src);
    delete pf;
}

struct pf_release_batch {
    chunk* chunks[kReleaseBatch];
    uint64_t keys[kReleaseBatch];
    chunk* borrow_now[kReleaseBatch];
    chunk* free_now[kReleaseBatch];
    chunk* plain_now[kReleaseBatch];
    unsigned n = 0, bn = 0, fn = 0, pn = 0;
};

/* 锁内收集 + erase（for_each 期间禁止 erase）并按 state 分类到本批。 */
void pf_release_detach_batch_locked(private_file_t* pf, pf_release_batch* b)
{
    spinlock_interrupt_about_guard g(pf->host.lock);
    pf->tree.pages.for_each([&](uint64_t key, chunk& c) {
        b->keys[b->n] = key;
        b->chunks[b->n++] = &c;
        return b->n < kReleaseBatch;
    });
    for (unsigned i = 0; i < b->n; ++i) {
        chunk* c = pf->tree.pages.erase(b->keys[i]);
        b->chunks[i] = c;
        if (c == nullptr) continue;
        if (c->state() == ummu::chunk_state::borrowed) {
            c->add_flag(ummu::chunk_flags::kDetached);
            if (c->pin_count == 0 && c->map_count == 0) {
                b->borrow_now[b->bn++] = c;
            } else {
                /* 在途 pin / 残留 PTE：保留源 borrow_count，等归零回调。 */
                ++pf->orphan_borrowed;
            }
        } else if (c->state() == ummu::chunk_state::resident &&
                   c->real_address != 0) {
            b->free_now[b->fn++] = c;
        } else {
            b->plain_now[b->pn++] = c;
        }
    }
}

/* 锁外归还 borrow / 释放帧 / delete；不反向重入 private.host.lock。 */
void pf_release_dispose_batch(inode_t* src, pf_release_batch* b)
{
    if (b->bn > 0) {
        if (src != nullptr) {
            spinlock_interrupt_about_guard sg(src->host.lock);
            for (unsigned i = 0; i < b->bn; ++i) {
                chunk* bsrc = chunk_borrow_source(*b->borrow_now[i]);
                if (bsrc != nullptr && bsrc->borrow_count > 0) {
                    --bsrc->borrow_count;
                }
            }
        }
        for (unsigned i = 0; i < b->bn; ++i) delete b->borrow_now[i];
    }
    for (unsigned i = 0; i < b->fn; ++i) {
        chunk* c = b->free_now[i];
        (void)FreePagesAllocator::free(
            c->real_address, kPageSize << c->order(), /*exact=*/true);
        delete c;
    }
    for (unsigned i = 0; i < b->pn; ++i) {
        /* TODO(H-6: swap-release): SWAPPED/SWAP_IN → 还 swap 槽
         * （SWAP_IN 先等落地）；FAULTING/SWAPOUT → 等在途操作后再
         * 回收。绝不能把槽编码当物理帧 free。 */
        delete b->plain_now[i];
    }
}

/* ── release：host.refcount 归零时由 ummu 在 host.lock 释放后调用 ──
 * 顺序：批量摘 chunk（锁内收集/摘除）→ 锁外按 state 回收帧并 delete →
 * pages.clear → 摘反指链 → unpublish → vfs_inode_put(source_inode) → delete。
 * S4：BORROWED 别名若有在途 pin_count>0，不立即归还源 borrow_count、不
 * delete 该别名；记入 orphan_borrowed 并延迟最终销毁（release_pending），
 * 由最后一个 pin 归零时的 ummu_chunk_put → retire_borrowed 回调收尾。
 * 不反向重入 host.lock；resolve 非驻留只留 TODO(H-6)，不误 free 槽编码。 */
void private_file_release(content_host_t* h)
{
    if (h == nullptr) return;
    private_file_t* pf = host_as_private_file(h);

    /* 契约防御：归零后调用才允许释放；refcount/rmap 非空属调用方违约，
     * 不 delete 对象（与 pure_mem_release 口径一致）。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (pf->host.refcount != 0 || !pf->host.rmap.empty()) return;
        pf->release_active = true;
    }

    inode_t* src = pf->source_inode;

    /* 分批摘除：锁内收集 + erase（for_each 期间禁止 erase），锁外 free/delete。 */
    for (;;) {
        pf_release_batch b{};
        pf_release_detach_batch_locked(pf, &b);
        if (b.n == 0) break;
        pf_release_dispose_batch(src, &b);
    }

    {
        spinlock_interrupt_about_guard g(h->lock);
        pf->tree.pages.clear();
    }

    /* S2：release 在 put 源 inode / delete pf 之前幂等摘反指链。 */
    private_file_unlink_source_chain(pf);

    bool finalize = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        pf->release_active  = false;
        pf->release_pending = true;
        finalize = (pf->orphan_borrowed == 0);
    }
    if (finalize) private_file_finalize(pf);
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
};
} // namespace

const content_host_ops* vfs_private_file_host_ops()
{
    return &g_private_file_host_ops;
}

/* ── 创建工厂 ── */
int vfs_private_file_create(inode_t* src, uint64_t source_off,
                            uint64_t file_bytes,
                            uint64_t window_bytes,
                            private_file_mode_t mode, content_host_t** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (src == nullptr) return -EINVAL;
    if (mode != PRIVATE_FILE_ELF_TAIL && mode != PRIVATE_FILE_USER_MAP) {
        return -EINVAL;
    }
    if (window_bytes == 0 || (window_bytes & kPageMask) != 0) return -EINVAL;
    if ((source_off & kPageMask) != 0) return -EINVAL;
    if (file_bytes > window_bytes) return -EINVAL;
    if (source_off > ~0ull - file_bytes) return -EINVAL;

    /* i_size 快照（i_lock）；不在持 host.lock 时读取。
     * D7/R-02：USER_MAP 且 file_bytes == 0（空文件 / offset >= i_size 的
     * 越 EOF 映射）允许 source_off 超过当前 i_size，仍已校验对齐/无溢出；
     * 越 EOF 页由 chunk_load_or_found 在缺页时拒绝并走 kill 口径。
     * ELF_TAIL 与 file_bytes>0 保持既有「source_off+file_bytes <= i_size」约束。 */
    if (!(mode == PRIVATE_FILE_USER_MAP && file_bytes == 0)) {
        uint64_t src_size = 0;
        {
            spinlock_interrupt_about_guard g(src->i_lock);
            src_size = src->i_size;
        }
        if (source_off > src_size || file_bytes > src_size - source_off) {
            return -EINVAL;
        }
    }

    vfs_inode_get(src);
    private_file_t* pf = new private_file_t{};
    if (pf == nullptr) {
        vfs_inode_put(src);
        return -ENOMEM;
    }

    pf->host.refcount    = 1;                 /* 创建引用 */
    pf->host.window_size = window_bytes;
    pf->host.klass       = CONTENT_PRIVATE_FILE;
    pf->host.ops         = vfs_private_file_host_ops();
    pf->tree.klass       = static_cast<uint8_t>(CONTENT_PRIVATE_FILE);
    pf->tree.host        = &pf->host;
    pf->source_inode     = src;
    pf->source_off       = source_off;
    pf->file_bytes       = file_bytes;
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
