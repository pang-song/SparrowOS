/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/pages.cpp — tmpfs 页数据面（0.2.0，M2-2b / H-3）
 *
 * 读 / 写 / 截断 / 全量释放都只走 `inode.tree.pages`（唯一页真相，I10）：
 *   · chunk 单页（order=0），页索引键 = 页对齐偏移（由 page_index 携带），real_address = paddr，
 *     state = RESIDENT；
 *   · 洞 = 无 chunk：read 未命中填 0 不分配；write / fallocate / inode host
 *     #PF 懒分配未命中才分配并清零整页（create=true）；
 *   · 帧分配 / 映射 / 时基由 4 个 extern "C" 钩子注入（kernel = pages_kernel.cpp，
 *     宿主单测 = malloc 桩），本 TU 不直接链 FreePagesAllocator / ktime。
 *
 * H-3 收敛（uelf_three_host_lazy_load_draft.md §5.4 / §7.3 / §8 / D11）：
 *   · 所有查树 / pin / 建 chunk 统一经 `tmpfs_chunk_get(create, within_size)`；
 *     inode host 的 `page_miss_alloc` 回调与 write / fallocate / read 共用它；
 *   · 非驻留（SWAPPED / FAULTING / on_dma）经公共 helper 调
 *     ummu_host_wait_page_ready 被动换入/等待后重查；失败按负 errno 上抛，
 *     绝不把非驻留的 real_address 当物理帧地址 map/copy/free；BORROWED → -EIO；
 *   · `nr_pages` = 本 sb 所有 REG/LNK content_tree 的**逻辑页**容量（D11：
 *     驻留 + 已换出总和）：新建逻辑 chunk 时在 sb->s_lock 下预占 +1，失败
 *     成对回滚；摘除逻辑 chunk 时 -1；swap-out/in 不动计数（H-6 注释）。
 *     预算预扫按「逻辑缺失页（find(po)==nullptr）」计数，口径与保留一致。
 *
 * 锁纪律（§3.9 / §6.2）：
 *   · 页树 + pin_count 归 `host.lock`；计数 `nr_pages` 归 `sb->s_lock`；
 *     `i_size` / 时间归 `i_lock`；三者**不嵌套**——每次只持一把（例外：
 *     #PF 建页复核 i_size 与插入时必须原子，按已登记的 `i_lock > host.lock`
 *     顺序嵌套；sb->s_lock 预占/回滚在锁外做，永不与二者嵌套）；
 *   · pin 协议：host.lock 内找到/建 chunk 后 pin_count++，放锁再拷，再拿锁 --；
 *   · 不取 `i_rwsem` / `s_vfs_lock`（VFS 层持锁），不打印。
 *
 * 失败路径成对：帧分配失败 → -ENOMEM（无 chunk、无计数）；预算不足 →
 * -ENOSPC（预扫在写任何字节之前判定；helper 单页预占失败也成对回滚，不泄漏）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "fs/tmpfs/tmpfs_pages.h"

#include <new>   /* placement new 需要；new chunk{} 走全局 operator new */

#include "fs/tmpfs/tmpfs.h"          /* TMPFS_PAGE_SIZE */
#include "fs/tmpfs/tmpfs_inode.h"    /* tmpfs_sb_info_t（nr_pages / max_pages） */
#include "vfs/vfs.h"                 /* inode_t（tree.pages / i_size / i_sb） */
#include "ummu/chunk.h"              /* chunk / ummu::chunk_state */
#include "ummu/ummu.h"
#include "ummu/chunk_account.h"               /* ummu_host_unmap_range / ummu_chunk_release（D2/R-06） */
#include "abi/usercall_abi.h"        /* EINVAL / EISDIR / ENOSPC / ENOMEM / EFBIG */
#include "util/lock.h"               /* spinlock_interrupt_about_guard */

namespace {

constexpr uint64_t kPageSize = TMPFS_PAGE_SIZE;
constexpr uint64_t kPageMask = kPageSize - 1;
/* 一次从树里摘多少条再放锁回收：for_each 期间禁止 erase，故先收集后摘。 */
constexpr unsigned kEraseBatch = 16;

/* ── 计费（nr_pages，唯一口径 = sb->s_lock）────────────────────────────
 * D11：nr_pages 记「逻辑 4K 页」总量 = 驻留 + 已换出。新建逻辑 chunk 时
 * 先预占 +1，失败回滚；摘除逻辑 chunk 时 -1。 */
bool pages_reserve_one(inode_t* ino)
{
    if (!ino->i_sb || !ino->i_sb->s_fs_info) return false;
    spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
    tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;
    if (info->nr_pages >= info->max_pages) return false;
    ++info->nr_pages;
    return true;
}

void pages_release_one(inode_t* ino)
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

/* 查树并 pin；调用方持 host.lock。
 *   · 命中 RESIDENT && !kOnDma → pin++，*out = c，返回 0；
 *   · 未命中（洞）   → *out = nullptr，返回 0；
 *   · 命中非驻留/在途 → 返回 1（*need_resolve=true；绝不把 real_address 当物理帧）；
 *   · BORROWED / 坏记录 → 返回 -EIO（tmpfs 树不应出现 alias）。 */
int find_pin_locked(inode_t* ino, uint64_t page_off, chunk** out,
                    bool* need_resolve)
{
    *out = nullptr;
    if (need_resolve) *need_resolve = false;
    chunk* c = ino->tree.pages.find(page_off);
    if (c == nullptr) return 0;
    if (c->state() == ummu::chunk_state::resident && c->real_address != 0 &&
        !c->has_flag(ummu::chunk_flags::kOnDma)) {
        ++c->pin_count;
        chunk_mark_accessed(c);
        *out = c;
        return 0;
    }
    if (c->state() == ummu::chunk_state::borrowed) return -EIO;
    if (need_resolve) *need_resolve = true;
    return 1;
}

/* page_wait/swap-in 失败向 tmpfs 访问路径的错误归并（保持 -EIO 口径）。 */
int tmpfs_resolve_errno(int wr)
{
    if (wr == -EAGAIN || wr == -EFAULT) return -EIO;
    return wr;
}

void unpin_page_locked(chunk* c)
{
    if (c && c->pin_count > 0) --c->pin_count;
}

/* 放锁 unpin（pin 协议：拿锁 --）。 */
void unpin_page(inode_t* ino, chunk* c)
{
    if (!c) return;
    spinlock_interrupt_about_guard g(ino->host.lock);
    unpin_page_locked(c);
}

/* ── 公共 chunk helper：查 / pin / 建（H-3 收敛点）─────────────────────
 *
 * create=false（read / read_kernel）：
 *   · 命中 RESIDENT → pin 后返回 *out_chunk；
 *   · 洞 → 0 且 *out_chunk = nullptr（调用方按洞填零，不分配/不插树/不计费）；
 *   · 非驻留（SWAPPED/FAULTING/on_dma）→ 调 ummu_host_wait_page_ready 换入/
 *     等待后重查；失败上抛负 errno（-EAGAIN/-EFAULT 归并 -EIO）。
 *
 * create=true（write / fallocate / inode host #PF 页创建）：
 *   · 命中 RESIDENT → 复用，pin 后返回（不清零/不重写/不重复计费）；
 *   · 未命中 → 在 sb->s_lock 下预占 1 个逻辑页名额 → 锁外分配/清零 4K 帧
 *     → 新 chunk{} → host.lock 内二次检查后插入（同键竞争输掉就回滚预占与
 *     帧，改 pin 胜者，不重复计费）；重查命中非驻留则释放本次分配与预占，
 *     回顶等待/换入后重查；
 *   · within_size=true（仅 inode host #PF）：插入前在 `i_lock > host.lock`
 *     内复核 `page_off < i_size`（与 truncate 缩小收敛：truncate 先改 i_size
 *     再回收 chunk），越界返回 -ERANGE 并回滚，绝不留下越过新 i_size 的 chunk；
 *   · 失败路径成对：帧 / chunk 记录 / 预占名额全部回收，不留半页。
 *
 * 锁：调用方不得持任何锁进入。sb->s_lock 预占/回滚是独立短临界区，与
 * i_lock / host.lock 永不嵌套（见 LockDiscipline.md）。 */
int tmpfs_chunk_get(inode_t* ino, uint64_t page_off, bool create,
                    bool within_size, chunk** out_chunk)
{
    *out_chunk = nullptr;

    for (;;) {
        /* 快路径：host.lock 内查 + pin；SWAPPED/FAULTING/on_dma 走公共
         * ummu_host_wait_page_ready（被动换入/等待 page_wait 后重查）。 */
        bool need_resolve = false;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            const int rc = find_pin_locked(ino, page_off, out_chunk,
                                           &need_resolve);
            if (rc < 0) return rc;
            if (*out_chunk != nullptr) return 0;
        }
        if (need_resolve) {
            const int wr = ummu_host_wait_page_ready(&ino->host, page_off);
            if (wr < 0) return tmpfs_resolve_errno(wr);
            continue;
        }
        if (!create) return 0;   /* 洞：不分配 */

        /* 预占逻辑容量（D11：新建逻辑页才 +1；失败成对回滚）。 */
        if (!pages_reserve_one(ino)) return -ENOSPC;
        bool reserved = true;
        auto rollback = [&]() {
            if (reserved) {
                pages_release_one(ino);
                reserved = false;
            }
        };

        /* 帧分配 + 清零 + 记录构造全部在锁外（禁止持 host.lock 做重活）。 */
        const uint64_t pa = tmpfs_frame_alloc();
        if (pa == 0) {
            rollback();
            return -ENOMEM;
        }
        void* va = tmpfs_frame_map(pa);
        if (!va) {
            tmpfs_frame_free(pa);
            rollback();
            return -ENOMEM;
        }
        __builtin_memset(va, 0, kPageSize);   /* 帧是字节区 */

        chunk* nc = new chunk{};
        if (!nc) {
            tmpfs_frame_free(pa);
            rollback();
            return -ENOMEM;
        }
        nc->real_address  = pa;
        nc->set_order(0);
        nc->set_state(ummu::chunk_state::resident);
        /* 0.2.2.5 S1 不变量：新建页内容已就绪（清零/读入）即置 kUptodate；
         * 若插入竞争失败随后 delete，不影响树。首次访问置 kAccessed。 */
        nc->add_flag(ummu::chunk_flags::kUptodate |
                     ummu::chunk_flags::kAccessed);

        enum class ins_t { fresh, present, nonresident, bad_size, failed };
        ins_t what = ins_t::failed;
        chunk* winner = nullptr;

        if (within_size) {
            /* #PF 插入与 truncate 缩小的收敛：i_lock > host.lock（已登记锁序）。
             * 复核与插入在同一临界区，truncate 要么在之前改了 i_size（这里拒绝），
             * 要么在之后拿到 i_lock 再回收（release pass 会摘掉本 chunk）。 */
            spinlock_interrupt_about_guard ig(ino->i_lock);
            const uint64_t size = ino->i_size;
            spinlock_interrupt_about_guard g(ino->host.lock);
            if (page_off >= size) {
                what = ins_t::bad_size;
            } else {
                chunk* again = ino->tree.pages.find(page_off);
                if (again != nullptr) {
                    if (again->state() == ummu::chunk_state::resident &&
                        again->real_address != 0 &&
                        !again->has_flag(ummu::chunk_flags::kOnDma)) {
                        ++again->pin_count;
                        chunk_mark_accessed(again);
                        winner = again;
                        what = ins_t::present;
                    } else {
                        what = ins_t::nonresident;
                    }
                } else if (ino->tree.pages.insert(page_off, nc)) {
                    ummu::chunk_account::note_inserted(ino->host.klass, nc);
                    nc->pin_count = 1;
                    winner = nc;
                    what = ins_t::fresh;
                }
            }
        } else {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* again = ino->tree.pages.find(page_off);
            if (again != nullptr) {
                if (again->state() == ummu::chunk_state::resident &&
                    again->real_address != 0 &&
                    !again->has_flag(ummu::chunk_flags::kOnDma)) {
                    ++again->pin_count;
                    chunk_mark_accessed(again);
                    winner = again;
                    what = ins_t::present;
                } else {
                    what = ins_t::nonresident;
                }
            } else if (ino->tree.pages.insert(page_off, nc)) {
                ummu::chunk_account::note_inserted(ino->host.klass, nc);
                nc->pin_count = 1;
                winner = nc;
                what = ins_t::fresh;
            }
        }

        if (what == ins_t::fresh) {
            reserved = false;   /* 预占转为持久计费 */
            *out_chunk = winner;
            return 0;
        }

        /* 未入树：记录、帧、预占名额成对回收（present 时胜者已在树里且已计费）。 */
        delete nc;
        tmpfs_frame_free(pa);
        rollback();

        if (what == ins_t::present) {
            *out_chunk = winner;   /* 胜者已 pin，无需重复计费 */
            return 0;
        }
        if (what == ins_t::nonresident) {
            continue;   /* 期间出现 SWAPPED/FAULTING/on_dma：回顶换入/等待重查 */
        }
        if (what == ins_t::bad_size) return -ERANGE;
        return -ENOMEM;
    }
}

/* S3a：源 chunk 释放前守卫。borrow_count>0（仍被 BORROWED alias 借用）或
 * pin_count>0（DMA/#PF 在途引用）时不得摘除/释放源帧；本轮跳过，留给后续
 * 失效/回收操作重试（禁止先 free 后报错/UAF）。 */
bool chunk_releasable(const chunk& c)
{
    if (c.borrow_count != 0 || c.pin_count != 0) return false;
    /* 0.2.3 阶段 4：在途 kOnDma / FAULTING 不摘除。truncate/punch 在锁外
     * 对非 RESIDENT busy（swapoff latch 的 SWAPPED+kOnDma / FAULTING）走
     * ummu_chunk_release_wait 等落地后重试；IF=0 与 RESIDENT+kOnDma 写回/
     * 换出在途仍按 defer 语义保留，pin/borrow 始终跳过。 */
    if (chunk_is_busy(c)) return false;
    return true;
}

/* S4：源 inode 失效/回收期间的借闸（i_lock 保护，锁序不变）。
 * 持闸时 private_file_borrow_alias 复核到 i_borrow_hold>0 会回退私有复制，
 * 因此 punch/reclaim 期间不会有新 alias 绑定到即将释放/零化的源页；已有
 * alias 由 invalidate_borrowed 撤 PTE/摘记录。 */
struct inode_borrow_gate {
    inode_t* ino = nullptr;
    explicit inode_borrow_gate(inode_t* i) : ino(i) {
        if (ino != nullptr) {
            spinlock_interrupt_about_guard g(ino->i_lock);
            __atomic_add_fetch(&ino->i_borrow_hold, 1u, __ATOMIC_ACQ_REL);
        }
    }
    ~inode_borrow_gate() {
        if (ino != nullptr) {
            spinlock_interrupt_about_guard g(ino->i_lock);
            uint32_t cur = __atomic_load_n(&ino->i_borrow_hold,
                                           __ATOMIC_ACQUIRE);
            while (cur > 0 &&
                   !__atomic_compare_exchange_n(&ino->i_borrow_hold, &cur,
                                                cur - 1u, false,
                                                __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE)) {
            }
        }
    }
    inode_borrow_gate(const inode_borrow_gate&) = delete;
    inode_borrow_gate& operator=(const inode_borrow_gate&) = delete;
};

/* 摘掉页索引键 off >= start_off 的 chunk，最多 cap 条，返回条数；
 * out[] 收到被摘下的 chunk*，out_keys[] 收到对应页偏移（释放失败时原键
 * 放回树里用；仍持有帧，锁外回收）。
 *
 * for_each 遍历期间不得 erase（page_index.h），所以先收集再逐条 erase。
 * 调用方必须持 host.lock；必须已持 i_rwsem(write)（否则遍历中树会被写）。
 * 被借用/钉住的源 chunk 跳过不摘（S3a 安全守卫）。 */
unsigned erase_chunks_ge(inode_t* ino, uint64_t start_off,
                         uint64_t* out_keys, chunk** out, unsigned cap)
{
    uint64_t keys[kEraseBatch];
    unsigned n = 0;
    if (cap > kEraseBatch) cap = kEraseBatch;
    ino->tree.pages.for_each([&](uint64_t off, chunk& c) {
        if (off < start_off) return true;
        if (!chunk_releasable(c)) return true;
        keys[n] = off;
        out[n++] = &c;
        return n < cap;
    });

    for (unsigned i = 0; i < n; ++i) {
        if (out_keys != nullptr) out_keys[i] = keys[i];
        out[i] = ino->tree.pages.erase(keys[i]);
    }
    return n;
}

/* 0.2.3 阶段 4 释放回调：RESIDENT 帧仍走 tmpfs 的 OS 钩子（宿主单测计数）。 */
void tmpfs_release_resident_frame(void* ctx, chunk* c)
{
    (void)ctx;
    if (c == nullptr) return;
    if (c->state() == ummu::chunk_state::resident && c->real_address != 0) {
        tmpfs_frame_free(c->real_address);
    }
}

/* 公共回收：统一按 chunk.state 分派（RESIDENT 走 tmpfs_frame_free；SWAPPED
 * 解码还槽，绝不把槽编码当物理帧 free；BORROWED 不碰源帧/槽；在途
 * kOnDma/FAULTING 已由 chunk_releasable 守卫延迟）。
 * 调用方**不得**持 host.lock（release helper 可能取 storage.lock/FPA）。
 *
 * fail-closed：ummu_chunk_release 返回负 errno（如 SWAPPED 还槽失败）或
 * deferred_busy 时记录未被删除——这里必须把记录按原 key 放回树里，保持
 * 逻辑容量计数不变并返回错误（deferred_busy 归并为 -EAGAIN）；绝不吞掉
 * 错误或丢记录。成功返回 0 才递减逻辑容量。 */
int release_chunk(inode_t* ino, uint64_t key, chunk* c)
{
    if (!c) return 0;
    ummu_chunk_release_ops ops{};
    ops.free_resident_frame = tmpfs_release_resident_frame;
    ummu_chunk_release_info info{};
    const int rc = ummu_chunk_release(&ino->host, c, &ops, &info);
    if (rc != 0 || info.status != ummu_chunk_release_status::released) {
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            if (ino->tree.pages.find(key) != c)
                (void)ino->tree.pages.insert(key, c);
        }
        return rc != 0 ? rc : -EAGAIN;
    }
    /* D11：逻辑页从有到无（含已换出页）→ 容量 -1。 */
    pages_release_one(ino);
    return 0;
}

/* release_all_ge / release_range 的 in-flight 等待策略。
 *
 * · wait_swapped_busy（truncate / punch_hole）：只等待**非 RESIDENT** 的 busy
 *   项——尤其是 swapoff Phase1 对 SWAPPED chunk 置的 kOnDma latch（以及换入/
 *   FAULTING 在途）。这些项在操作返回后才落地会变成新的 RESIDENT/SWAPPED 记录，
 *   若本轮跳过就会在 swapoff 提交后残留 RESIDENT 页（超出 i_size / 已打洞区间）
 *   且无人回收。线程态 IF=1 时锁外走 ummu_chunk_release_wait（page_wait 序数法）
 *   等落地后重试释放；IF=0 无法睡眠时只能延迟（保留旧 defer 语义）。
 *   被 pin / 被借用、以及 RESIDENT+kOnDma（写回/换出在途）仍按既有语义本轮
 *   跳过，不阻塞调用方（h3G 口径）。
 * · wait_all_busy（inode 销毁收尾）：等待任意 chunk_is_busy，IF=0 返回 -EAGAIN；
 *   收尾仍有 pin/borrow/busy 残留时返回 -EBUSY。 */
enum class release_busy_mode : uint8_t {
    wait_swapped_busy = 0,
    wait_all_busy = 1,
};

/* 在 [start_off, end_off) 内找第一个需要按 mode 等待的 busy chunk（只短持
 * host.lock 快照，调用方锁外等待）。 */
bool find_waitable_busy_off(inode_t* ino, uint64_t start_off, uint64_t end_off,
                            release_busy_mode mode, uint64_t* out_off)
{
    uint64_t found_off = 0;
    bool found = false;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        ino->tree.pages.for_each([&](uint64_t off, chunk& c) {
            if (off < start_off || off >= end_off) return true;
            if (!chunk_is_busy(c)) return true;
            if (mode == release_busy_mode::wait_swapped_busy &&
                c.state() == ummu::chunk_state::resident) {
                return true;   /* RESIDENT+kOnDma 写回/换出在途：保留既有 defer */
            }
            found_off = off;
            found = true;
            return false;
        });
    }
    if (found && out_off != nullptr) *out_off = found_off;
    return found;
}

/* 摘 + 释放一批（先把树锁住摘完，再锁外回收，避免 host.lock → FPA/s_lock 嵌套）。
 * 等待策略见 release_busy_mode：等待一律在 host.lock 之外做。
 *
 * 返回：
 *   0        收口完成（wait_swapped_busy 允许仍有被 pin/borrow/RESIDENT-busy 暂留项）；
 *   负 errno 首个错误：释放失败（SWAPPED 还槽失败等，记录已放回树中）或
 *            等待失败（wait_all_busy 下 IF=0 -EAGAIN）；out_remaining 非空时写入
 *            start_off 之后树中残留条目数（含失败放回项/暂留项）。 */
int release_all_ge(inode_t* ino, uint64_t start_off, release_busy_mode mode,
                   uint64_t* out_remaining = nullptr)
{
    int first_err = 0;
    for (;;) {
        uint64_t keys[kEraseBatch];
        chunk* batch[kEraseBatch];
        unsigned n;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            n = erase_chunks_ge(ino, start_off, keys, batch, kEraseBatch);
        }
        if (n == 0) {
            uint64_t busy_off = 0;
            if (!find_waitable_busy_off(ino, start_off, UINT64_MAX, mode,
                                        &busy_off)) {
                break;
            }
            if (mode == release_busy_mode::wait_swapped_busy &&
                !local_irq_enabled()) {
                break;   /* IF=0：不得睡眠，按延迟语义保留 */
            }
            const int wr = ummu_chunk_release_wait(&ino->host, busy_off);
            if (wr < 0) {
                first_err = wr;
                break;
            }
            continue;
        }
        for (unsigned i = 0; i < n; ++i) {
            const int rc = release_chunk(ino, keys[i], batch[i]);
            if (rc != 0) {
                first_err = rc;
                break;
            }
        }
        if (first_err != 0) break;
    }

    uint64_t remaining = 0;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        ino->tree.pages.for_each([&](uint64_t off, chunk&) {
            if (off >= start_off) ++remaining;
            return true;
        });
    }
    if (out_remaining != nullptr) *out_remaining = remaining;
    if (first_err != 0) return first_err;
    if (mode == release_busy_mode::wait_all_busy && remaining != 0) {
        return -EBUSY;
    }
    return 0;
}

/* ── M6-1 fallocate 的区间工具 ─────────────────────────────────────────── */

/* 摘掉页索引键 off ∈ [start_off, end_off) 的 chunk，最多 cap 条。
 * 与 erase_chunks_ge 同一形状：先收集再 erase（for_each 期间禁止 erase）。
 * 调用方必须持 host.lock，且必须已持 i_rwsem(write)。 */
unsigned erase_chunks_in(inode_t* ino, uint64_t start_off, uint64_t end_off,
                         uint64_t* out_keys, chunk** out, unsigned cap)
{
    uint64_t keys[kEraseBatch];
    unsigned n = 0;
    if (cap > kEraseBatch) cap = kEraseBatch;
    ino->tree.pages.for_each([&](uint64_t off, chunk& c) {
        if (off < start_off || off >= end_off) return true;
        if (!chunk_releasable(c)) return true;
        keys[n] = off;
        out[n++] = &c;
        return n < cap;
    });

    for (unsigned i = 0; i < n; ++i) {
        if (out_keys != nullptr) out_keys[i] = keys[i];
        out[i] = ino->tree.pages.erase(keys[i]);
    }
    return n;
}

/* 释放 [start_off, end_off) 内的整页；帧与计费在 host.lock 外回收。
 * 失败（如 SWAPPED 还槽失败）立即返回负 errno，记录已由 release_chunk
 * 放回树中，不吞错误。
 *
 * punch 与 truncate 同口径：对本区间的非 RESIDENT busy（swapoff latch 的
 * SWAPPED+kOnDma / FAULTING）在锁外等 page_wait 落地后重试，避免 swapoff
 * 提交后留下 RESIDENT 残留页；IF=0 不睡眠（延迟跳过）。pin/borrow 与
 * RESIDENT+kOnDma 仍按既有语义跳过。 */
int release_range(inode_t* ino, uint64_t start_off, uint64_t end_off)
{
    for (;;) {
        uint64_t keys[kEraseBatch];
        chunk* batch[kEraseBatch];
        unsigned n;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            n = erase_chunks_in(ino, start_off, end_off, keys, batch,
                                kEraseBatch);
        }
        if (n == 0) {
            uint64_t busy_off = 0;
            if (!find_waitable_busy_off(ino, start_off, end_off,
                                        release_busy_mode::wait_swapped_busy,
                                        &busy_off)) {
                return 0;
            }
            if (!local_irq_enabled()) return 0;   /* IF=0：不得睡眠 */
            const int wr = ummu_chunk_release_wait(&ino->host, busy_off);
            if (wr != 0) return wr;
            continue;
        }
        for (unsigned i = 0; i < n; ++i) {
            const int rc = release_chunk(ino, keys[i], batch[i]);
            if (rc != 0) return rc;
        }
    }
}

/* 把 [start, end) 的字节清零；**只动已存在的 RESIDENT 页**（洞保持洞，不分配）。
 * 每页 pin → 放锁 memset → 再上锁 unpin，禁止持 host.lock 做长拷贝。 */
void zero_range(inode_t* ino, uint64_t start, uint64_t end)
{
    uint64_t cur = start;
    while (cur < end) {
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page  = cur - page_off;
        uint64_t       n        = kPageSize - in_page;
        if (n > end - cur) n = end - cur;

        chunk* c = nullptr;
        /* 非驻留/在途由 tmpfs_chunk_get 走被动换入/等待后返回 RESIDENT，
         * 再零化（零化已有逻辑页不占新容量）。 */
        const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/false,
                                       /*within_size=*/false, &c);
        if (rc != 0) {
            /* 换入/等待失败：跳过本页（由上层错误路径/后续访问处理）。 */
        } else if (c != nullptr) {
            void* va = tmpfs_frame_map(c->real_address);
            if (va) {
                __builtin_memset(static_cast<uint8_t*>(va) + in_page, 0, n);
            }
            unpin_page(ino, c);
        }
        cur += n;
    }
}

/* 分配并插入一个**清零**的页（fallocate 的预分配单元）。
 * 统一走公共 helper：capacity 预占/失败回滚与 write/#PF 同一口径；命中已有
 * RESIDENT 页时复用并 pin（这里立即 unpin，不清零/不重复计费）。
 * 成功 0，失败负 errno（-ENOMEM / -ENOSPC / -EIO）。 */
int alloc_zero_page(inode_t* ino, uint64_t page_off)
{
    chunk* c = nullptr;
    const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/true,
                                   /*within_size=*/false, &c);
    if (rc != 0) return rc;
    if (c) unpin_page(ino, c);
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

/* D2/R-06：释放前先按 rmap 反查清映射 PTE / 失效 TLB / 扣 map_count。
 * 失败时不得先 free 后报错（R-09）；返回负 errno（当前映射 -EIO）。 */
int unmap_host_pages(inode_t* ino, uint64_t start_off, uint64_t end_off)
{
    ummu_unmap_result ur{};
    const int k = ummu_host_unmap_range(&ino->host, start_off, end_off, &ur);
    if (k < 0) return -static_cast<int>(EIO);
    return 0;
}

/* S3a：撤私有映射 BORROWED 借用 PTE + 删除 alias/归还 borrow_count；
 * 保留已 CoW 的 owned 私有页（D4）。失败时返回 -EIO 且不得释放源帧。 */
int invalidate_borrowed_pages(inode_t* ino, uint64_t start_off,
                              uint64_t end_off)
{
    const int k = vfs_private_invalidate_borrowed_range(ino, start_off, end_off);
    if (k < 0) return -static_cast<int>(EIO);
    return 0;
}

/* PUNCH_HOLE|KEEP_SIZE：释放区间内的整页，零化首尾页的 [off, end) 子区间；
 * i_size 不变（由调用方保证）。释放整页前先清映射 PTE/TLB（D2/D3），并
 * 撤掉相交页的 BORROWED 借用（保守按页对齐，S3a；owned 页保留 D4）。 */
int punch_hole(inode_t* ino, uint64_t off, uint64_t end)
{
    /* S4：先关闸禁止新建借用，串行化 punch 与 alias 建立（i_lock 内复核）。
     * 闸门覆盖 invalidate → release → 零化整段，失败路径也由 RAII 释放。 */
    inode_borrow_gate gate(ino);
    const uint64_t first_full   = page_ceil(off);
    const uint64_t last_full_end = end & ~kPageMask;

    if (first_full < last_full_end) {
        const int urc = unmap_host_pages(ino, first_full, last_full_end);
        if (urc != 0) return urc;
        const int irc = invalidate_borrowed_pages(ino, off, end);
        if (irc != 0) return irc;
        const int rrc = release_range(ino, first_full, last_full_end);
        if (rrc != 0) return rrc;
    } else {
        /* 区间内没有完整页（可能跨一个页边界）：整段就地零化。
         * 零化也会改源页内容，因此页内借用 alias 也要先撤掉。 */
        const int irc = invalidate_borrowed_pages(ino, off, end);
        if (irc != 0) return irc;
    }
    /* 统一零化 [off, end)：洞页（已释放）是 no-op；边缘页与因 pin_count>0
     * 被 release_range 暂留的整页会被清零，保证绝不残留旧数据。 */
    zero_range(ino, off, end);
    return 0;
}

} // namespace

/* ════════════════════════════════════ read ═══════════════════════════ */

int64_t tmpfs_pages_read(inode_t* ino, uint64_t off, void* kbuf, uint64_t len)
{
    if (!ino) return -EINVAL;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL;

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

        chunk* c = nullptr;
        /* create=false：洞不分配；命中非驻留由 helper 换入/等待后重查。 */
        const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/false,
                                       /*within_size=*/false, &c);
        if (rc != 0) return rc;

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
            unpin_page(ino, c);
        } else {
            /* 洞：读为零，不分配（§3.9 硬约束 2）。 */
            __builtin_memset(dst + done, 0, n);
        }

        done += n;
    }

    stamp_atime(ino);
    return static_cast<int64_t>(want);
}

/* ═══════════════════════════════ H-2/H-3 读接口 ═══════════════════════ */

/* Inode host 的页缓存 miss 逻辑页创建回调（H-3 / D11）：
 * 与 write / fallocate 共用 tmpfs_chunk_get(create=true)，并在插入前原子
 * 复核 i_size（within_size=true），把「容量预占 + 帧分配 + 插树 + pin」与
 * 失败回滚收敛到同一 helper。成功返回已 pin 的 RESIDENT chunk；失败返回
 * nullptr 并写 *out_errno（负 errno）。 */
chunk* tmpfs_page_miss_alloc(inode_t* ino, uint64_t page_off, int* out_errno)
{
    if (out_errno) *out_errno = 0;
    if (!ino || !out_errno || (page_off & kPageMask) != 0) {
        if (out_errno) *out_errno = -static_cast<int>(EINVAL);
        return nullptr;
    }
    if (SPARROW_S_ISDIR(ino->i_mode)) {
        *out_errno = -static_cast<int>(EISDIR);
        return nullptr;
    }

    chunk* c = nullptr;
    const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/true,
                                   /*within_size=*/true, &c);
    if (rc != 0) {
        *out_errno = rc;
        return nullptr;
    }
    if (c == nullptr) {
        *out_errno = -static_cast<int>(ENOMEM);
        return nullptr;
    }
    return c;
}

/* 无副作用区间读（§5.6.2 / §5.6.3）：
 *   · 只经公共 helper 查/pin RESIDENT 页，洞填 0：不分配源页、不插树、
 *     不动 nr_pages；非驻留由 helper 被动换入/等待已有页后重查（不新建逻辑页）；
 *   · 不修改源页内容/状态/时间戳（连 atime 也不更新）；
 *   · 锁纪律同 read：host.lock 内只查树/pin/unpin，memcpy 在锁外。 */
int64_t tmpfs_read_kernel(inode_t* ino, uint64_t off, void* kbuf,
                          uint64_t len)
{
    if (!ino) return -EINVAL;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL;
    if (off > ~0ull - len) return -EFBIG;   /* off + len 溢出（防御） */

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
        const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/false,
                                       /*within_size=*/false, &c);
        if (rc != 0) {
            return rc;   /* 换入/等待失败；已有逻辑页换入不占新容量 */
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
            unpin_page(ino, c);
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
    if (!ino) return -EINVAL;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR;
    if (len == 0) return 0;
    if (!kbuf) return -EINVAL;
    if (off > ~0ull - len) return -EFBIG;   /* off + len 溢出 */

    if (!ino->i_sb || !ino->i_sb->s_fs_info) return -EINVAL;
    tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;

    const uint64_t end        = off + len;
    const uint64_t first_page = off & ~kPageMask;
    const uint64_t last_page  = (end - 1) & ~kPageMask;

    /* 预算预扫：按「逻辑缺失页」（find(po)==nullptr）计数，口径与 helper 的
     * 预占一致；先和 max_pages 比一次，ENOSPC 在写任何字节之前返回。
     * 已存在但 SWAPPED/在途的逻辑页不占新容量（不计数），由 chunk_get 换入。 */
    uint64_t missing = 0;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        uint64_t po = first_page;
        for (;;) {
            chunk* c = ino->tree.pages.find(po);
            if (c == nullptr) ++missing;
            if (po == last_page) break;
            po += kPageSize;
        }
    }
    if (missing != 0) {
        spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
        if (info->nr_pages >= info->max_pages ||
            missing > info->max_pages - info->nr_pages) {
            return -ENOSPC;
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
        const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/true,
                                       /*within_size=*/false, &c);
        if (rc != 0) return rc;

        void* va = tmpfs_frame_map(c->real_address);
        if (va) {
            __builtin_memcpy(static_cast<uint8_t*>(va) + in_page, src + done, n);
        }

        unpin_page(ino, c);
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
    if (!ino) return -EINVAL;
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR;

    uint64_t old_size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        old_size = ino->i_size;
    }

    if (new_size < old_size) {
        /* S4：truncate 窗口内同步关借闸（新 alias 复核 i_borrow_hold；
         * i_size 已改也拒绝越界页，双保险且不加新锁）。 */
        inode_borrow_gate gate(ino);
        /* H-3 truncate 缩小与在途 #PF 收敛（§5.6.1）：
         * 先把 i_size 降到 new_size，再回收 >= keep_end 的 chunk。
         * 这样 #PF 的 within_size 插入（i_lock > host.lock 复核）要么看到新
         * i_size 直接拒绝，要么在更新之前插入、随后被这里的 release 回收。 */
        uint64_t keep_end = new_size;
        if (new_size <= ~0ull - kPageMask) keep_end = (new_size + kPageMask) & ~kPageMask;

        {
            spinlock_interrupt_about_guard g(ino->i_lock);
            ino->i_size = new_size;
        }

        /* D2 严格顺序：i_size 已改 → 沿 rmap 反查 binding 清 PTE + 失效 TLB
         * 扣 map_count → S3a 撤私有映射 BORROWED 借用（保留 owned D4）→
         * 最后才 release_all_ge 归还帧。清表/撤借失败时不释放帧
         * （R-09：不得先 free 后报错），i_size 已生效，越界页由 #PF 拒绝。 */
        const int urc = unmap_host_pages(ino, keep_end, UINT64_MAX);
        if (urc != 0) return urc;

        const int irc = invalidate_borrowed_pages(ino, keep_end, UINT64_MAX);
        if (irc != 0) return irc;

        const int rrc = release_all_ge(
            ino, keep_end, release_busy_mode::wait_swapped_busy);
        if (rrc != 0) return rrc;

        /* 页内零化 [new_size, page_end)：否则 truncate 再增长会暴露旧数据。 */
        const uint64_t in_page = new_size & kPageMask;
        if (in_page != 0) {
            const uint64_t page_off = new_size & ~kPageMask;
            chunk* c = nullptr;
            const int rc = tmpfs_chunk_get(ino, page_off, /*create=*/false,
                                           /*within_size=*/false, &c);
            if (rc != 0) {
                /* 换入/等待失败：跳过页尾零化。 */
            } else if (c != nullptr) {
                void* va = tmpfs_frame_map(c->real_address);
                if (va) {
                    __builtin_memset(static_cast<uint8_t*>(va) + in_page, 0,
                                     kPageSize - in_page);
                }
                unpin_page(ino, c);
            }
        }
    } else {
        {
            spinlock_interrupt_about_guard g(ino->i_lock);
            ino->i_size = new_size;   /* 扩大 = 稀疏洞，不预分配 */
        }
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
 * ENOSPC 预判：按 [off, off+len) 数出**逻辑缺失页数**（find(po)==nullptr），
 * 在分配任何页之前与 `max_pages - nr_pages` 一次比较；不足直接 -ENOSPC，
 * 不存在半分配回滚。每页实际分配走公共 helper（创建成功时预占 +1），
 * 已有 RESIDENT 页复用、不清零/不重写/不重复计费；命中非驻留由 helper
 * 换入/等待后重查复用。 */
int tmpfs_fallocate(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len)
{
    if (!ino) return -EINVAL;
    if (len == 0) return -EINVAL;                  /* Linux：len 0 → EINVAL */
    if (off > ~0ull - len) return -EFBIG;          /* off + len 溢出 */
    if (SPARROW_S_ISDIR(ino->i_mode)) return -EISDIR;

    if (mode & FALLOC_FL_PUNCH_HOLE) {
        if (mode != (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) {
            return -EOPNOTSUPP;   /* PUNCH 必须带 KEEP_SIZE */
        }
        const int prc = punch_hole(ino, off, off + len);
        if (prc != 0) return prc;
        stamp_mtime_ctime(ino);
        return 0;
    }

    if (mode != 0 && mode != FALLOC_FL_KEEP_SIZE) return -EOPNOTSUPP;

    if (!ino->i_sb || !ino->i_sb->s_fs_info) return -EINVAL;
    tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;

    const uint64_t end        = off + len;
    const uint64_t first_page = off & ~kPageMask;
    const uint64_t last_page  = (end - 1) & ~kPageMask;

    /* 预算预扫：数出逻辑缺失页数，一次性对账（同 tmpfs_pages_write 的口径）。 */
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
            return -ENOSPC;
        }
    }

    /* 逐页走公共 helper：缺失页分配清零并计费；已有 RESIDENT 页复用
     * （pin 后立即 unpin，不清零/不重写/不重复计费）；非驻留由 helper
     * 换入/等待后重查。 */
    uint64_t po = first_page;
    for (;;) {
        chunk* c = nullptr;
        const int rc = tmpfs_chunk_get(ino, po, /*create=*/true,
                                       /*within_size=*/false, &c);
        if (rc != 0) return rc;   /* -ENOMEM / -ENOSPC / -EIO */
        if (c) unpin_page(ino, c);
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

int tmpfs_pages_release_all(inode_t* ino, uint64_t* out_remaining)
{
    if (out_remaining != nullptr) *out_remaining = 0;
    if (!ino) return -EINVAL;
    /* S4 reclaim 收口：先关借闸并撤全范围 BORROWED 借用（D4 只撤借用页），
     * 再释放源帧；在途 kOnDma/FAULTING 由 release_all_ge(wait_all_busy)
     * 在线程态 IF=1 等 page_wait 落地后再回收。任何一步失败都 fail-closed：
     * 记录保留在 tree.pages、容量计数不变，并返回负 errno/残留数。 */
    inode_borrow_gate gate(ino);
    const int irc = vfs_private_invalidate_borrowed_range(ino, 0, UINT64_MAX);
    uint64_t remaining = 0;
    const int rc = release_all_ge(
        ino, 0, release_busy_mode::wait_all_busy, &remaining);
    if (out_remaining != nullptr) *out_remaining = remaining;
    if (irc != 0) return irc;
    return rc;
}
