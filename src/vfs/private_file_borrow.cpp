/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_borrow.cpp — private_file_t 的 BORROWED 借用与失效
 *
 * 原样搬迁自 private_file.cpp（C1 纯移动，无行为变化）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "private_file_internal.h"

using namespace private_file_detail;

namespace private_file_detail {

/* S3a：私有树里一条 chunk 记录是否可用（调用方持 private_file.host.lock）。
 * BORROWED 必须能解到仍 RESIDENT 的源 chunk，否则视为坏记录报错，绝不把
 * real_address 当 paddr 使用。 */
pf_hit_t classify_pf_hit(const chunk* c)
{
    if (c == nullptr) return pf_hit_t::none;
    if (c->state() == ummu::chunk_state::resident) {
        return (c->real_address != 0) ? pf_hit_t::resident : pf_hit_t::bad;
    }
    if (c->state() == ummu::chunk_state::borrowed) {
        const chunk* src = chunk_borrow_source(*c);
        if (src != nullptr && src->state() == ummu::chunk_state::resident &&
            src->real_address != 0 && src->order() == 0 &&
            !src->has_flag(ummu::chunk_flags::kOnDma)) {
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
                !sc->has_flag(ummu::chunk_flags::kOnDma) &&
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
int private_file_drop_borrowed_range(private_file_t* pf, uint64_t lo,
                                     uint64_t hi)
{
    if (pf == nullptr || pf->source_inode == nullptr || lo >= hi) return 0;
    inode_t* src = pf->source_inode;
    constexpr unsigned kBatch = 16;
    int err = 0;

    for (;;) {
        chunk* victims[kBatch];
        uint64_t keys[kBatch];
        chunk* retired_now[kBatch];
        unsigned n = 0;
        unsigned rn = 0;
        bool erased_any = false;
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            {
                spinlock_interrupt_about_guard pg(pf->host.lock);
                pf->tree.pages.for_each([&](uint64_t c_lo, chunk& c) {
                    if (c.state() != ummu::chunk_state::borrowed) return true;
                    /* S4 invalidate 时序：只有确认 map_count==0 的 alias 才可
                     * 摘树/置 kDetached。若 AS dying 跳过或 PTE 未实际清掉
                     * （map_count>0），保留在 pf tree 中，交给后续正常 unmap /
                     * release 处理，避免制造无法再扣 map_count 的孤儿。 */
                    if (c.map_count != 0) return true;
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
                    const bool immediate = (c->pin_count == 0 &&
                                            c->map_count == 0);
                    bool pending_added = false;
                    if (!immediate) {
                        if (!pf_pending_add_locked(pf, c)) {
                            victims[i] = nullptr;
                            err = -ENOMEM;
                            continue;   /* 留树等下次，不制造无主记录 */
                        }
                        pending_added = true;
                    }
                    victims[i] = pf->tree.pages.erase(keys[i]);
                    if (victims[i] == nullptr) {
                        if (pending_added) pf_pending_remove_locked(pf, c);
                        continue;
                    }
                    erased_any = true;
                    c = victims[i];
                    if (immediate) {
                        c->clear_flag(ummu::chunk_flags::kDetached);
                        /* 无在途 pin 且无残留 PTE：可在源锁内立即归还 borrow。 */
                        chunk* bsrc = chunk_borrow_source(*c);
                        if (bsrc != nullptr && bsrc->borrow_count > 0) {
                            --bsrc->borrow_count;
                        }
                        retired_now[rn++] = c;
                    } else {
                        /* 在途 pin / 残留 PTE：挂 pending 表，保留 borrow
                         * 引用，交给归零/扣账路径统一 claim 退休。 */
                        c->add_flag(ummu::chunk_flags::kDetached);
                        ++pf->orphan_borrowed;
                    }
                }
            }
        }
        if (n == 0) break;
        /* 源锁已释放：只 delete 已归还引用的记录（BORROWED 不拥有物理帧）。 */
        for (unsigned i = 0; i < rn; ++i) delete retired_now[i];
        /* progress 防护：本轮若 pending add 失败且没有任何 erase 进展，
         * 绝不空转 for(;;)；alias 留在树中，返回 -ENOMEM 交调用方上报。 */
        if (!erased_any) break;
    }
    return err;
}
} // namespace private_file_detail

/* S3a/S4：退休（已从 private 树摘除的）BORROWED alias 回调（锁外调用）。
 * 归还源 borrow_count 并 delete 记录，绝不 free 源帧；不持 private.host.lock
 * 重入，也不在 source.host.lock 内 delete。若宿主 release 正等待在途别名
 * 归零（release_pending && !release_active），最后一个回调负责最终销毁。 */
void private_file_retire_borrowed(content_host_t* h, chunk* c)
{
    if (c == nullptr) return;
    private_file_t* pf = host_as_private_file(h);
    /* kDetached 在私有 pending claim 路径保留到回调；direct/sweep 等非
     * pending 退休路径在调用前清掉该标志（见 ummu_proxy_sweep_holes /
     * drop/cow 立即路径）。只有 pending orphan 才允许递减 orphan_borrowed，
     * 避免 direct 退休误扣真正 pending 计数。 */
    const bool from_pending = c->has_flag(ummu::chunk_flags::kDetached);
    c->clear_flag(ummu::chunk_flags::kDetached);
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
        if (from_pending) {
            if (pf->orphan_borrowed > 0) --pf->orphan_borrowed;
        }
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
int vfs_private_invalidate_borrowed_range(inode_t* src,
                                          uint64_t src_off_lo,
                                          uint64_t src_off_hi)
{
    if (src == nullptr) return -EINVAL;
    if (src_off_hi <= src_off_lo) return 0;

    constexpr unsigned kSnapBatch = 16;
    private_file_t* anchor = nullptr;   /* 上一批尾项；持临时 host 引用 */
    bool anchor_ref = false;
    bool saw_error = false;
    int first_err = 0;

    for (;;) {
        content_host_t* snap[kSnapBatch];
        unsigned n = 0;
        bool more = false;

        {
            spinlock_interrupt_about_guard ig(src->i_lock);
            private_file_t* it = (anchor != nullptr)
                ? src->i_private_files.next_of(*anchor)
                : src->i_private_files.front();
            while (it != nullptr && n < kSnapBatch) {
                private_file_t* next = src->i_private_files.next_of(*it);
                /* release_pending 的 pf 仍在链上（finalize 才摘链），其
                 * refcount 已为 0，host_get 语义拒绝 0→1；跳过它继续处理
                 * 其它 pf，不能因一个正在收尾的宿主中止整个 invalidate。 */
                if (ummu_host_get(&it->host) == 0) {
                    snap[n++] = &it->host;
                }
                it = next;
            }
            more = (it != nullptr);
        }

        if (anchor_ref) {
            (void)ummu_host_put(&anchor->host);
            anchor = nullptr;
            anchor_ref = false;
        }

        if (n == 0) break;

        for (unsigned i = 0; i < n; ++i) {
            private_file_t* pf = host_as_private_file(snap[i]);
            if (src_off_hi <= pf->source_off) continue;
            const uint64_t pf_lo = (src_off_lo > pf->source_off)
                                       ? (src_off_lo - pf->source_off)
                                       : 0;
            const uint64_t rel_hi = src_off_hi - pf->source_off;
            const uint64_t pf_hi = (rel_hi < pf->host.window_size)
                                       ? rel_hi
                                       : pf->host.window_size;
            if (pf_lo >= pf_hi) continue;

            uint64_t lo_a = align_down_page(pf_lo);
            uint64_t hi_a = align_up_page_sat(pf_hi);
            if (hi_a > pf->host.window_size) hi_a = pf->host.window_size;
            if (lo_a >= hi_a) continue;

            ummu_unmap_result ur{};
            const int uk = ummu_host_unmap_range_filtered(
                &pf->host, lo_a, hi_a, UMMU_UNMAP_BORROWED, &ur);
            if (uk < 0) {
                if (!saw_error) {
                    saw_error = true;
                    first_err = uk;
                }
                continue;
            }
            /* 不只看 uk==0：若 AS dying 导致快照跳过/PTE 未实际清掉，
             * alias.map_count 仍 >0；drop helper 只摘 map_count==0 的
             * alias，其余保留在 pf tree 等后续正常 unmap/release。 */
            const int drc = private_file_drop_borrowed_range(pf, lo_a, hi_a);
            if (drc < 0 && !saw_error) {
                saw_error = true;
                first_err = drc;
            }
        }

        if (!more) {
            for (unsigned i = 0; i < n; ++i) {
                (void)ummu_host_put(snap[i]);
            }
            break;
        }
        for (unsigned i = 0; i + 1 < n; ++i) {
            (void)ummu_host_put(snap[i]);
        }
        anchor = host_as_private_file(snap[n - 1]);
        anchor_ref = true;
    }

    return saw_error ? first_err : 0;
}
