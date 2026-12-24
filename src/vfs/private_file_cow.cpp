/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_cow.cpp — private_file_t MAP_PRIVATE 写时 CoW
 *
 * S3b：MAP_PRIVATE 写时 CoW（chunk_cow_break）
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
 *     源帧），源临时 pin 放锁后归还。
 * ──────────────────────────────────────────────────────────────────────── */

#include "private_file_internal.h"

using namespace private_file_detail;

namespace {

enum class pf_cow_step_t { cont, done, fail };

/* 早阶段结果：step == done 返回 c/rc；step == fail 返回 nullptr + rc；
 * step == cont 继续后续阶段。 */
struct pf_cow_hit {
    chunk* c = nullptr;
    int rc = 0;
    pf_cow_step_t step = pf_cow_step_t::cont;
};

struct pf_cow_alias_state {
    chunk* alias = nullptr;
    chunk* sc_pinned = nullptr;
    pf_cow_hit hit;
};

struct pf_cow_page {
    phyaddr_t pa = 0;
    void* kva = nullptr;
};

struct pf_cow_copy_req {
    uint64_t off = 0;
    uint64_t seed_bytes = 0;
};

struct pf_cow_commit {
    chunk* nc = nullptr;
    chunk* alias = nullptr;
    chunk* winner = nullptr;
    chunk* retired_alias = nullptr;
    bool committed = false;
    int err = 0;
};

/* 阶段 0：快路径（owned 命中直接 pin 返回；坏/非驻留报错）。 */
pf_cow_hit pf_cow_fast_hit(content_host_t* h, private_file_t* pf,
                           uint64_t off)
{
    pf_cow_hit out;
    spinlock_interrupt_about_guard g(h->lock);
    chunk* cur = pf->tree.pages.find(off);
    if (cur == nullptr) return out;
    if (cur->state() == ummu::chunk_state::resident && cur->real_address != 0 &&
        !cur->has_flag(ummu::chunk_flags::kOnDma)) {
        ++cur->pin_count;
        chunk_mark_accessed(cur);
        out.c = cur;
        out.rc = 0;
        out.step = pf_cow_step_t::done;
        return out;
    }
    if (cur->state() == ummu::chunk_state::borrowed) {
        if (classify_pf_hit(cur) != pf_hit_t::bad) return out;
    }
    out.rc = -EFAULT;
    out.step = pf_cow_step_t::fail;
    return out;
}

/* 阶段 1：快照源 EOF/可读字节上限（i_lock 短持；不持任何 host.lock）。 */
uint64_t pf_cow_seed_bytes(inode_t* src, private_file_t* pf)
{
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
    return seed_bytes;
}

/* 阶段 2：锁内复核 alias 并取源临时 pin（锁序 source.host.lock >
 * private.host.lock；源指针受 alias borrow_count 保护）。 */
void pf_cow_acquire_alias(inode_t* src, private_file_t* pf, uint64_t off,
                          pf_cow_alias_state* out)
{
    spinlock_interrupt_about_guard sg(src->host.lock);
    spinlock_interrupt_about_guard pg(pf->host.lock);
    chunk* cur = pf->tree.pages.find(off);
    if (cur == nullptr) return;
    if (cur->state() == ummu::chunk_state::resident && cur->real_address != 0 &&
        !cur->has_flag(ummu::chunk_flags::kOnDma)) {
        ++cur->pin_count;
        chunk_mark_accessed(cur);
        out->hit.c = cur;
        out->hit.rc = 0;
        out->hit.step = pf_cow_step_t::done;
        return;
    }
    if (cur->state() != ummu::chunk_state::borrowed) {
        out->hit.rc = -EFAULT;
        out->hit.step = pf_cow_step_t::fail;
        return;
    }
    chunk* bsrc = chunk_borrow_source(*cur);
    if (bsrc == nullptr || bsrc->state() != ummu::chunk_state::resident ||
        bsrc->real_address == 0 || bsrc->order() != 0 ||
        bsrc->has_flag(ummu::chunk_flags::kOnDma)) {
        out->hit.rc = -EFAULT;
        out->hit.step = pf_cow_step_t::fail;
        return;
    }
    out->alias = cur;
    out->sc_pinned = bsrc;
    ++out->sc_pinned->pin_count;   /* 复制窗口保活（放锁后配对归还） */
}

/* 归还源临时 pin（要求调用方不在锁内）。 */
void pf_cow_release_sc(inode_t* src, chunk** sc_pinned)
{
    if (*sc_pinned != nullptr) {
        spinlock_interrupt_about_guard sg(src->host.lock);
        if ((*sc_pinned)->pin_count > 0) --(*sc_pinned)->pin_count;
        *sc_pinned = nullptr;
    }
}

/* 锁外分配 order=0 user_anonymous 帧并整页清零。 */
pf_cow_page pf_cow_alloc_page()
{
    pf_cow_page out;
    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, &pa);
    if (alloc_rc < 0 || pa == 0) return out;
    void* kva = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(kva, 0, kPageSize);
    out.pa = pa;
    out.kva = kva;
    return out;
}

/* 借用 alias 场景：源 chunk 已临时 pin，按 file_bytes 上限复制。 */
void pf_cow_copy_alias(void* kva, private_file_t* pf, uint64_t off,
                       chunk* sc_pinned)
{
    uint64_t cap = (pf->file_bytes > off) ? (pf->file_bytes - off) : 0;
    if (cap > kPageSize) cap = kPageSize;
    if (cap > 0) {
        const void* src_va = reinterpret_cast<const void*>(
            static_cast<uintptr_t>(PHYACC_VA(sc_pinned->real_address)));
        __builtin_memcpy(kva, src_va, cap);
    }
}

/* 源 inode 现成 RESIDENT order=0 整页：pin 住并返回，否则 nullptr。 */
chunk* pf_cow_pin_source(inode_t* src, uint64_t src_off)
{
    spinlock_interrupt_about_guard sg(src->host.lock);
    uint64_t found_off = 0;
    chunk* sc = src->tree.pages.find_with_key(src_off, &found_off);
    if (sc != nullptr && sc->state() == ummu::chunk_state::resident &&
        sc->real_address != 0 && sc->order() == 0 &&
        !sc->has_flag(ummu::chunk_flags::kOnDma) && found_off == src_off) {
        ++sc->pin_count;
        return sc;
    }
    return nullptr;
}

/* read_kernel 兜底播种；失败返回 -EIO（释放帧/归还 pin 由调用方做）。 */
int pf_cow_read_kernel_seed(inode_t* src, private_file_t* pf,
                            const pf_cow_copy_req& req, void* kva)
{
    uint64_t n = req.seed_bytes - req.off;
    if (n > kPageSize) n = kPageSize;
    uint8_t* dst = static_cast<uint8_t*>(kva);
    uint64_t got = 0;
    while (got < n) {
        const uint64_t s_off = pf->source_off + req.off + got;
        const int64_t r =
            vfs_inode_read_kernel(src, s_off, dst + got, n - got);
        if (r < 0) return -EIO;
        uint64_t take = static_cast<uint64_t>(r);
        if (take > n - got) take = n - got;
        if (take == 0) break;
        got += take;
    }
    return 0;
}

/* 源播种：优先源 resident paddr 复制（临时 pin）；否则 read_kernel 兜底。 */
int pf_cow_copy_source(void* kva, inode_t* src, private_file_t* pf,
                       const pf_cow_copy_req& req)
{
    if (req.seed_bytes <= req.off) return 0;
    uint64_t n = req.seed_bytes - req.off;
    if (n > kPageSize) n = kPageSize;
    if (n == 0) return 0;
    const uint64_t src_off = pf->source_off + req.off;
    chunk* src_chunk = pf_cow_pin_source(src, src_off);
    if (src_chunk == nullptr) {
        return pf_cow_read_kernel_seed(src, pf, req, kva);
    }
    const void* src_va = reinterpret_cast<const void*>(
        static_cast<uintptr_t>(PHYACC_VA(src_chunk->real_address)));
    __builtin_memcpy(kva, src_va, n);
    spinlock_interrupt_about_guard sg(src->host.lock);
    if (src_chunk->pin_count > 0) --src_chunk->pin_count;
    return 0;
}

/* 锁外构造新 owned chunk 记录（失败返回 nullptr，调用方成对还帧）。 */
chunk* pf_cow_new_owned_chunk(phyaddr_t pa)
{
    chunk* nc = new chunk{};
    if (nc == nullptr) return nullptr;
    nc->real_address = pa;
    nc->set_order(0);
    nc->set_state(ummu::chunk_state::resident);
    return nc;
}

/* S4：已摘除的 BORROWED alias 只有 pin_count==0 且 map_count==0 才可立即
 * 归还 borrow_count/delete；任一非零都保留为 orphan，等 pin 归零的
 * ummu_chunk_put 或撤 PTE 扣 map_count 路径唤醒 retire_borrowed。 */
void pf_cow_retire_detached_locked(private_file_t* pf, chunk* c,
                                   chunk** retired_alias)
{
    chunk* bsrc = chunk_borrow_source(*c);
    if (c->pin_count == 0 && c->map_count == 0) {
        c->clear_flag(ummu::chunk_flags::kDetached);
        if (bsrc != nullptr && bsrc->borrow_count > 0) {
            --bsrc->borrow_count;
        }
        *retired_alias = c;
    } else {
        /* 调用方已在摘树前把 c 挂入 pending 表（host.lock 内），此处只标
         * kDetached 并计 orphan；后续 pin/map 归零由统一 claim 退休。 */
        c->add_flag(ummu::chunk_flags::kDetached);
        ++pf->orphan_borrowed;
    }
}

/* 分支：复核仍是同一 alias → erase → insert → pin=1 → 源 borrow--。 */
void pf_cow_commit_same_alias_locked(private_file_t* pf, chunk* cur,
                                     uint64_t off, pf_cow_commit* io)
{
    const bool need_pending = (cur->pin_count != 0 || cur->map_count != 0);
    if (need_pending && !pf_pending_add_locked(pf, cur)) {
        io->err = -ENOMEM;
        return;
    }
    pf->tree.pages.erase(off);
    if (pf->tree.pages.insert(off, io->nc)) {
        io->nc->pin_count = 1;
        pf_cow_retire_detached_locked(pf, cur, &io->retired_alias);
        io->winner = io->nc;
        io->committed = true;
    } else {
        /* insert 失败：恢复原 alias 记录（不置 kDetached），不归还 borrow_count。 */
        (void)pf->tree.pages.insert(off, cur);
        if (need_pending) pf_pending_remove_locked(pf, cur);
        io->err = -ENOMEM;
    }
}

/* 分支：alias 已被并发失效/摘除或本来就未命中：复核当前 EOF 后插入。 */
void pf_cow_commit_empty_locked(inode_t* src, private_file_t* pf,
                                uint64_t off, pf_cow_commit* io)
{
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
        io->err = -EINVAL;
    } else if (pf->tree.pages.insert(off, io->nc)) {
        io->nc->pin_count = 1;
        io->winner = io->nc;
        io->committed = true;
    } else {
        io->err = -ENOMEM;
    }
}

/* 分支：竞争出现另一个合法 alias：直接替换它（归还其 borrow_count）。 */
void pf_cow_commit_borrowed_locked(private_file_t* pf, chunk* cur,
                                   uint64_t off, pf_cow_commit* io)
{
    chunk* bsrc = chunk_borrow_source(*cur);
    if (bsrc == nullptr || bsrc->state() != ummu::chunk_state::resident ||
        bsrc->real_address == 0 || bsrc->order() != 0) {
        io->err = -EFAULT;
        return;
    }
    const bool need_pending = (cur->pin_count != 0 || cur->map_count != 0);
    if (need_pending && !pf_pending_add_locked(pf, cur)) {
        io->err = -ENOMEM;
        return;
    }
    pf->tree.pages.erase(off);
    if (pf->tree.pages.insert(off, io->nc)) {
        io->nc->pin_count = 1;
        pf_cow_retire_detached_locked(pf, cur, &io->retired_alias);
        io->winner = io->nc;
        io->committed = true;
    } else {
        (void)pf->tree.pages.insert(off, cur);
        if (need_pending) pf_pending_remove_locked(pf, cur);
        io->err = -ENOMEM;
    }
}

/* 阶段 6：提交：i_lock(source) > source.host.lock > private.host.lock。 */
void pf_cow_commit_locked(inode_t* src, private_file_t* pf, uint64_t off,
                          pf_cow_commit* io)
{
    spinlock_interrupt_about_guard ig(src->i_lock);
    spinlock_interrupt_about_guard sg(src->host.lock);
    spinlock_interrupt_about_guard pg(pf->host.lock);
    chunk* cur = pf->tree.pages.find(off);
    if (cur == io->alias && io->alias != nullptr &&
        cur->state() == ummu::chunk_state::borrowed) {
        pf_cow_commit_same_alias_locked(pf, cur, off, io);
    } else if (cur == nullptr) {
        pf_cow_commit_empty_locked(src, pf, off, io);
    } else if (cur->state() == ummu::chunk_state::resident &&
               cur->real_address != 0) {
        /* 竞争变 owned：复用胜者（pin 它），本地帧/记录下面回收。 */
        ++cur->pin_count;
        io->winner = cur;
    } else if (cur->state() == ummu::chunk_state::borrowed) {
        pf_cow_commit_borrowed_locked(pf, cur, off, io);
    } else {
        io->err = -EFAULT;
    }
}

} // namespace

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

    /* R2：owned 页 SWAPPED / FAULTING / kOnDma 在途先走被动换入/等待后重查；
     * BORROWED alias 源状态仍由既有 CoW 路径（classify/acquire_alias）处理。 */
    for (;;) {
        bool need_resolve = false;
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* cur = pf->tree.pages.find(off);
            if (cur != nullptr) {
                if (cur->state() == ummu::chunk_state::swapped ||
                    cur->state() == ummu::chunk_state::faulting) {
                    need_resolve = true;
                } else if (cur->state() == ummu::chunk_state::resident &&
                           cur->has_flag(ummu::chunk_flags::kOnDma)) {
                    need_resolve = true;
                }
            }
        }
        if (!need_resolve) break;
        const int wr = ummu_host_wait_page_ready(h, off);
        if (wr < 0) {
            *out_rc = wr;
            return nullptr;
        }
    }

    const pf_cow_hit fast = pf_cow_fast_hit(h, pf, off);
    if (fast.step != pf_cow_step_t::cont) {
        *out_rc = fast.rc;
        return fast.c;
    }

    const uint64_t seed_bytes = pf_cow_seed_bytes(src, pf);

    pf_cow_alias_state st;
    pf_cow_acquire_alias(src, pf, off, &st);
    if (st.hit.step != pf_cow_step_t::cont) {
        *out_rc = st.hit.rc;
        return st.hit.c;
    }

    /* 无 alias 的写 fault（P=0,W=1）走 EOF 校验；已有 alias 则不重复判 EOF
     * （D4：已建立的借用页即便与源 truncate 竞争也允许落成 owned 保留）。 */
    if (st.alias == nullptr && pf->mode == PRIVATE_FILE_USER_MAP &&
        off >= align_up_page_sat(seed_bytes)) {
        *out_rc = -EINVAL;
        return nullptr;
    }

    const pf_cow_page page = pf_cow_alloc_page();
    if (page.pa == 0) {
        pf_cow_release_sc(src, &st.sc_pinned);
        *out_rc = -ENOMEM;
        return nullptr;
    }

    if (st.alias != nullptr) {
        pf_cow_copy_alias(page.kva, pf, off, st.sc_pinned);
    } else {
        const pf_cow_copy_req req{off, seed_bytes};
        const int crc = pf_cow_copy_source(page.kva, src, pf, req);
        if (crc < 0) {
            free_frame(page.pa);
            pf_cow_release_sc(src, &st.sc_pinned);
            *out_rc = -EIO;
            return nullptr;
        }
    }

    chunk* nc = pf_cow_new_owned_chunk(page.pa);
    if (nc == nullptr) {
        free_frame(page.pa);
        pf_cow_release_sc(src, &st.sc_pinned);
        *out_rc = -ENOMEM;
        return nullptr;
    }

    pf_cow_commit io;
    io.nc = nc;
    io.alias = st.alias;
    pf_cow_commit_locked(src, pf, off, &io);

    /* 锁外 delete 已摘 alias（BORROWED 不拥有帧，绝不 FPA free 源帧）。 */
    if (io.retired_alias != nullptr) delete io.retired_alias;
    pf_cow_release_sc(src, &st.sc_pinned);

    if (io.committed) {
        *out_rc = 0;
        return io.winner;
    }
    if (io.winner != nullptr) {
        /* 竞争胜者已 pin；回收本地记录与帧。 */
        delete nc;
        free_frame(page.pa);
        *out_rc = 0;
        return io.winner;
    }
    delete nc;
    free_frame(page.pa);
    *out_rc = (io.err < 0) ? io.err : -ENOMEM;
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
