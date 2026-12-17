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
#include "ummu/chunk.h"                 /* chunk / ummu::chunk_state */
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

inline uint64_t align_down_page(uint64_t v)
{
    return v & ~kPageMask;
}

inline uint64_t align_up_page_sat(uint64_t v)
{
    if (v > UINT64_MAX - kPageMask) return UINT64_MAX;
    return (v + kPageMask) & ~kPageMask;
}

/* S3a：私有树里一条 chunk 记录是否可用（调用方持 private_file.host.lock）。
 * BORROWED 必须能解到仍 RESIDENT 的源 chunk，否则视为坏记录报错，绝不把
 * real_address 当 paddr 使用。 */
enum class pf_hit_t { none, resident, borrowed, bad };

pf_hit_t classify_pf_hit(const chunk* c)
{
    if (c == nullptr) return pf_hit_t::none;
    if (c->state() == ummu::chunk_state::resident) {
        return (c->real_address != 0) ? pf_hit_t::resident : pf_hit_t::bad;
    }
    if (c->state() == ummu::chunk_state::borrowed) {
        const chunk* src = chunk_borrow_source(*c);
        if (src != nullptr && src->state() == ummu::chunk_state::resident &&
            src->real_address != 0 && src->order() == 0) {
            return pf_hit_t::borrowed;
        }
        return pf_hit_t::bad;
    }
    return pf_hit_t::bad;
}

/* S3a 借用建立协议（D7 + §5.3）：
 *   i_lock(source) > source_inode.host.lock > private_file.host.lock
 * 锁外先分配 alias 记录；锁内只做 i_size 复核 / 源 chunk 查找+borrow_count++ /
 * 私有树二次查插；任一步失败逆序回滚（borrow_count-- + delete）。
 * 返回已 pin（pin_count=1）的 alias 或竞争胜者（已 pin）；不满足条件返回
 * nullptr 且 *out_fatal=false（调用方回退私有复制）；命中坏记录返回 nullptr
 * 且 *out_fatal=true。 */
chunk* private_file_borrow_alias(private_file_t* pf, uint64_t off,
                                 bool* out_fatal)
{
    *out_fatal = false;
    if (pf == nullptr || pf->source_inode == nullptr || pf->file_bytes < kPageSize ||
        off > pf->file_bytes - kPageSize) {
        return nullptr;
    }

    chunk* alias = new chunk{};
    if (alias == nullptr) return nullptr;   /* 分配失败：回退私有复制 */

    inode_t* src = pf->source_inode;
    chunk* winner = nullptr;
    bool inserted = false;
    bool fatal = false;

    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        bool eligible = false;
        if (__atomic_load_n(&src->i_borrow_hold, __ATOMIC_ACQUIRE) == 0 &&
            src->i_size >= pf->source_off &&
            src->i_size - pf->source_off >= kPageSize &&
            off <= (src->i_size - pf->source_off) - kPageSize) {
            eligible = true;
        }
        if (eligible) {
            const uint64_t src_off = pf->source_off + off;
            spinlock_interrupt_about_guard sg(src->host.lock);
            uint64_t found_off = 0;
            chunk* sc = src->tree.pages.find_with_key(src_off, &found_off);
            if (sc != nullptr && sc->state() == ummu::chunk_state::resident &&
                sc->real_address != 0 && sc->order() == 0 &&
                found_off == src_off) {
                /* 源借用引用 +1：>0 期间源帧不得迁移/回收/释放。 */
                ++sc->borrow_count;
                alias->set_state(ummu::chunk_state::borrowed);
                alias->set_order(0);
                alias->real_address =
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sc));
                alias->map_count    = 0;
                alias->pin_count    = 0;
                alias->borrow_count = 0;

                {
                    spinlock_interrupt_about_guard pg(pf->host.lock);
                    chunk* again = pf->tree.pages.find(off);
                    if (again != nullptr) {
                        const pf_hit_t hk = classify_pf_hit(again);
                        if (hk == pf_hit_t::resident ||
                            hk == pf_hit_t::borrowed) {
                            ++again->pin_count;   /* 竞争胜者：pin 它 */
                            winner = again;
                        } else {
                            fatal = true;
                        }
                    } else if (pf->tree.pages.insert(off, alias)) {
                        alias->pin_count = 1;     /* 交出引用：调用方负责 put */
                        winner = alias;
                        inserted = true;
                    }
                }

                if (!inserted) {
                    /* 逆序回滚：尚未入树 → 归还源借用引用。 */
                    if (sc->borrow_count > 0) --sc->borrow_count;
                }
            }
        }
    }

    if (inserted) return winner;
    delete alias;
    if (winner != nullptr) return winner;   /* 竞争胜者已 pin */
    if (fatal) *out_fatal = true;
    return nullptr;
}

/* S3a/S4：源 inode 失效/释放时移除私有树区间 [lo, hi) 内的 BORROWED 记录。
 * 锁序：source.host.lock > private.host.lock（先摘树/看 pin_count，再在源锁
 * 内减 borrow_count；源锁外 delete，不持锁重活）。
 * S4 延迟退休：pin_count>0 的在途别名只从树摘除，仍保留源 borrow_count
 * 引用（orphan_borrowed++）；等最后一个 ummu_chunk_put pin 归零后由
 * retire_borrowed 归还 borrow_count 并 delete，绝不在仍被 pin 时 UAF。 */
void private_file_drop_borrowed_range(private_file_t* pf, uint64_t lo,
                                      uint64_t hi)
{
    if (pf == nullptr || pf->source_inode == nullptr || lo >= hi) return;
    inode_t* src = pf->source_inode;
    constexpr unsigned kBatch = 16;

    for (;;) {
        chunk* victims[kBatch];
        uint64_t keys[kBatch];
        chunk* retired_now[kBatch];
        unsigned n = 0;
        unsigned rn = 0;
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            {
                spinlock_interrupt_about_guard pg(pf->host.lock);
                pf->tree.pages.for_each([&](uint64_t c_lo, chunk& c) {
                    if (c.state() != ummu::chunk_state::borrowed) return true;
                    const uint64_t cbytes =
                        (c.order() > 18) ? kPageSize : (kPageSize << c.order());
                    const uint64_t c_hi =
                        (c_lo > UINT64_MAX - cbytes) ? UINT64_MAX
                                                     : c_lo + cbytes;
                    const uint64_t ilo = c_lo > lo ? c_lo : lo;
                    const uint64_t ihi = c_hi < hi ? c_hi : hi;
                    if (ihi <= ilo) return true;
                    keys[n] = c_lo;
                    victims[n++] = &c;
                    return n < kBatch;
                });
                for (unsigned i = 0; i < n; ++i) {
                    chunk* c = victims[i];
                    victims[i] = pf->tree.pages.erase(keys[i]);
                    if (victims[i] == nullptr) continue;
                    /* erase 成功：标记离树不变量（同 host.lock 临界区）。 */
                    c->add_flag(ummu::chunk_flags::kDetached);
                    if (c->pin_count == 0 && c->map_count == 0) {
                        /* 无在途 pin 且无残留 PTE：可在源锁内立即归还 borrow。 */
                        chunk* bsrc = chunk_borrow_source(*c);
                        if (bsrc != nullptr && bsrc->borrow_count > 0) {
                            --bsrc->borrow_count;
                        }
                        retired_now[rn++] = c;
                    } else {
                        /* 在途 pin / 残留 PTE：保留 borrow 引用，交给归零回调。 */
                        ++pf->orphan_borrowed;
                    }
                }
            }
        }
        if (n == 0) break;
        /* 源锁已释放：只 delete 已归还引用的记录（BORROWED 不拥有物理帧）。 */
        for (unsigned i = 0; i < rn; ++i) delete retired_now[i];
    }
}

/* S3a：读路径公共实现。allow_borrow=true 时在 miss 且满足整页条件时尝试
 * 建立 BORROWED alias；否则保持原 vfs_inode_read_kernel 私有复制路径。 */
chunk* private_file_load_impl(content_host_t* h, uint64_t off,
                              KURD_t* out_kurd, bool allow_borrow)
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

    /* 1) host.lock 内查树快路径（RESIDENT 或仍有效的 BORROWED）。 */
    chunk* hit_chunk = nullptr;
    bool saw_nonresident = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        const pf_hit_t hk = classify_pf_hit(pf->tree.pages.find(off));
        if (hk == pf_hit_t::resident || hk == pf_hit_t::borrowed) {
            chunk* hit = pf->tree.pages.find(off);
            ++hit->pin_count;   /* 交出引用：调用方负责 put */
            hit_chunk = hit;
        } else if (hk == pf_hit_t::bad) {
            /* 包含 BORROWED 但源已非 RESIDENT：按坏 chunk 报错，不读旧源帧。 */
            saw_nonresident = true;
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

    /* 1b) R-02 EOF 判定（与原逻辑一致）。 */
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

    /* 1c) S3a：只读路径、整页落在 file_bytes 内时尝试借用源 inode 现成
     * RESIDENT order=0 页；非驻留/partial/ELF 尾页/竞争失败回退私有复制。
     * 绝不为了借用分配/回填源 inode 页。 */
    if (allow_borrow && pf->file_bytes >= kPageSize &&
        off <= pf->file_bytes - kPageSize) {
        bool fatal = false;
        chunk* b = private_file_borrow_alias(pf, off, &fatal);
        if (b != nullptr) {
            *out_kurd = ummu_fetch_page_success();
            return b;
        }
        if (fatal) {
            *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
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

    /* 3) 锁外从源 inode 懒播种 [0, n)。 */
    if (seed_bytes > off) {
        uint64_t n = seed_bytes - off;
        if (n > kPageSize) n = kPageSize;

        uint8_t* dst = static_cast<uint8_t*>(kva);
        uint64_t got = 0;
        while (got < n) {
            const uint64_t src_off = pf->source_off + off + got;
            const int64_t r = vfs_inode_read_kernel(
                pf->source_inode, src_off, dst + got, n - got);
            if (r < 0) {
                free_frame(pa);
                *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                return nullptr;
            }
            uint64_t take = static_cast<uint64_t>(r);
            if (take > n - got) take = n - got;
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
    nc->real_address  = pa;
    nc->set_order(0);
    nc->set_state(ummu::chunk_state::resident);

    /* 5) host.lock 内二次检查并插入（只查/插/pin）。 */
    enum class ins_t { inserted, present, nonresident, failed };
    ins_t what = ins_t::failed;
    chunk* winner = nullptr;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* again = pf->tree.pages.find(off);
        if (again != nullptr) {
            if (again->state() == ummu::chunk_state::resident &&
                again->real_address != 0) {
                ++again->pin_count;
                winner = again;
                what = ins_t::present;
            } else if (again->state() == ummu::chunk_state::borrowed &&
                       classify_pf_hit(again) == pf_hit_t::borrowed) {
                ++again->pin_count;
                winner = again;
                what = ins_t::present;
            } else {
                what = ins_t::nonresident;
            }
        } else if (pf->tree.pages.insert(off, nc)) {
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

} // namespace

/* ── 窗口范围校验：溢出安全地判断 [off, off+len) ⊆ [0, window_size] ── */
bool private_file_range_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr) return false;
    return off <= h->window_size && len <= h->window_size - off;
}

/* ── 懒播种 chunk_load_or_found（§5.3 / §5.1）──
 * 旧路径（可写 VMA / 通用）：不创建 BORROWED alias，保持原私有复制；
 * 但命中原有 BORROWED alias 时须验证源仍 RESIDENT 再 pin。
 * 成功返回已 pin 的 chunk，*out_kurd = FETCH_PAGE success；
 * 失败返回 nullptr 并写错误 KURD，不产生 pin。 */
chunk* private_file_chunk_load_or_found(content_host_t* h, uint64_t off,
                                        KURD_t* out_kurd)
{
    return private_file_load_impl(h, off, out_kurd, /*allow_borrow=*/false);
}

/* ── S3a：只读路径加载（可选 ops 槽）──
 * 满足整页且源 RESIDENT order=0 时可建 BORROWED alias；否则回退私有复制。 */
chunk* private_file_chunk_load_or_found_ro(content_host_t* h, uint64_t off,
                                           KURD_t* out_kurd)
{
    return private_file_load_impl(h, off, out_kurd, /*allow_borrow=*/true);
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
    if (hit != nullptr && hit->state() == ummu::chunk_state::resident &&
        hit->real_address != 0) {
        ++hit->pin_count;
        *out_kurd = ummu_fetch_page_success();
        return hit;
    }
    *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    return nullptr;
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
static void private_file_finalize(private_file_t* pf)
{
    if (pf == nullptr) return;
    inode_t* src = pf->source_inode;
    ummu_content_tree_unpublish(&pf->tree);
    pf->source_inode = nullptr;
    if (src != nullptr) vfs_inode_put(src);
    delete pf;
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
        chunk* batch[kReleaseBatch];
        uint64_t batch_keys[kReleaseBatch];
        chunk* borrow_now[kReleaseBatch];
        chunk* free_now[kReleaseBatch];
        chunk* plain_now[kReleaseBatch];
        unsigned n = 0, bn = 0, fn = 0, pn = 0;
        {
            spinlock_interrupt_about_guard g(h->lock);
            pf->tree.pages.for_each([&](uint64_t key, chunk& c) {
                batch_keys[n] = key;
                batch[n++] = &c;
                return n < kReleaseBatch;
            });
            for (unsigned i = 0; i < n; ++i) {
                chunk* c = pf->tree.pages.erase(batch_keys[i]);
                batch[i] = c;
                if (c == nullptr) continue;
                if (c->state() == ummu::chunk_state::borrowed) {
                    c->add_flag(ummu::chunk_flags::kDetached);
                    if (c->pin_count == 0 && c->map_count == 0) {
                        borrow_now[bn++] = c;
                    } else {
                        /* 在途 pin / 残留 PTE：保留源 borrow_count，等归零回调。 */
                        ++pf->orphan_borrowed;
                    }
                } else if (c->state() == ummu::chunk_state::resident &&
                           c->real_address != 0) {
                    free_now[fn++] = c;
                } else {
                    plain_now[pn++] = c;
                }
            }
        }
        if (n == 0) break;
        if (bn > 0) {
            if (src != nullptr) {
                spinlock_interrupt_about_guard sg(src->host.lock);
                for (unsigned i = 0; i < bn; ++i) {
                    chunk* bsrc = chunk_borrow_source(*borrow_now[i]);
                    if (bsrc != nullptr && bsrc->borrow_count > 0) {
                        --bsrc->borrow_count;
                    }
                }
            }
            for (unsigned i = 0; i < bn; ++i) delete borrow_now[i];
        }
        for (unsigned i = 0; i < fn; ++i) {
            chunk* c = free_now[i];
            (void)FreePagesAllocator::free(
                c->real_address, kPageSize << c->order(), /*exact=*/true);
            delete c;
        }
        for (unsigned i = 0; i < pn; ++i) {
            /* TODO(H-6: swap-release): SWAPPED/SWAP_IN → 还 swap 槽
             * （SWAP_IN 先等落地）；FAULTING/SWAPOUT → 等在途操作后再
             * 回收。绝不能把槽编码当物理帧 free。 */
            delete plain_now[i];
        }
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

/* S3a/S4：退休（已从 private 树摘除的）BORROWED alias 回调（锁外调用）。
 * 归还源 borrow_count 并 delete 记录，绝不 free 源帧；不持 private.host.lock
 * 重入，也不在 source.host.lock 内 delete。若宿主 release 正等待在途别名
 * 归零（release_pending && !release_active），最后一个回调负责最终销毁。 */
void private_file_retire_borrowed(content_host_t* h, chunk* c)
{
    if (c == nullptr) return;
    private_file_t* pf = host_as_private_file(h);
    if (c->state() == ummu::chunk_state::borrowed) {
        chunk* bsrc = chunk_borrow_source(*c);
        if (pf != nullptr && pf->source_inode != nullptr &&
            bsrc != nullptr) {
            spinlock_interrupt_about_guard sg(pf->source_inode->host.lock);
            if (bsrc->borrow_count > 0) --bsrc->borrow_count;
        }
    }
    delete c;

    if (pf == nullptr) return;
    bool finalize = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (pf->orphan_borrowed > 0) --pf->orphan_borrowed;
        if (pf->release_pending && !pf->release_active &&
            pf->orphan_borrowed == 0) {
            finalize = true;
        }
    }
    if (finalize) private_file_finalize(pf);
}

/* S4 源失效竞态修复：BORROWED alias 的 PTE 映射提交门。
 * 调用前 ummu_faultin_page 已写 PTE（est.pte_new 页）；在 host.lock 内复核：
 *   · alias 仍在私有树（find(off)==c）且仍为合法 BORROWED（源 resident）；
 *   · 源 inode 借闸 i_borrow_hold == 0（punch/truncate 失效窗口外）。
 * 两者都满足才提交 map_count += pte_new、pin--；否则不改账、不消费 pin，
 * 调用方撤销 PTE 后 ummu_chunk_put(...,0) 并重试补页。atomic acquire 读
 * i_borrow_hold 与 inode_borrow_gate 的 acq_rel 写配对。 */
bool private_file_borrow_map_commit(content_host_t* h, chunk* c,
                                    uint64_t pte_new)
{
    if (h == nullptr || c == nullptr) return false;
    private_file_t* pf = host_as_private_file(h);
    spinlock_interrupt_about_guard g(h->lock);
    if (c->state() != ummu::chunk_state::borrowed) return false;
    if (c->has_flag(ummu::chunk_flags::kDetached)) return false;
    if (classify_pf_hit(c) != pf_hit_t::borrowed) return false;
    inode_t* src = pf->source_inode;
    if (src == nullptr ||
        __atomic_load_n(&src->i_borrow_hold, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    chunk_map_count_add(c, pte_new);
    if (c->pin_count > 0) --c->pin_count;
    return true;
}

/* ── S3b：MAP_PRIVATE 写时 CoW（chunk_cow_break）──
 *
 * 语义（draft §2.2/§3.3.4/§4.3/§5.3d）：
 *   · 快路径（private.host.lock）：命中 owned RESIDENT → pin++ 返回；
 *     命中损坏/非驻留记录 → PAGE_NOT_BACKED；命中 BORROWED → 锁外分配复制；
 *   · 无 alias（P=0,W=1 直写或并发删除比赛）→ 直接私有播种新 owned 页；
 *   · 分配/清零/源 paddr 拷贝或 vfs_inode_read_kernel 全在锁外；源 resident
 *     chunk 在复制窗口内用临时 pin_count++ + 既有 alias borrow 引用保活；
 *   · 提交（i_lock(source) > source.host.lock > private.host.lock）复核 off
 *     仍是同一 alias → erase alias / insert owned / pin=1 / 源 borrow_count--；
 *     竞争变 owned → pin 胜者返回并释放本地帧；失败成对回滚不泄漏；
 *   · 返回的 owned chunk 已 pin=1；BORROWED 记录锁外 delete（不 FPA free
 *     源帧），源临时 pin 放锁后归还。 */
chunk* private_file_chunk_cow_break(content_host_t* h, uint64_t off,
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
    inode_t* src = pf->source_inode;
    if (src == nullptr) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
        return nullptr;
    }

    /* 0) 快路径：owned 命中直接 pin 返回（再次写不重复 CoW/不分配）。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* cur = pf->tree.pages.find(off);
        if (cur != nullptr) {
            if (cur->state() == ummu::chunk_state::resident && cur->real_address != 0) {
                ++cur->pin_count;
                *out_kurd = ummu_fetch_page_success();
                return cur;
            }
            if (cur->state() == ummu::chunk_state::borrowed) {
                if (classify_pf_hit(cur) == pf_hit_t::bad) {
                    *out_kurd =
                        ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                    return nullptr;
                }
            } else {
                *out_kurd =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                return nullptr;
            }
        }
    }

    /* 1) 快照源 EOF/可读字节上限（i_lock 短持；不持任何 host.lock）。 */
    uint64_t src_size = 0;
    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        src_size = src->i_size;
    }
    uint64_t seed_bytes = pf->file_bytes;
    if (pf->mode == PRIVATE_FILE_USER_MAP) {
        const uint64_t avail =
            (src_size > pf->source_off) ? (src_size - pf->source_off) : 0;
        if (seed_bytes > avail) seed_bytes = avail;
    }

    /* 2) 锁内复核 alias 并取源临时 pin（锁序 source.host.lock >
     *    private.host.lock；源指针受 alias borrow_count 保护）。 */
    chunk* alias = nullptr;
    chunk* sc_pinned = nullptr;
    {
        spinlock_interrupt_about_guard sg(src->host.lock);
        spinlock_interrupt_about_guard pg(h->lock);
        chunk* cur = pf->tree.pages.find(off);
        if (cur != nullptr) {
            if (cur->state() == ummu::chunk_state::resident && cur->real_address != 0) {
                ++cur->pin_count;
                *out_kurd = ummu_fetch_page_success();
                return cur;
            }
            if (cur->state() != ummu::chunk_state::borrowed) {
                *out_kurd =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                return nullptr;
            }
            chunk* bsrc = chunk_borrow_source(*cur);
            if (bsrc == nullptr || bsrc->state() != ummu::chunk_state::resident ||
                bsrc->real_address == 0 || bsrc->order() != 0) {
                *out_kurd =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                return nullptr;
            }
            alias = cur;
            sc_pinned = bsrc;
            ++sc_pinned->pin_count;   /* 复制窗口保活（放锁后配对归还） */
        }
    }

    /* 无 alias 的写 fault（P=0,W=1）走 EOF 校验；已有 alias 则不重复判 EOF
     * （D4：已建立的借用页即便与源 truncate 竞争也允许落成 owned 保留）。 */
    if (alias == nullptr && pf->mode == PRIVATE_FILE_USER_MAP) {
        if (off >= align_up_page_sat(seed_bytes)) {
            *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
            return nullptr;
        }
    }

    auto release_sc = [&]() {
        if (sc_pinned != nullptr) {
            spinlock_interrupt_about_guard sg(src->host.lock);
            if (sc_pinned->pin_count > 0) --sc_pinned->pin_count;
            sc_pinned = nullptr;
        }
    };

    /* 3) 锁外分配 order=0 user_anonymous 帧并整页清零。 */
    KURD_t alloc_kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, alloc_kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        alloc_kurd.result != result_code::SUCCESS) {
        release_sc();
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    void* kva = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(kva, 0, kPageSize);

    /* 4) 锁外复制内容；页尾保持 0。 */
    if (alias != nullptr) {
        /* 借用 alias 场景：源 chunk 已临时 pin，按 file_bytes 上限复制。 */
        uint64_t cap = (pf->file_bytes > off) ? (pf->file_bytes - off) : 0;
        if (cap > kPageSize) cap = kPageSize;
        if (cap > 0) {
            const void* src_va = reinterpret_cast<const void*>(
                static_cast<uintptr_t>(PHYACC_VA(sc_pinned->real_address)));
            __builtin_memcpy(kva, src_va, cap);
        }
    } else if (seed_bytes > off) {
        uint64_t n = seed_bytes - off;
        if (n > kPageSize) n = kPageSize;
        if (n > 0) {
            /* 优先从源 resident paddr 复制（临时 pin）；否则 read_kernel 兜底。 */
            chunk* src_chunk = nullptr;
            uint64_t spaddr = 0;
            const uint64_t src_off = pf->source_off + off;
            {
                spinlock_interrupt_about_guard sg(src->host.lock);
                uint64_t found_off = 0;
                chunk* sc = src->tree.pages.find_with_key(src_off, &found_off);
                if (sc != nullptr && sc->state() == ummu::chunk_state::resident &&
                    sc->real_address != 0 && sc->order() == 0 &&
                    found_off == src_off) {
                    ++sc->pin_count;
                    src_chunk = sc;
                    spaddr = sc->real_address;
                }
            }
            if (src_chunk != nullptr) {
                const void* src_va = reinterpret_cast<const void*>(
                    static_cast<uintptr_t>(PHYACC_VA(spaddr)));
                __builtin_memcpy(kva, src_va, n);
                spinlock_interrupt_about_guard sg(src->host.lock);
                if (src_chunk->pin_count > 0) --src_chunk->pin_count;
            } else {
                uint8_t* dst = static_cast<uint8_t*>(kva);
                uint64_t got = 0;
                while (got < n) {
                    const uint64_t s_off = pf->source_off + off + got;
                    const int64_t r =
                        vfs_inode_read_kernel(src, s_off, dst + got, n - got);
                    if (r < 0) {
                        free_frame(pa);
                        release_sc();
                        *out_kurd =
                            ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
                        return nullptr;
                    }
                    uint64_t take = static_cast<uint64_t>(r);
                    if (take > n - got) take = n - got;
                    if (take == 0) break;
                    got += take;
                }
            }
        }
    }

    /* 5) 锁外构造新 owned chunk 记录（失败成对还帧）。 */
    chunk* nc = new chunk{};
    if (nc == nullptr) {
        free_frame(pa);
        release_sc();
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
        return nullptr;
    }
    nc->real_address = pa;
    nc->set_order(0);
    nc->set_state(ummu::chunk_state::resident);

    /* 6) 提交：i_lock(source) > source.host.lock > private.host.lock。 */
    chunk* retired_alias = nullptr;
    chunk* winner = nullptr;
    bool committed = false;
    KURD_t commit_err{};
    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        spinlock_interrupt_about_guard sg(src->host.lock);
        spinlock_interrupt_about_guard pg(h->lock);
        chunk* cur = pf->tree.pages.find(off);
        /* S4：已摘除的 BORROWED alias 若仍有在途 pin，保留源 borrow_count
         * 与记录直到 ummu_chunk_put 归零回调；pin==0 才立刻归还/锁外 delete。 */
        auto retire_detached_alias_locked = [&](chunk* c) {
            c->add_flag(ummu::chunk_flags::kDetached);
            chunk* bsrc = chunk_borrow_source(*c);
            if (c->pin_count == 0) {
                if (bsrc != nullptr && bsrc->borrow_count > 0) {
                    --bsrc->borrow_count;
                }
                retired_alias = c;
            } else {
                ++pf->orphan_borrowed;
            }
        };

        if (cur == alias && alias != nullptr &&
            cur->state() == ummu::chunk_state::borrowed) {
            /* 复核仍是同一 alias：erase → insert → pin=1 → 源 borrow--。 */
            pf->tree.pages.erase(off);
            if (pf->tree.pages.insert(off, nc)) {
                nc->pin_count = 1;
                retire_detached_alias_locked(cur);
                winner = nc;
                committed = true;
            } else {
                /* insert 失败：恢复原 alias 记录（不置 kDetached），不归还 borrow_count。 */
                (void)pf->tree.pages.insert(off, cur);
                commit_err =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
            }
        } else if (cur == nullptr) {
            /* alias 已被并发失效/摘除或本来就未命中：复核当前 EOF 后插入。
             * 若 alias 曾存在但已被摘，不能解引用/delete 旧 alias 指针。 */
            bool eof_ok = true;
            if (pf->mode == PRIVATE_FILE_USER_MAP) {
                const uint64_t avail =
                    (src->i_size > pf->source_off)
                        ? (src->i_size - pf->source_off)
                        : 0;
                uint64_t eff = pf->file_bytes;
                if (eff > avail) eff = avail;
                if (off >= align_up_page_sat(eff)) eof_ok = false;
            }
            if (!eof_ok) {
                commit_err = ummu_fetch_page_error(UMMU_FETCH_PAGE_BAD_OFFSET);
            } else if (pf->tree.pages.insert(off, nc)) {
                nc->pin_count = 1;
                winner = nc;
                committed = true;
            } else {
                commit_err =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
            }
        } else if (cur->state() == ummu::chunk_state::resident &&
                   cur->real_address != 0) {
            /* 竞争变 owned：复用胜者（pin 它），本地帧/记录下面回收。 */
            ++cur->pin_count;
            winner = cur;
        } else if (cur->state() == ummu::chunk_state::borrowed) {
            /* 竞争出现另一个合法 alias：直接替换它（归还其 borrow_count）。 */
            chunk* bsrc = chunk_borrow_source(*cur);
            if (bsrc != nullptr && bsrc->state() == ummu::chunk_state::resident &&
                bsrc->real_address != 0 && bsrc->order() == 0) {
                pf->tree.pages.erase(off);
                if (pf->tree.pages.insert(off, nc)) {
                    nc->pin_count = 1;
                    retire_detached_alias_locked(cur);
                    winner = nc;
                    committed = true;
                } else {
                    (void)pf->tree.pages.insert(off, cur);
                    commit_err =
                        ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
                }
            } else {
                commit_err =
                    ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
            }
        } else {
            commit_err = ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
        }
    }

    /* 锁外 delete 已摘 alias（BORROWED 不拥有帧，绝不 FPA free 源帧）。 */
    if (retired_alias != nullptr) delete retired_alias;
    release_sc();

    if (committed) {
        *out_kurd = ummu_fetch_page_success();
        return winner;
    }
    if (winner != nullptr) {
        /* 竞争胜者已 pin；回收本地记录与帧。 */
        delete nc;
        free_frame(pa);
        *out_kurd = ummu_fetch_page_success();
        return winner;
    }
    delete nc;
    free_frame(pa);
    *out_kurd = error_kurd(commit_err)
                    ? commit_err
                    : ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
    return nullptr;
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
 * S3a：区间平移/夹取并按页保守对齐后，调用
 * ummu_host_unmap_range_filtered(BORROWED) 撤借用 PTE；成功才删除
 * BORROWED alias 并归还源 borrow_count；owned 私有页保留不动（D4）。 */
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
    bool saw_error = false;
    KURD_t first_err{};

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

            /* S3a：按页保守对齐（punch 字节区间相交页都撤借）。 */
            uint64_t lo_a = align_down_page(pf_lo);
            uint64_t hi_a = align_up_page_sat(pf_hi);
            if (hi_a > pf->host.window_size) hi_a = pf->host.window_size;
            if (lo_a >= hi_a) continue;

            /* 只撤 BORROWED alias 的 PTE（保留 owned 私有页 PTE，D4）。
             * 失败时保留 alias 记录与源借用引用，返回错误让调用方在释放
             * 源帧之前中止（禁止先 free 后报错）。 */
            ummu_unmap_result ur{};
            KURD_t uk = ummu_host_unmap_range_filtered(
                &pf->host, lo_a, hi_a, UMMU_UNMAP_BORROWED, &ur);
            if (error_kurd(uk)) {
                if (!saw_error) {
                    saw_error = true;
                    first_err = uk;
                }
                continue;
            }
            private_file_drop_borrowed_range(pf, lo_a, hi_a);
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

    return saw_error ? first_err : ummu_fetch_page_success();
}

/* ── S3a：MAP_PRIVATE 只读提前罩 ──
 * 扫描源 inode 在 pf 窗口内现成 RESIDENT order=0 且整页有效的 chunk，
 * 在 pf 树里建立 BORROWED alias 并映射只读 PTE。非驻留/partial/越 EOF 页
 * 跳过留给 #PF 懒路径；不分配/不读盘源页；单页失败 best-effort 跳过。
 * 锁纪律：扫描 helper 锁内只快照+pin；借用协议在 helper 内按
 * i_lock > source.host.lock > private.host.lock；ummu_chunk_map 在锁外调
 * AS；所有 pin 都必须消费一次。调用方不得持 vm.lock / host.lock。 */
KURD_t vfs_private_premap_resident(private_file_t* pf, AddressSpace* as,
                                   uint64_t vbase, uint64_t bytes,
                                   uint64_t vend, pgaccess prot)
{
    if (pf == nullptr || as == nullptr ||
        pf->host.klass != CONTENT_PRIVATE_FILE ||
        pf->source_inode == nullptr || bytes == 0 ||
        (vbase & kPageMask) != 0 || (bytes & kPageMask) != 0 ||
        (vend & kPageMask) != 0 || vbase > vend) {
        return ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
    }

    uint64_t eff_bytes = bytes;
    if (eff_bytes > pf->host.window_size) eff_bytes = pf->host.window_size;
    if (eff_bytes > vend - vbase) eff_bytes = vend - vbase;
    if (eff_bytes < kPageSize) return ummu_fetch_page_success();

    const uint64_t full_file = pf->file_bytes & ~kPageMask;
    uint64_t hi_off = full_file < eff_bytes ? full_file : eff_bytes;
    if (hi_off < kPageSize) return ummu_fetch_page_success();

    inode_t* src = pf->source_inode;
    uint64_t src_size = 0;
    {
        spinlock_interrupt_about_guard ig(src->i_lock);
        src_size = src->i_size;
    }
    const uint64_t src_avail =
        (src_size > pf->source_off) ? (src_size - pf->source_off) : 0;
    if (hi_off > (src_avail & ~kPageMask)) hi_off = src_avail & ~kPageMask;
    if (hi_off < kPageSize) return ummu_fetch_page_success();

    const uint64_t scan_lo = pf->source_off;
    const uint64_t scan_hi = pf->source_off + hi_off;
    constexpr uint32_t kBatch = 32;
    ummu_resident_snap snaps[kBatch];
    uint64_t cursor = scan_lo;
    uint64_t last_cursor = 0;

    for (;;) {
        KURD_t sk{};
        const uint32_t n = ummu_host_scan_resident(
            &src->host, scan_lo, scan_hi, &cursor, snaps, kBatch, &sk);
        if (error_kurd(sk)) {
            return ummu_fetch_page_success();   /* best-effort */
        }
        if (n == 0) break;

        for (uint32_t i = 0; i < n; ++i) {
            chunk* sc = snaps[i].c;   /* 已 pin，本路径必须消费一次 */
            chunk* alias = nullptr;
            uint64_t pf_off = 0;
            bool eligible = false;

            if (sc != nullptr && sc->state() == ummu::chunk_state::resident &&
                sc->real_address != 0 && sc->order() == 0) {
                const uint64_t c_lo = snaps[i].off;
                const uint64_t c_hi =
                    (c_lo > UINT64_MAX - kPageSize) ? UINT64_MAX
                                                    : c_lo + kPageSize;
                if (c_lo >= scan_lo && c_hi <= scan_hi) {
                    pf_off = c_lo - pf->source_off;
                    if (pf_off <= eff_bytes - kPageSize &&
                        pf_off <= full_file - kPageSize) {
                        eligible = true;
                    }
                }
            }

            if (eligible) {
                bool fatal = false;
                alias = private_file_borrow_alias(pf, pf_off, &fatal);
                (void)fatal;   /* best-effort：失败/不可借用跳过本页 */
            }

            /* 消费源 chunk 的扫描 pin。 */
            if (sc != nullptr) ummu_chunk_put(&src->host, sc, 0);

            if (alias == nullptr) continue;

            const uint64_t phys = chunk_phys_base(*alias);
            const uint64_t va = vbase + pf_off;
            if (phys == 0 || va < vbase || va > vend ||
                vend - va < kPageSize) {
                ummu_chunk_put(&pf->host, alias, 0);
                continue;
            }
            pgaccess ro = prot;
            ro.is_writeable = 0;   /* 借用别名永远只读映射 */
            ummu_chunk_map_req req{};
            req.as        = as;
            req.host      = &pf->host;
            req.c         = alias;
            req.vbase     = va;
            req.phys_base = phys;
            req.npages    = 1;
            req.prot      = ro;
            req.host_off  = pf_off;
            ummu_chunk_map_result mr{};
            /* ummu_chunk_map 进入映射阶段后无论成败恰好消费一次 pin；单页
             * 失败只跳过该页（alias 记录保留给后续 #PF/失效回收），不使
             * 整个 mmap 失败。 */
            (void)ummu_chunk_map(&req, &mr);
        }

        if (cursor >= scan_hi) break;
        if (cursor <= last_cursor) break;   /* 防御：游标不前进则终止 */
        last_cursor = cursor;
    }

    return ummu_fetch_page_success();
}
