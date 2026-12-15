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
 * 失败 KURD（D14 测试期）：
 *   复用现有 UMMU FETCH_PAGE 类 reason（ummu_fetch_page_error），不自造新
 *   module/event/reason 拓扑；源读取负 errno 保留在注释/变量语义中。
 *   TODO(0.2 收尾: KURD 统一编排清算)：届时把源读取负 errno 正式映射为 KURD
 *   并写入日志。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete（chunk 记录） */
#include <stdint.h>

#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "vfs/inode_read.h"
#include "ummu/chunk.h"                 /* chunk / UMMU_CHUNK_RESIDENT */
#include "ummu/ensure.h"                /* ummu_host_get / ummu_host_put */
#include "ummu/ummu.h"                  /* ummu_fetch_page_* / publish */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "util/lock.h"                  /* spinlock_interrupt_about_guard */

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;
constexpr unsigned kReleaseBatch = 16;

inline private_file_t* host_as_private_file(content_host_t* h)
{
    /* private_file_t.host 是首成员（偏移 0；static_assert 兜底）。 */
    return reinterpret_cast<private_file_t*>(h);
}

void free_frame(phyaddr_t pa)
{
    if (pa == 0) return;
    (void)FreePagesAllocator::free(pa, kPageSize, /*exact=*/true);
}

} // namespace

/* ── 窗口范围校验：溢出安全地判断 [off, off+len) ⊆ [0, window_size] ── */
bool private_file_range_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr) return false;
    return off <= h->window_size && len <= h->window_size - off;
}

/* ── 懒播种 chunk_load_or_found（§5.3 / §5.1）──
 * 成功返回已 pin 的 RESIDENT chunk，*out_kurd = FETCH_PAGE success；
 * 失败返回 nullptr 并写错误 KURD，不产生 pin。 */
chunk* private_file_chunk_load_or_found(content_host_t* h, uint64_t off,
                                        KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return nullptr;
    }
    if ((off & kPageMask) != 0) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }
    if (off >= h->window_size) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    private_file_t* pf = host_as_private_file(h);

    /* 1) host.lock 内查树快路径。 */
    chunk* hit_chunk = nullptr;
    bool saw_nonresident = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* hit = pf->tree.pages.find(off);
        if (hit != nullptr) {
            if (hit->state == UMMU_CHUNK_RESIDENT && hit->real_address != 0) {
                ++hit->pin_count;   /* 交出引用：调用方负责 put */
                hit_chunk = hit;
            } else {
                /* TODO(H-6: swap-in/等待): SWAPPED / FAULTING / SWAP_IN 换入或
                 * page_wait 等待分支；当前一律报错，不把槽编码当物理地址。 */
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

    /* 1b) R-02：用户文件映射模式下，整页落在文件有效范围之外
     * （page_off >= align_up(file_bytes)）必须缺页失败，不得静默给零页。
     * 最后部分页内 [file_bytes, page_end) 的零填充仍合法；ELF_TAIL 模式
     * 保留既有 BSS/尾零整页零页语义。
     *
     * 源被 truncate 缩短时，未驻留页按「当前 i_size 与 mmap 时 file_bytes
     * 快照的较小值」判定越 EOF（访问被截页 → 缺页失败走 kill 口径）；
     * 已驻留私有页在上面快路径直接返回，不做 source→private 反查、也不
     * 回写/失效（R-02 版本边界）。源 i_size 快照在锁外取 i_lock，不持
     * host.lock。 */
    uint64_t seed_bytes = pf->file_bytes;
    if (pf->mode == PRIVATE_FILE_USER_MAP) {
        uint64_t src_size = 0;
        if (pf->source_inode != nullptr) {
            spinlock_interrupt_about_guard ig(pf->source_inode->i_lock);
            src_size = pf->source_inode->i_size;
        }
        const uint64_t avail = (src_size > pf->source_off)
                                   ? (src_size - pf->source_off)
                                   : 0;
        if (seed_bytes > avail) seed_bytes = avail;
        const uint64_t file_pages_end =
            (seed_bytes > UINT64_MAX - kPageMask)
                ? UINT64_MAX
                : ((seed_bytes + kPageMask) & ~kPageMask);
        if (off >= file_pages_end) {
            *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
            return nullptr;
        }
    }

    /* 2) 未命中：锁外分配 1 页（order=0，user_anonymous，exact）并清零整页。 */
    KURD_t alloc_kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, alloc_kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        alloc_kurd.result != result_code::SUCCESS) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    void* kva = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(kva, 0, kPageSize);   /* 帧是字节区：整页清零 */

    /* 3) 锁外从源 inode 懒播种 [0, n)：C9 两个都是（D13）——不分配源页、
     * 不回填源页缓存；源读取绝不在持 private_file.host.lock 时进行。
     * 页尾 [n, 4096) 保持 0（文件尾碎屑/BSS/页内 padding 零填充）。 */
    if (seed_bytes > off) {
        uint64_t n = seed_bytes - off;
        if (n > kPageSize) n = kPageSize;

        uint8_t* dst = static_cast<uint8_t*>(kva);
        uint64_t got = 0;
        while (got < n) {
            /* 短读循环：wrapper 不循环补读，由调用方按短读循环。返回 0
             * （EOF / 源被 truncate 缩短）时停止，剩余字节保持零填充
             * （明确零填充口径：不报错、不泄漏未初始化数据）。 */
            const uint64_t src_off = pf->source_off + off + got;
            const int64_t r = vfs_inode_read_kernel(
                pf->source_inode, src_off, dst + got, n - got);
            if (r < 0) {
                /* 原始负 errno = r。TODO(0.2 收尾: KURD 统一编排清算)：届时
                 * 把源 read_kernel 负 errno 映射成正式 KURD 并记日志；当前
                 * 测试期复用 FETCH_PAGE / PAGE_NOT_BACKED。 */
                free_frame(pa);
                *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                return nullptr;
            }
            uint64_t take = static_cast<uint64_t>(r);
            if (take > n - got) take = n - got;   /* 防御：契约保证 r <= len */
            if (take == 0) break;
            got += take;
        }
    }

    /* 4) chunk 记录在锁外构造（失败即还帧）。 */
    chunk* nc = new chunk{};
    if (nc == nullptr) {
        free_frame(pa);
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    nc->set_in_window_off(off);
    nc->real_address  = pa;
    nc->order         = 0;
    nc->state         = UMMU_CHUNK_RESIDENT;

    /* 5) host.lock 内二次检查并插入（只查/插/pin）。 */
    enum class ins_t { inserted, present, nonresident, failed };
    ins_t what = ins_t::failed;
    chunk* winner = nullptr;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* again = pf->tree.pages.find(off);
        if (again != nullptr) {
            if (again->state == UMMU_CHUNK_RESIDENT &&
                again->real_address != 0) {
                ++again->pin_count;     /* 竞争赢家：pin 它，回收本地帧 */
                winner = again;
                what = ins_t::present;
            } else {
                what = ins_t::nonresident;
            }
        } else if (pf->tree.pages.insert(nc)) {
            nc->pin_count = 1;
            winner = nc;
            what = ins_t::inserted;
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
        *out_kurd = ummu_fetch_page_success();
        return winner;
    }
    if (what == ins_t::nonresident) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    } else {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
    }
    return nullptr;
}

/* ── S1 可选查询：只查 private tree 现成 RESIDENT（不改行为 / 不建借用）──
 * 不分配、不读源 inode；洞 / 非驻留返回 nullptr + PAGE_NOT_BACKED。 */
chunk* private_file_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                         KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return nullptr;
    }
    if ((off & kPageMask) != 0 || off >= h->window_size) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }
    private_file_t* pf = host_as_private_file(h);
    spinlock_interrupt_about_guard g(h->lock);
    chunk* hit = pf->tree.pages.find(off);
    if (hit != nullptr && hit->state == UMMU_CHUNK_RESIDENT &&
        hit->real_address != 0) {
        ++hit->pin_count;
        *out_kurd = ummu_fetch_page_success();
        return hit;
    }
    *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    return nullptr;
}

/* ── release：host.refcount 归零时由 ummu 在 host.lock 释放后调用 ──
 * 顺序：批量摘 chunk（锁内收集/摘除）→ 锁外按 state 回收帧并 delete →
 * pages.clear → unpublish → vfs_inode_put(source_inode) → delete pf。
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
    }

    /* 分批摘除：锁内收集 + erase（for_each 期间禁止 erase），锁外 free/delete。 */
    for (;;) {
        chunk* batch[kReleaseBatch];
        unsigned n = 0;
        {
            spinlock_interrupt_about_guard g(h->lock);
            pf->tree.pages.for_each([&](chunk& c) {
                batch[n++] = &c;
                return n < kReleaseBatch;
            });
            for (unsigned i = 0; i < n; ++i) {
                batch[i] = pf->tree.pages.erase(batch[i]->in_window_off());
            }
        }
        if (n == 0) break;
        for (unsigned i = 0; i < n; ++i) {
            chunk* c = batch[i];
            if (c == nullptr) continue;
            if (c->state == UMMU_CHUNK_RESIDENT && c->real_address != 0) {
                (void)FreePagesAllocator::free(
                    c->real_address, kPageSize << c->order, /*exact=*/true);
            } else {
                /* TODO(H-6: swap-release): SWAPPED/SWAP_IN → 还 swap 槽
                 * （SWAP_IN 先等落地）；FAULTING/SWAPOUT → 等在途操作后再
                 * 回收。绝不能把槽编码当物理帧 free。 */
            }
            delete c;
        }
    }

    {
        spinlock_interrupt_about_guard g(h->lock);
        pf->tree.pages.clear();
    }

    /* S2：release 在 put 源 inode / delete pf 之前幂等摘反指链（i_lock 内
     * 只做链操作；未入链时 erase 返回 false 不报错）。摘链已在锁外 chunk
     * 回收之后，避免持 i_lock 调 FPA。 */
    inode_t* src = pf->source_inode;
    if (src != nullptr) {
        spinlock_interrupt_about_guard ig(src->i_lock);
        (void)src->i_private_files.erase(*pf);
    }

    ummu_content_tree_unpublish(&pf->tree);

    pf->source_inode = nullptr;
    if (src != nullptr) vfs_inode_put(src);

    delete pf;
}

namespace {
const content_host_ops g_private_file_host_ops = {
    .chunk_load_or_found = private_file_chunk_load_or_found,
    .release             = private_file_release,
    .range_ok            = private_file_range_ok,
    .range_page_ok       = nullptr,   /* D1/R-01：private_file 仍走 window_size */
    .chunk_lookup_resident = private_file_chunk_lookup_resident,
};
} // namespace

const content_host_ops* vfs_private_file_host_ops()
{
    return &g_private_file_host_ops;
}

/* ── 创建工厂 ── */
content_host_t* vfs_private_file_create(inode_t* src, uint64_t source_off,
                                        uint64_t file_bytes,
                                        uint64_t window_bytes,
                                        private_file_mode_t mode, KURD_t& kurd)
{
    auto fail = [&kurd](uint16_t reason) -> content_host_t* {
        /* TODO(0.2 收尾: KURD 统一编排清算)：当前复用测试期 UMMU FETCH_PAGE
         * 通用 reason，不自造新 module/event/reason 拓扑。 */
        kurd = ummu_fetch_page_error(reason);
        return nullptr;
    };

    if (src == nullptr) return fail(UMMU_FETCH_INVALID_PARAM);
    if (mode != PRIVATE_FILE_ELF_TAIL && mode != PRIVATE_FILE_USER_MAP) {
        return fail(UMMU_FETCH_INVALID_PARAM);
    }
    if (window_bytes == 0 || (window_bytes & kPageMask) != 0) {
        return fail(UMMU_FETCH_INVALID_PARAM);
    }
    if ((source_off & kPageMask) != 0) return fail(UMMU_FETCH_INVALID_PARAM);
    if (file_bytes > window_bytes) return fail(UMMU_FETCH_INVALID_PARAM);
    if (source_off > ~0ull - file_bytes) return fail(UMMU_FETCH_INVALID_PARAM);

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
            return fail(UMMU_FETCH_INVALID_PARAM);
        }
    }

    vfs_inode_get(src);
    private_file_t* pf = new private_file_t{};
    if (pf == nullptr) {
        vfs_inode_put(src);
        return fail(UMMU_FETCH_PAGE_ALLOC_FAILED);
    }

    /* 未发布前单写者，无需持 host.lock。klass/ops 在同一处一起设定（C10）。 */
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
        /* 发布失败：树未入存活链，成对回滚对象与源引用。 */
        pf->source_inode = nullptr;
        delete pf;
        vfs_inode_put(src);
        return fail(UMMU_FETCH_PAGE_ALLOC_FAILED);
    }

    /* S2：发布成功后持源 inode i_lock 入反指链（短临界区，只做链操作）。
     * 入链失败（不应发生：新对象 linked=false）逆序回滚：去发布 → 丢源
     * 引用 → delete，不得留半链。 */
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
        return fail(UMMU_FETCH_PAGE_ALLOC_FAILED);
    }

    kurd = ummu_fetch_page_success();
    return &pf->host;
}

/* ── S2：源 inode 失效遍历入口（骨架）──
 * 对 src->i_private_files 做安全分批快照：i_lock 内逐项 ummu_host_get 取临时
 * 引用（内部嵌套 private_file.host.lock，锁序 i_lock > private.host.lock），
 * 放锁处理，处理后 ummu_host_put。批满时保留本批最后一项的临时引用作为
 * 下一批锚点（host 存活 ⇒ 仍在链上，可安全取 next），避免漏项/悬垂指针；
 * 锁内不做 unmap/分配/睡眠。
 *
 * S2 阶段尚无 BORROWED alias 记录：区间平移/夹取后为 no-op，保留 owned
 * 私有页不动（D4）。S3a 再在此调用 ummu_host_unmap_range_filtered(BORROWED)
 * 并删 alias / 释放源 borrow_count。 */
KURD_t vfs_private_invalidate_borrowed_range(inode_t* src,
                                             uint64_t src_off_lo,
                                             uint64_t src_off_hi)
{
    if (src == nullptr) {
        return ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
    }
    if (src_off_hi <= src_off_lo) {
        return ummu_fetch_page_success();
    }

    constexpr unsigned kSnapBatch = 16;
    private_file_t* anchor = nullptr;   /* 上一批尾项；持临时 host 引用 */
    bool anchor_ref = false;

    for (;;) {
        content_host_t* snap[kSnapBatch];
        unsigned n = 0;
        bool more = false;
        bool host_get_failed = false;
        KURD_t get_err{};

        {
            spinlock_interrupt_about_guard ig(src->i_lock);
            private_file_t* it = (anchor != nullptr)
                ? src->i_private_files.next_of(*anchor)
                : src->i_private_files.front();
            while (it != nullptr && n < kSnapBatch) {
                KURD_t hk{};
                if (error_kurd(ummu_host_get(&it->host, hk))) {
                    host_get_failed = true;
                    get_err = hk;
                    break;
                }
                snap[n++] = &it->host;
                it = src->i_private_files.next_of(*it);
            }
            if (!host_get_failed) more = (it != nullptr);
        }

        /* 上批锚点的保活引用到此已可归还（新批已各自取 ref）。 */
        if (anchor_ref) {
            KURD_t pk{};
            (void)ummu_host_put(&anchor->host, pk);
            anchor = nullptr;
            anchor_ref = false;
        }

        if (host_get_failed) {
            for (unsigned i = 0; i < n; ++i) {
                KURD_t pk{};
                (void)ummu_host_put(snap[i], pk);
            }
            return get_err;
        }
        if (n == 0) break;

        for (unsigned i = 0; i < n; ++i) {
            private_file_t* pf = host_as_private_file(snap[i]);
            /* 源偏移窗口 [src_off_lo, src_off_hi) 平移为 pf 窗口区间，
             * 夹取到 [0, window_size) 且溢出安全（源尾部夹 UINT64_MAX）。 */
            if (src_off_hi <= pf->source_off) continue;
            const uint64_t pf_lo = (src_off_lo > pf->source_off)
                                       ? (src_off_lo - pf->source_off)
                                       : 0;
            const uint64_t rel_hi = src_off_hi - pf->source_off;
            const uint64_t pf_hi = (rel_hi < pf->host.window_size)
                                       ? rel_hi
                                       : pf->host.window_size;
            if (pf_lo >= pf_hi) continue;

            /* S2 骨架：无 BORROWED 记录 → no-op（不撤 owned 私有页，D4）。
             * S3a 在这里处理 [pf_lo, pf_hi) 的借用 alias。 */
            (void)pf_lo;
            (void)pf_hi;
        }

        if (!more) {
            for (unsigned i = 0; i < n; ++i) {
                KURD_t pk{};
                (void)ummu_host_put(snap[i], pk);
            }
            break;
        }
        /* 保留本批最后一项的临时引用作为下一批锚点；其余放掉。 */
        for (unsigned i = 0; i + 1 < n; ++i) {
            KURD_t pk{};
            (void)ummu_host_put(snap[i], pk);
        }
        anchor = host_as_private_file(snap[n - 1]);
        anchor_ref = true;
    }

    return ummu_fetch_page_success();
}
