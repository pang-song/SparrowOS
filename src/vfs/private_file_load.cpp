/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_load.cpp — private_file_t 懒播种读路径
 *
 * 原样搬迁自 private_file.cpp（C1 纯移动，无行为变化）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "private_file_internal.h"

using namespace private_file_detail;

namespace {

/* S3a：读路径公共实现。allow_borrow=true 时在 miss 且满足整页条件时尝试
 * 建立 BORROWED alias；否则保持原 vfs_inode_read_kernel 私有复制路径。 */
chunk* private_file_load_impl(content_host_t* h, uint64_t off,
                              int* out_rc, bool allow_borrow)
{
    if (out_rc == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) {
        *out_rc = -EINVAL;
        return nullptr;
    }
    if ((off & kPageMask) != 0) {
        *out_rc = -EINVAL;
        return nullptr;
    }
    if (off >= h->window_size) {
        *out_rc = -EINVAL;
        return nullptr;
    }

    private_file_t* pf = host_as_private_file(h);

retry_fast:
    /* 1) host.lock 内查树快路径 + R2 状态分派：
     *    RESIDENT && !kOnDma → pin；SWAPPED/FAULTING/on_dma → 锁外换入/等待后
     *    重查；BORROWED 仅在源仍 RESIDENT order0 时 pin（源 SWAPPED 不建 alias，
     *    未命中时由 borrow_alias 拒绝并回退私有播种 read_kernel，R2.5）。 */
    chunk* hit_chunk = nullptr;
    bool need_resolve = false;
    bool saw_nonresident = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* hit = pf->tree.pages.find(off);
        if (hit != nullptr) {
            if (hit->state() == ummu::chunk_state::resident &&
                hit->real_address != 0) {
                if (!hit->has_flag(ummu::chunk_flags::kOnDma)) {
                    ++hit->pin_count;   /* 交出引用：调用方负责 put */
                    chunk_mark_accessed(hit);
                    hit_chunk = hit;
                } else {
                    need_resolve = true;
                }
            } else if (hit->state() == ummu::chunk_state::swapped ||
                       hit->state() == ummu::chunk_state::faulting) {
                need_resolve = true;
            } else if (classify_pf_hit(hit) == pf_hit_t::borrowed) {
                ++hit->pin_count;
                hit_chunk = hit;
            } else {
                /* 坏 alias（源非 RESIDENT）：按坏 chunk 报错，不读旧源帧。 */
                saw_nonresident = true;
            }
        }
    }
    if (hit_chunk != nullptr) {
        *out_rc = 0;
        return hit_chunk;
    }
    if (need_resolve) {
        const int wr = ummu_host_wait_page_ready(h, off);
        if (wr < 0) {
            *out_rc = wr;
            return nullptr;
        }
        goto retry_fast;
    }
    if (saw_nonresident) {
        *out_rc = -EFAULT;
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
            *out_rc = -EINVAL;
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
            *out_rc = 0;
            return b;
        }
        if (fatal) {
            *out_rc = -EFAULT;
            return nullptr;
        }
    }

    /* 2) 未命中：锁外分配 1 页（order=0，user_anonymous，exact）并清零整页。 */
    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, &pa);
    if (alloc_rc < 0 || pa == 0) {
        *out_rc = -ENOMEM;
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
                *out_rc = -EFAULT;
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
        *out_rc = -ENOMEM;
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
        *out_rc = 0;
        return winner;
    }
    /* 未入树：记录与帧成对回收（present 时返回已 pin 的胜者）。 */
    delete nc;
    free_frame(pa);
    if (what == ins_t::present) {
        *out_rc = 0;
        return winner;
    }
    if (what == ins_t::nonresident) {
        goto retry_fast;   /* 期间出现 SWAPPED/FAULTING/on_dma：回顶换入/等待 */
    }
    *out_rc = -ENOMEM;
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
 * 成功返回已 pin 的 chunk，*out_rc = FETCH_PAGE success；
 * 失败返回负 errno（*out 置 nullptr），不产生 pin。 */
int private_file_chunk_load_or_found(content_host_t* h, uint64_t off,
                                     chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    int rc = 0;
    chunk* c = private_file_load_impl(h, off, &rc, /*allow_borrow=*/false);
    if (c == nullptr) return rc;
    *out = c;
    return 0;
}

/* ── S3a：只读路径加载（可选 ops 槽）──
 * 满足整页且源 RESIDENT order=0 时可建 BORROWED alias；否则回退私有复制。 */
int private_file_chunk_load_or_found_ro(content_host_t* h, uint64_t off,
                                        chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    int rc = 0;
    chunk* c = private_file_load_impl(h, off, &rc, /*allow_borrow=*/true);
    if (c == nullptr) return rc;
    *out = c;
    return 0;
}

/* ── S1 可选查询：只查 private tree 现成 RESIDENT（不改行为 / 不建借用）──
 * 不分配、不读源 inode；洞 / 非驻留返回 nullptr + PAGE_NOT_BACKED。 */
chunk* private_file_lookup_resident_impl(content_host_t* h, uint64_t off,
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
    spinlock_interrupt_about_guard g(h->lock);
    chunk* hit = pf->tree.pages.find(off);
    if (hit != nullptr && hit->state() == ummu::chunk_state::resident &&
        hit->real_address != 0 &&
        !hit->has_flag(ummu::chunk_flags::kOnDma)) {
        ++hit->pin_count;
        *out_rc = 0;
        return hit;
    }
    *out_rc = -EFAULT;
    return nullptr;
}

int private_file_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                       chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    int rc = 0;
    chunk* c = private_file_lookup_resident_impl(h, off, &rc);
    if (c == nullptr) return rc;
    *out = c;
    return 0;
}
