/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/pages.cpp — tmpfs 页数据面（0.2.0，M2-2b）
 *
 * 读 / 写 / 截断 / 全量释放都只走 `inode.tree.pages`（唯一页真相，I10）：
 *   · chunk 单页（order=0），in_window_off = 页对齐偏移，real_address = paddr，
 *     state = RESIDENT；
 *   · 洞 = 无 chunk：read 未命中填 0 不分配；write 未命中才分配并清零整页；
 *   · 帧分配 / 映射 / 时基由 4 个 extern "C" 钩子注入（kernel = pages_kernel.cpp，
 *     宿主单测 = malloc 桩），本 TU 不直接链 FreePagesAllocator / ktime。
 *
 * 锁纪律（§3.9 / §6.2）：
 *   · 页树 + pin_count 归 `host.lock`；计数 `nr_pages` 归 `sb->s_lock`；
 *     `i_size` / 时间归 `i_lock`；三者**不嵌套**——每次只持一把，锁外做
 *     FPA 分配与 memcpy；
 *   · pin 协议：host.lock 内找到/建 chunk 后 pin_count++，放锁再拷，再拿锁 --；
 *   · 不取 `i_rwsem` / `s_vfs_lock`（VFS 层 M2-3 持锁），不打印。
 *
 * 失败路径成对：帧分配失败 → -ENOMEM（无 chunk、无计数）；预算不足 →
 * -ENOSPC（预扫在写任何字节之前判定，不部分提交新页计数）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "fs/tmpfs/tmpfs_pages.h"

#include <new>   /* placement new 需要；new chunk{} 走全局 operator new */

#include "fs/tmpfs/tmpfs.h"          /* TMPFS_PAGE_SIZE */
#include "fs/tmpfs/tmpfs_inode.h"    /* tmpfs_sb_info_t（nr_pages / max_pages） */
#include "vfs/vfs.h"                 /* inode_t（tree.pages / i_size / i_sb） */
#include "ummu/chunk.h"              /* chunk / UMMU_CHUNK_RESIDENT */
#include "abi/usercall_abi.h"        /* EINVAL_V / EISDIR_V / ENOSPC_V / ENOMEM_V / EFBIG_V */
#include "util/lock.h"               /* spinlock_interrupt_about_guard */

namespace {

constexpr uint64_t kPageSize = TMPFS_PAGE_SIZE;
constexpr uint64_t kPageMask = kPageSize - 1;
/* 一次从树里摘多少条再放锁回收：for_each 期间禁止 erase，故先收集后摘。 */
constexpr unsigned kEraseBatch = 16;

/* ── 计费（nr_pages，唯一口径 = sb->s_lock）──────────────────────────── */

void pages_account_add(inode_t* ino)
{
    if (!ino->i_sb || !ino->i_sb->s_fs_info) return;
    spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
    ++ino->i_sb->s_fs_info->nr_pages;
}

void pages_account_sub(inode_t* ino)
{
    if (!ino->i_sb || !ino->i_sb->s_fs_info) return;
    spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
    if (ino->i_sb->s_fs_info->nr_pages > 0) --ino->i_sb->s_fs_info->nr_pages;
}

/* ── 时间戳 ──
 * `tmpfs_time_us()` 返回 0 表示无时基：按契约写 0（不猜）。 */

void stamp_atime(inode_t* ino)
{
    const uint64_t us = tmpfs_time_us();
    const int64_t  s  = static_cast<int64_t>(us / 1000000ull);
    const uint32_t ns = static_cast<uint32_t>((us % 1000000ull) * 1000ull);

    spinlock_interrupt_about_guard g(ino->i_lock);
    ino->i_atime_s  = s;
    ino->i_atime_ns = ns;
}

void stamp_mtime_ctime(inode_t* ino)
{
    const uint64_t us = tmpfs_time_us();
    const int64_t  s  = static_cast<int64_t>(us / 1000000ull);
    const uint32_t ns = static_cast<uint32_t>((us % 1000000ull) * 1000ull);

    spinlock_interrupt_about_guard g(ino->i_lock);
    ino->i_mtime_s  = s;
    ino->i_mtime_ns = ns;
    ino->i_ctime_s  = s;
    ino->i_ctime_ns = ns;
}

/* ── 页树操作（调用方持 host.lock）──────────────────────────────────── */

/* 找到并 pin 一页；未命中返回 nullptr（洞）。 */
chunk* pin_page(inode_t* ino, uint64_t page_off)
{
    chunk* c = ino->tree.pages.find(page_off);
    if (c) ++c->pin_count;
    return c;
}

void unpin_page(chunk* c)
{
    if (c && c->pin_count > 0) --c->pin_count;
}

/* 摘掉 in_window_off >= start_off 的 chunk，最多 cap 条，返回条数；
 * out[] 收到被摘下的 chunk*（仍持有帧，锁外回收）。
 *
 * for_each 遍历期间不得 erase（page_index.h），所以先收集再逐条 erase。
 * 调用方必须持 host.lock；必须已持 i_rwsem(write)（否则遍历中树会被写）。 */
unsigned erase_chunks_ge(inode_t* ino, uint64_t start_off,
                         chunk** out, unsigned cap)
{
    unsigned n = 0;
    ino->tree.pages.for_each([&](chunk& c) {
        if (c.in_window_off < start_off) return true;
        out[n++] = &c;
        return n < cap;
    });

    for (unsigned i = 0; i < n; ++i) {
        out[i] = ino->tree.pages.erase(out[i]->in_window_off);
    }
    return n;
}

/* 帧 + 记录 + 计费三件套；调用方**不得**持 host.lock（free 走 FPA 锁）。 */
void release_chunk(inode_t* ino, chunk* c)
{
    if (!c) return;
    tmpfs_frame_free(c->real_address);
    delete c;
    pages_account_sub(ino);
}

/* 摘 + 释放一批（先把树锁住摘完，再锁外回收，避免 host.lock → FPA 锁序）。 */
void release_all_ge(inode_t* ino, uint64_t start_off)
{
    for (;;) {
        chunk* batch[kEraseBatch];
        unsigned n;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            n = erase_chunks_ge(ino, start_off, batch, kEraseBatch);
        }
        if (n == 0) return;
        for (unsigned i = 0; i < n; ++i) release_chunk(ino, batch[i]);
    }
}

/* ── M6-1 fallocate 的区间工具 ─────────────────────────────────────────── */

/* 摘掉 in_window_off ∈ [start_off, end_off) 的 chunk，最多 cap 条。
 * 与 erase_chunks_ge 同一形状：先收集再 erase（for_each 期间禁止 erase）。
 * 调用方必须持 host.lock，且必须已持 i_rwsem(write)。 */
unsigned erase_chunks_in(inode_t* ino, uint64_t start_off, uint64_t end_off,
                         chunk** out, unsigned cap)
{
    unsigned n = 0;
    ino->tree.pages.for_each([&](chunk& c) {
        if (c.in_window_off < start_off || c.in_window_off >= end_off) return true;
        out[n++] = &c;
        return n < cap;
    });

    for (unsigned i = 0; i < n; ++i) {
        out[i] = ino->tree.pages.erase(out[i]->in_window_off);
    }
    return n;
}

/* 释放 [start_off, end_off) 内的整页；帧与计费在 host.lock 外回收。 */
void release_range(inode_t* ino, uint64_t start_off, uint64_t end_off)
{
    for (;;) {
        chunk* batch[kEraseBatch];
        unsigned n;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            n = erase_chunks_in(ino, start_off, end_off, batch, kEraseBatch);
        }
        if (n == 0) return;
        for (unsigned i = 0; i < n; ++i) release_chunk(ino, batch[i]);
    }
}

/* 把 [start, end) 的字节清零；**只动已存在的页**（洞保持洞，不分配）。
 * 每页 pin → 放锁 memset → 再上锁 unpin，禁止持 host.lock 做长拷贝。 */
void zero_range(inode_t* ino, uint64_t start, uint64_t end)
{
    uint64_t cur = start;
    while (cur < end) {
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page  = cur - page_off;
        uint64_t       n        = kPageSize - in_page;
        if (n > end - cur) n = end - cur;

        chunk* c;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            c = pin_page(ino, page_off);
        }
        if (c) {
            void* va = tmpfs_frame_map(c->real_address);
            if (va) {
                __builtin_memset(static_cast<uint8_t*>(va) + in_page, 0, n);
            }
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                unpin_page(c);
            }
        }
        cur += n;
    }
}

/* 分配并插入一个**清零**的页（fallocate 的预分配单元）。
 * 调用方不得持 host.lock；成功 0，失败 -ENOMEM。
 * 与 write 的分配块同形（双重检查 insert）：i_rwsem(write) 下本不应撞车，
 * 仍按防御写——撞车时丢弃本地帧，用已存在的那一页，并返回成功。 */
int alloc_zero_page(inode_t* ino, uint64_t page_off)
{
    const uint64_t pa = tmpfs_frame_alloc();
    if (pa == 0) return -ENOMEM_V;

    void* va = tmpfs_frame_map(pa);
    if (!va) {
        tmpfs_frame_free(pa);
        return -ENOMEM_V;
    }
    __builtin_memset(va, 0, kPageSize);   /* 帧是字节区 */

    chunk* nc = new chunk{};
    if (!nc) {
        tmpfs_frame_free(pa);
        return -ENOMEM_V;
    }
    nc->in_window_off = page_off;
    nc->real_address  = pa;
    nc->order         = 0;
    nc->state         = UMMU_CHUNK_RESIDENT;

    enum class ins_t { fresh, present, failed };
    ins_t what = ins_t::failed;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        if (ino->tree.pages.find(page_off) != nullptr) {
            what = ins_t::present;
        } else if (ino->tree.pages.insert(nc)) {
            what = ins_t::fresh;
        }
    }

    if (what != ins_t::fresh) {
        /* 未入树：记录与帧成对回收；present 时用对方已插入的页。 */
        delete nc;
        tmpfs_frame_free(pa);
        return what == ins_t::present ? 0 : -ENOMEM_V;
    }
    pages_account_add(ino);
    return 0;
}

/* 区间起点向上取整到页边界；off 已经对齐则原样返回。
 * off 靠近 UINT64_MAX 时饱和到 UINT64_MAX（此后不会有整页落在区间内）。 */
uint64_t page_ceil(uint64_t off)
{
    if ((off & kPageMask) == 0) return off;
    const uint64_t t = off + kPageMask;
    if (t < off) return ~0ull;
    return t & ~kPageMask;
}

/* PUNCH_HOLE|KEEP_SIZE：释放区间内的整页，零化首尾页的 [off, end) 子区间；
 * i_size 不变（由调用方保证）。 */
void punch_hole(inode_t* ino, uint64_t off, uint64_t end)
{
    const uint64_t first_full   = page_ceil(off);
    const uint64_t last_full_end = end & ~kPageMask;

    if (first_full < last_full_end) {
        release_range(ino, first_full, last_full_end);
        zero_range(ino, off, first_full);
        zero_range(ino, last_full_end, end);
    } else {
        /* 区间内没有完整页（可能跨一个页边界）：整段就地零化。 */
        zero_range(ino, off, end);
    }
}

} // namespace

/* ════════════════════════════════════ read ═══════════════════════════ */

int64_t tmpfs_pages_read(inode_t* ino, uint64_t off, void* kbuf, uint64_t len)
{
    if (!ino) return -EINVAL_V;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR_V;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL_V;

    uint64_t size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }
    if (off >= size) {
        /* EOF 之外：0 字节。仍算一次成功的 read（§4.1「每次 read 更新 atime」）。 */
        stamp_atime(ino);
        return 0;
    }

    uint64_t want = size - off;
    if (want > len) want = len;

    uint8_t* dst = static_cast<uint8_t*>(kbuf);
    uint64_t done = 0;

    while (done < want) {
        const uint64_t cur      = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page  = cur - page_off;
        uint64_t       n        = kPageSize - in_page;
        if (n > want - done) n = want - done;

        chunk* c;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            c = pin_page(ino, page_off);
        }

        if (c) {
            const void* va = tmpfs_frame_map(c->real_address);
            if (va) {
                __builtin_memcpy(dst + done,
                                 static_cast<const uint8_t*>(va) + in_page, n);
            } else {
                /* 帧映射失败属异常（RESIDENT chunk 必有可访问 VA）；按洞填零，
                 * 不让一次坏映射把调用方拖进未初始化缓冲。 */
                __builtin_memset(dst + done, 0, n);
            }
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                unpin_page(c);
            }
        } else {
            /* 洞：读为零，不分配（§3.9 硬约束 2）。 */
            __builtin_memset(dst + done, 0, n);
        }

        done += n;
    }

    stamp_atime(ino);
    return static_cast<int64_t>(want);
}

/* ═══════════════════════════════ H-2 读接口 ════════════════════════════ */

/* Inode host 页缓存 miss 填充（§5.6.3）：
 * tmpfs 内容都在 tree.pages；miss 只可能是稀疏洞/truncate 后空洞，kva 已由
 * 调用方清零，保持全零直接返回 0，不碰树/不分配/不改 i_size。 */
int tmpfs_readpage(inode_t* ino, uint64_t page_off, void* kva)
{
    (void)ino;
    (void)page_off;
    (void)kva;
    return 0;
}

/* 无副作用区间读（§5.6.2 / §5.6.3）：
 *   · 只拷出 RESIDENT 页，洞填 0：不分配源页、不插树、不动 nr_pages；
 *   · 不修改源页内容/状态/时间戳（连 atime 也不更新）；
 *   · 锁纪律同 read：host.lock 内只查树/pin/unpin，memcpy 在锁外。 */
int64_t tmpfs_read_kernel(inode_t* ino, uint64_t off, void* kbuf,
                          uint64_t len)
{
    if (!ino) return -EINVAL_V;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR_V;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL_V;
    if (off > ~0ull - len) return -EFBIG_V;   /* off + len 溢出（防御） */

    uint64_t size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }
    if (off >= size) return 0;                /* EOF：0 字节，不改 atime */

    uint64_t want = size - off;
    if (want > len) want = len;

    uint8_t* dst = static_cast<uint8_t*>(kbuf);
    uint64_t done = 0;

    while (done < want) {
        const uint64_t cur      = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page  = cur - page_off;
        uint64_t       n        = kPageSize - in_page;
        if (n > want - done) n = want - done;

        chunk* c = nullptr;
        bool   nonresident = false;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* hit = ino->tree.pages.find(page_off);
            if (hit != nullptr) {
                if (hit->state == UMMU_CHUNK_RESIDENT &&
                    hit->real_address != 0) {
                    ++hit->pin_count;
                    c = hit;
                } else {
                    nonresident = true;   /* SWAPPED / FAULTING / SWAP_IN */
                }
            }
        }

        if (nonresident) {
            /* TODO(H-6): 仅换入已有页（不占新逻辑容量）；swap 未落地前返回错误。 */
            return -EIO_V;
        }

        if (c != nullptr) {
            const void* va = tmpfs_frame_map(c->real_address);
            if (va) {
                __builtin_memcpy(dst + done,
                                 static_cast<const uint8_t*>(va) + in_page, n);
            } else {
                /* 与 tmpfs_pages_read 口径一致：坏映射按洞填零，不泄漏未初始化缓冲。 */
                __builtin_memset(dst + done, 0, n);
            }
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                unpin_page(c);
            }
        } else {
            /* 洞：填 0，不分配/不插树/不动 nr_pages。 */
            __builtin_memset(dst + done, 0, n);
        }

        done += n;
    }

    return static_cast<int64_t>(want);
}

/* ════════════════════════════════════ write ══════════════════════════ */

int64_t tmpfs_pages_write(inode_t* ino, uint64_t off, const void* kbuf,
                          uint64_t len)
{
    if (!ino) return -EINVAL_V;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR_V;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL_V;
    if (off > ~0ull - len) return -EFBIG_V;   /* off + len 溢出 */

    if (!ino->i_sb || !ino->i_sb->s_fs_info) return -EINVAL_V;
    tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;

    const uint64_t end        = off + len;
    const uint64_t first_page = off & ~kPageMask;
    const uint64_t last_page  = (end - 1) & ~kPageMask;

    /* 预算预扫：先数出本区间还要新分配几页，再和 max_pages 比一次。
     * 这样 ENOSPC 在写任何字节之前返回，不存在「先计数再回滚」。 */
    uint64_t missing = 0;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        uint64_t po = first_page;
        for (;;) {
            if (ino->tree.pages.find(po) == nullptr) ++missing;
            if (po == last_page) break;
            po += kPageSize;
        }
    }
    if (missing != 0) {
        spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
        if (info->nr_pages >= info->max_pages ||
            missing > info->max_pages - info->nr_pages) {
            return -ENOSPC_V;
        }
    }

    const uint8_t* src = static_cast<const uint8_t*>(kbuf);
    uint64_t done = 0;

    while (done < len) {
        const uint64_t cur      = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page  = cur - page_off;
        uint64_t       n        = kPageSize - in_page;
        if (n > len - done) n = len - done;

        chunk* c = nullptr;
        void*  va = nullptr;

        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            c = pin_page(ino, page_off);
        }

        bool fresh = false;
        if (!c) {
            /* 未命中才分配（洞 = 无 chunk）；FPA 与 memset 都在锁外。 */
            const uint64_t pa = tmpfs_frame_alloc();
            if (pa == 0) return -ENOMEM_V;

            va = tmpfs_frame_map(pa);
            if (!va) {
                tmpfs_frame_free(pa);
                return -ENOMEM_V;
            }
            __builtin_memset(va, 0, kPageSize);   /* 帧是字节区 */

            chunk* nc = new chunk{};
            if (!nc) {
                tmpfs_frame_free(pa);
                return -ENOMEM_V;
            }
            nc->in_window_off = page_off;
            nc->real_address  = pa;
            nc->order         = 0;
            nc->state         = UMMU_CHUNK_RESIDENT;

            /* 双重检查后插入：i_rwsem(write) 串行化下不应撞车，仍按防御写。 */
            bool drop_nc = false;
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                chunk* again = ino->tree.pages.find(page_off);
                if (again) {
                    c = again;
                    ++c->pin_count;
                    drop_nc = true;
                } else if (ino->tree.pages.insert(nc)) {
                    c = nc;
                    ++c->pin_count;
                    fresh = true;
                }
            }

            if (drop_nc) {
                /* 别人先插了：刚分配的帧和记录本地回收，用对方的页。 */
                delete nc;
                tmpfs_frame_free(pa);
                va = nullptr;
            } else if (!c) {
                /* 插入失败（键冲突/树异常）：未入树，成对回收。 */
                delete nc;
                tmpfs_frame_free(pa);
                return -ENOMEM_V;
            }
            if (fresh) pages_account_add(ino);
        }

        if (!va) va = tmpfs_frame_map(c->real_address);
        if (va) {
            __builtin_memcpy(static_cast<uint8_t*>(va) + in_page, src + done, n);
        }

        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            unpin_page(c);
        }
        done += n;
    }

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        if (end > ino->i_size) ino->i_size = end;
    }
    stamp_mtime_ctime(ino);
    return static_cast<int64_t>(len);
}

/* ═════════════════════════════════ truncate ══════════════════════════ */

int tmpfs_truncate(inode_t* ino, uint64_t new_size)
{
    if (!ino) return -EINVAL_V;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR_V;

    uint64_t old_size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        old_size = ino->i_size;
    }

    if (new_size < old_size) {
        /* 新尺寸所在页之后的整页全部释放。keep_end = 第一个 >= new_size
         * 的页边界；页内尾段由后面的零化处理（I9）。 */
        uint64_t keep_end = new_size;
        if (new_size <= ~0ull - kPageMask) keep_end = (new_size + kPageMask) & ~kPageMask;
        release_all_ge(ino, keep_end);

        /* 页内零化 [new_size, page_end)：否则 truncate 再增长会暴露旧数据。 */
        const uint64_t in_page = new_size & kPageMask;
        if (in_page != 0) {
            const uint64_t page_off = new_size & ~kPageMask;
            chunk* c;
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                c = pin_page(ino, page_off);
            }
            if (c) {
                void* va = tmpfs_frame_map(c->real_address);
                if (va) {
                    __builtin_memset(static_cast<uint8_t*>(va) + in_page, 0,
                                     kPageSize - in_page);
                }
                {
                    spinlock_interrupt_about_guard g(ino->host.lock);
                    unpin_page(c);
                }
            }
        }
    }

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        ino->i_size = new_size;   /* 扩大 = 稀疏洞，不预分配 */
    }
    stamp_mtime_ctime(ino);
    return 0;
}

/* ═════════════════════════════════ fallocate ═════════════════════════ */

/* M6-1：预分配 / 打洞（§5.2「truncate / fallocate」、§7.5）。
 *
 * mode 白名单：
 *   · 0                              —— 预分配缺失页 + 扩展 i_size；
 *   · FALLOC_FL_KEEP_SIZE            —— 同上但不改 i_size；
 *   · PUNCH_HOLE | KEEP_SIZE         —— 释放整页 + 零化边缘，i_size 不变；
 *   · 其余（PUNCH 单独 / ZERO_RANGE / COLLAPSE / INSERT）→ -EOPNOTSUPP。
 *
 * ENOSPC 预判：先按 [off, off+len) 数出**缺失页数**，在分配任何页之前与
 * `max_pages - nr_pages` 一次比较；不足直接 -ENOSPC，不存在半分配回滚。
 * 已有页不解引用、不覆盖内容（Linux fallocate 不修改已落盘数据）。 */
int tmpfs_fallocate(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len)
{
    if (!ino) return -EINVAL_V;
    if (len == 0) return -EINVAL_V;                  /* Linux：len 0 → EINVAL */
    if (off > ~0ull - len) return -EFBIG_V;          /* off + len 溢出 */
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR_V;

    if (mode & FALLOC_FL_PUNCH_HOLE) {
        if (mode != (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) {
            return -EOPNOTSUPP_V;   /* PUNCH 必须带 KEEP_SIZE */
        }
        punch_hole(ino, off, off + len);
        stamp_mtime_ctime(ino);
        return 0;
    }

    if (mode != 0 && mode != FALLOC_FL_KEEP_SIZE) return -EOPNOTSUPP_V;

    if (!ino->i_sb || !ino->i_sb->s_fs_info) return -EINVAL_V;
    tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;

    const uint64_t end        = off + len;
    const uint64_t first_page = off & ~kPageMask;
    const uint64_t last_page  = (end - 1) & ~kPageMask;

    /* 预算预扫：数出缺失页数，一次性对账（同 tmpfs_pages_write 的口径）。 */
    uint64_t missing = 0;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        uint64_t po = first_page;
        for (;;) {
            if (ino->tree.pages.find(po) == nullptr) ++missing;
            if (po == last_page) break;
            po += kPageSize;
        }
    }
    if (missing != 0) {
        spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
        if (info->nr_pages >= info->max_pages ||
            missing > info->max_pages - info->nr_pages) {
            return -ENOSPC_V;
        }
    }

    /* 只补缺失页；已有页原样保留（不清零、不重写）。 */
    uint64_t po = first_page;
    for (;;) {
        bool present;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            present = ino->tree.pages.find(po) != nullptr;
        }
        if (!present) {
            const int rc = alloc_zero_page(ino, po);
            if (rc != 0) return rc;   /* -ENOMEM：帧/记录分配失败 */
        }
        if (po == last_page) break;
        po += kPageSize;
    }

    if (!(mode & FALLOC_FL_KEEP_SIZE)) {
        spinlock_interrupt_about_guard g(ino->i_lock);
        if (end > ino->i_size) ino->i_size = end;
    }
    stamp_mtime_ctime(ino);
    return 0;
}

/* ═════════════════════════════════ 全量释放 ══════════════════════════ */

void tmpfs_pages_release_all(inode_t* ino)
{
    if (!ino) return;
    release_all_ge(ino, 0);
}
