/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_cow.cpp — private_file_t MAP_PRIVATE 写时 CoW
 *
 * 原样搬迁自 private_file.cpp（C1 纯移动，无行为变化）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "private_file_internal.h"

using namespace private_file_detail;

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
chunk* private_file_cow_break_impl(content_host_t* h, uint64_t off,
                                    int* out_rc)
{
    if (out_rc == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) {
        *out_rc = -EINVAL;
        return nullptr;
    }
    if ((off & kPageMask) != 0 || off >= h->window_size) {
        *out_rc = -EINVAL;
        return nullptr;
    }
    private_file_t* pf = host_as_private_file(h);
    inode_t* src = pf->source_inode;
    if (src == nullptr) {
        *out_rc = -EINVAL;
        return nullptr;
    }

    /* 0) 快路径：owned 命中直接 pin 返回（再次写不重复 CoW/不分配）。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* cur = pf->tree.pages.find(off);
        if (cur != nullptr) {
            if (cur->state() == ummu::chunk_state::resident && cur->real_address != 0) {
                ++cur->pin_count;
                *out_rc = 0;
                return cur;
            }
            if (cur->state() == ummu::chunk_state::borrowed) {
                if (classify_pf_hit(cur) == pf_hit_t::bad) {
                    *out_rc =
                        -EFAULT;
                    return nullptr;
                }
            } else {
                *out_rc =
                    -EFAULT;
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
                *out_rc = 0;
                return cur;
            }
            if (cur->state() != ummu::chunk_state::borrowed) {
                *out_rc =
                    -EFAULT;
                return nullptr;
            }
            chunk* bsrc = chunk_borrow_source(*cur);
            if (bsrc == nullptr || bsrc->state() != ummu::chunk_state::resident ||
                bsrc->real_address == 0 || bsrc->order() != 0) {
                *out_rc =
                    -EFAULT;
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
            *out_rc = -EINVAL;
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
    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, &pa);
    if (alloc_rc < 0 || pa == 0) {
        release_sc();
        *out_rc = -ENOMEM;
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
                        *out_rc = -EIO;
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
        *out_rc = -ENOMEM;
        return nullptr;
    }
    nc->real_address = pa;
    nc->set_order(0);
    nc->set_state(ummu::chunk_state::resident);

    /* 6) 提交：i_lock(source) > source.host.lock > private.host.lock。 */
    chunk* retired_alias = nullptr;
    chunk* winner = nullptr;
    bool committed = false;
    int commit_err = 0;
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
                    -ENOMEM;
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
                commit_err = -EINVAL;
            } else if (pf->tree.pages.insert(off, nc)) {
                nc->pin_count = 1;
                winner = nc;
                committed = true;
            } else {
                commit_err =
                    -ENOMEM;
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
                        -ENOMEM;
                }
            } else {
                commit_err =
                    -EFAULT;
            }
        } else {
            commit_err = -EFAULT;
        }
    }

    /* 锁外 delete 已摘 alias（BORROWED 不拥有帧，绝不 FPA free 源帧）。 */
    if (retired_alias != nullptr) delete retired_alias;
    release_sc();

    if (committed) {
        *out_rc = 0;
        return winner;
    }
    if (winner != nullptr) {
        /* 竞争胜者已 pin；回收本地记录与帧。 */
        delete nc;
        free_frame(pa);
        *out_rc = 0;
        return winner;
    }
    delete nc;
    free_frame(pa);
    *out_rc = (commit_err < 0) ? commit_err : -ENOMEM;
    return nullptr;
}

int private_file_chunk_cow_break(content_host_t* h, uint64_t off,
                                chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    int rc = 0;
    chunk* c = private_file_cow_break_impl(h, off, &rc);
    if (c == nullptr) return rc;
    *out = c;
    return 0;
}
