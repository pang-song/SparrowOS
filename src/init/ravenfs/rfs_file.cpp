/**
 * rfs_file.cpp — 文件数据面：inline / direct / extent 的 pwrite / pread /
 *                punch_hole / truncate 全语义（W5 inline+direct，W6 extent）
 *
 * 对照实现（只读参考，不复制类）：
 *   ravenfs/juvenile_god/direct_file_ops.cpp
 *     · ftype()                    → file_shape_of()
 *     · df_pipeline() phase1/3/4   → 本文件的 inline 迁出 / direct 原地写 /
 *                                    尾锚定扩尾 / 新 run 重拷 / extent 物化
 *     · dfprealloc_and_plan()      → alloc_holes()（树内逐洞规划 + 锚定/软分配）
 *     · direct_file_pread()        → file_pread()
 *     · direct_file_punch_hole()   → file_punch_hole()
 *     · direct_file_trunacate()    → file_truncate()
 *     · file_data_release()        → extent_release_tree() + pending 账本
 *   树操作：rfs_extent.{h,cpp}（map / unmap / walk / split / balance）
 *   盘结构真值：<ravenfs/disk_struct_v2.0.h>
 *
 * 本层只改句柄里的 inode 映像；数据块与树节点立即落盘，inode 由 entity close/析构
 * 提交。失败一律先回滚本次分配/映射再返回，句柄 inode 保持旧语义（树根若因分裂/
 * 收缩变化，句柄映像跟着改成当前根——映射内容与失败前逐块一致）。
 *
 * freestanding 纪律（宪法 §3）：只用 __builtin_memcpy / __builtin_memset，
 * 不用 __builtin_memmove（W3 实测会落成 libc memmove，init.elf 链接失败）。
 * 本文件的拷贝区间互不重叠，普通 memcpy 语义足够（树内搬移见 rfs_extent.cpp）。
 */
#include "init/ravenfs/rfs_file.h"
#include "init/ravenfs/rfs_extent.h"

namespace rfs {

/* ════════════════════════════════════════════════════════════════
 * pending_frees — 延迟释放账本（inode 提交后才 free，draft §5.1）
 * ════════════════════════════════════════════════════════════════ */
bool pending_frees::grow()
{
    const uint32_t nc = (cap_ == 0) ? 32 : (cap_ * 2);
    pending_free* nv = static_cast<pending_free*>(
        rfs_heap_alloc(heap_, (uint64_t)nc * sizeof(pending_free)));
    if (nv == nullptr) return false;
    for (uint32_t i = 0; i < n_; ++i) nv[i] = v_[i];
    rfs_heap_free(heap_, v_);
    v_   = nv;
    cap_ = nc;
    return true;
}

bool pending_frees::add(uint64_t ino, uint64_t base, uint64_t blocks)
{
    if (blocks == 0) return true;
    if (n_ == cap_ && !grow()) return false;
    v_[n_].ino    = ino;
    v_[n_].base   = base;
    v_[n_].blocks = blocks;
    ++n_;
    return true;
}

void pending_frees::flush(mount& m, uint64_t ino)
{
    uint32_t w = 0;
    for (uint32_t i = 0; i < n_; ++i) {
        if (v_[i].ino == ino) {
            (void)m.blk_alloc_.free_run(v_[i].base, v_[i].blocks);
        } else {
            v_[w++] = v_[i];
        }
    }
    n_ = w;
}

void pending_frees::drop()
{
    rfs_heap_free(heap_, v_);
    v_   = nullptr;
    n_   = 0;
    cap_ = 0;
}

uint64_t pending_frees::blocks_for(uint64_t ino) const
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n_; ++i)
        if (v_[i].ino == ino) sum += v_[i].blocks;
    return sum;
}

namespace {

constexpr uint64_t fb          = fs_block_bytes;          /* 4096 */
constexpr uint64_t inline_cap  = file_inline_capacity;    /* 160  */

inline uint64_t ceil_blocks(uint64_t bytes)
{
    return bytes / fb + ((bytes % fb) != 0 ? 1u : 0u);
}

inline uint64_t min_u64(uint64_t a, uint64_t b) { return (a < b) ? a : b; }
inline uint64_t max_u64(uint64_t a, uint64_t b) { return (a > b) ? a : b; }

/// PTR_INVALID 的两种历史写法：全 1（mkfs）与低 52 位全 1（god 比较口径）
inline bool ptr_is_invalid(uint64_t v)
{
    return v == PTR_INVALID || v == (uint64_t)(PTR_INVALID & RFS_MASK52);
}

inline uint64_t extent_phys_of(const extent_t& e) { return RFS_PTR_ADDR(e.block_base); }

inline extent_t make_extent(uint64_t fblk, uint64_t len, uint64_t phys)
{
    extent_t e{};
    e.fblkbase = fblk;
    e.length   = len;
    RFS_PTR_SET_ADDR(e.block_base, phys);
    RFS_PTR_SET_FREE(e.block_base, 0);
    return e;
}

/// 待释放区间：有 inode 身份 → 挂 pending（提交后 free）；否则立即 free
int defer_range(mount& m, uint64_t owner_ino, uint64_t base, uint64_t blocks)
{
    if (blocks == 0) return RC_OK;
    if (owner_ino == 0) return m.blk_alloc_.free_run(base, blocks);
    return m.pending_.add(owner_ino, base, blocks) ? RC_OK : RC_ERR_STATE;
}

/* ── 本次新分配的段（升序，用于零垫底判定 + 回滚）── */
struct seg_list {
    extent_t* v   = nullptr;
    uint32_t  n   = 0;
    uint32_t  cap = 0;
    const heap_env_t* heap = nullptr;
    explicit seg_list(const heap_env_t* h) : heap(h) {}
    ~seg_list() { rfs_heap_free(heap, v); }
    seg_list(const seg_list&) = delete;
    seg_list& operator=(const seg_list&) = delete;

    bool push(const extent_t& e)
    {
        if (n == cap) {
            const uint32_t nc = (cap == 0) ? 8 : (cap * 2);
            extent_t* nv = static_cast<extent_t*>(
                rfs_heap_alloc(heap, (uint64_t)nc * sizeof(extent_t)));
            if (nv == nullptr) return false;
            for (uint32_t i = 0; i < n; ++i) nv[i] = v[i];
            rfs_heap_free(heap, v);
            v = nv;
            cap = nc;
        }
        v[n++] = e;
        return true;
    }
};

/**
 * 在既有 direct run 内把字节域 [from, to) 清零（读-改-写，不碰相邻字节）。
 * from/to 是文件内绝对字节偏移；调用方保证落在 [0, blocks*4096)。
 */
bool zero_direct_range(io& I, uint64_t base, uint64_t from, uint64_t to)
{
    uint8_t blk[fb];
    while (from < to) {
        const uint64_t b   = from / fb;
        const uint64_t lo  = from % fb;
        uint64_t       n   = fb - lo;
        if (n > to - from) n = to - from;
        if (!I.read_block(base + b, blk)) return false;
        __builtin_memset(blk + lo, 0, n);
        if (!I.write_block(base + b, blk)) return false;
        from += n;
    }
    return true;
}

/**
 * 在既有 direct run 的旧块上写用户字节域 [from, to)：
 *   · 整块覆盖 → 走 io.write_blocks 批量直写（不读旧块）；
 *   · 部分块   → 读-改-写（不覆盖块内相邻数据）。
 */
bool write_direct_range(io& I, uint64_t base, uint64_t from, uint64_t to,
                        const uint8_t* src)
{
    uint8_t blk[fb];
    const uint64_t src0 = from;
    while (from < to) {
        const uint64_t b  = from / fb;
        const uint64_t lo = from % fb;
        uint64_t       n  = fb - lo;
        if (n > to - from) n = to - from;

        if (lo == 0 && n == fb) {
            uint64_t run = (to - from) / fb;
            if (!I.write_blocks(base + b, run, src + (from - src0))) return false;
            from += run * fb;
            continue;
        }
        if (!I.read_block(base + b, blk)) return false;
        __builtin_memcpy(blk + lo, src + (from - src0), n);
        if (!I.write_block(base + b, blk)) return false;
        from += n;
    }
    return true;
}

/**
 * 新分配区间 [b0, b1)（物理 base + b）逐块从**零**组装再叠加用户数据：
 *   · 新块未写区必须读 0（direct 态洞零垫底，draft §5.3）；
 *   · 用户写域整块覆盖时批量直写（等价于“零垫底后全块覆盖”，省一次读）。
 */
bool write_new_suffix(io& I, uint64_t base, uint64_t b0, uint64_t b1,
                      uint64_t offset, uint64_t end, const uint8_t* user)
{
    if (b0 >= b1) return true;
    const uint64_t ub0 = offset / fb;
    const uint64_t ub1 = (end - 1) / fb;
    uint8_t blk[fb];

    uint64_t b = b0;
    while (b < b1) {
        const bool pure = (b >= ub0 && b <= ub1 && offset <= b * fb &&
                           end >= (b + 1) * fb);
        if (pure) {
            uint64_t run = 1;
            while (b + run < b1) {
                const uint64_t nb = b + run;
                if (!(nb >= ub0 && nb <= ub1 && offset <= nb * fb &&
                      end >= (nb + 1) * fb))
                    break;
                ++run;
            }
            if (!I.write_blocks(base + b, run, user + (b * fb - offset)))
                return false;
            b += run;
            continue;
        }
        __builtin_memset(blk, 0, fb);
        if (b >= ub0 && b <= ub1) {
            const uint64_t ws = (offset > b * fb) ? offset : b * fb;
            const uint64_t we = (end < (b + 1) * fb) ? end : (b + 1) * fb;
            if (we > ws)
                __builtin_memcpy(blk + (ws - b * fb), user + (ws - offset), we - ws);
        }
        if (!I.write_block(base + b, blk)) return false;
        ++b;
    }
    return true;
}

/**
 * 整段新 run 的内容构建（inline 迁出；direct 增长已改零搬移转 extent，不再整
 * 文件重拷）：
 *   · [0, old_blocks) 旧内容：inline 仅 block0 的前 old_size 字节；direct 逐块
 *     读旧 run（尾块越 EOF 的残留必须清零）；
 *   · 其余块从零开始；用户写域最后叠加。
 *
 * 注：from_inline == false 的旧 direct 分支保留为通用能力，当前 pwrite 已不再
 * 调用（尾被占直接 direct_to_extent，O(1) 映射旧 run）。
 */
struct new_run_plan {
    uint64_t base        = 0;
    uint64_t blocks      = 0;
    bool     from_inline = false;
    const uint8_t* old_inline = nullptr;
    uint64_t old_size    = 0;
    uint64_t old_base    = 0;
    uint64_t old_blocks  = 0;
    uint64_t offset      = 0;
    uint64_t end         = 0;
    const uint8_t* user  = nullptr;
};

bool build_new_run(io& I, const new_run_plan& p)
{
    const uint64_t ub0 = p.offset / fb;
    const uint64_t ub1 = (p.end - 1) / fb;
    uint8_t blk[fb];

    uint64_t b = 0;
    while (b < p.blocks) {
        const bool pure = (b >= ub0 && b <= ub1 && p.offset <= b * fb &&
                           p.end >= (b + 1) * fb);
        if (pure) {
            uint64_t run = 1;
            while (b + run < p.blocks) {
                const uint64_t nb = b + run;
                if (!(nb >= ub0 && nb <= ub1 && p.offset <= nb * fb &&
                      p.end >= (nb + 1) * fb))
                    break;
                ++run;
            }
            if (!I.write_blocks(p.base + b, run, p.user + (b * fb - p.offset)))
                return false;
            b += run;
            continue;
        }

        __builtin_memset(blk, 0, fb);
        if (p.from_inline) {
            if (b == 0 && p.old_size > 0) {
                const uint64_t n = min_u64(p.old_size, inline_cap);
                __builtin_memcpy(blk, p.old_inline, n);
            }
        } else if (b < p.old_blocks) {
            if (!I.read_block(p.old_base + b, blk)) return false;
            if (b + 1 == p.old_blocks && (p.old_size % fb) != 0)
                __builtin_memset(blk + (p.old_size % fb), 0, fb - (p.old_size % fb));
        }
        if (b >= ub0 && b <= ub1) {
            const uint64_t ws = (p.offset > b * fb) ? p.offset : b * fb;
            const uint64_t we = (p.end < (b + 1) * fb) ? p.end : (b + 1) * fb;
            if (we > ws)
                __builtin_memcpy(blk + (ws - b * fb), p.user + (ws - p.offset),
                                 we - ws);
        }
        if (!I.write_block(p.base + b, blk)) return false;
        ++b;
    }
    return true;
}

/* ════════════════════════════════════════════════════════════════
 * extent 数据面辅助（洞分配 / 回滚 / 写域 / 字节清零）
 * ════════════════════════════════════════════════════════════════ */

/**
 * 回滚本次新分配的段（逆序）：先 unmap 恢复树形态，成功后才归还物理块。
 * unmap 失败 → 该段保持“树仍引用 + 块仍 used”（只泄漏，不悬垂）。
 * @return 首个错误码（RC_OK = 全部干净回滚）
 */
int rollback_segments(mount& m, uint64_t* root, uint64_t owner_ino, seg_list* segs,
                      uint32_t from)
{
    int first_err = RC_OK;
    for (uint32_t i = segs->n; i > from; --i) {
        const extent_t e = segs->v[i - 1];
        const int rc = extent_unmap(m, root, owner_ino, e);
        if (rc == RC_OK) {
            (void)m.blk_alloc_.free_run(extent_phys_of(e), e.length);
        } else if (first_err == RC_OK) {
            first_err = rc;
        }
    }
    segs->n = from;
    return first_err;
}

/**
 * map 失败后的撤销：extent_map 在「叶已落盘、收尾（跨叶融合/父链刷新/分裂）
 * 出错」时可能已经让映射生效，所以不能假设它原子。这里按 unmap 幂等撤销：
 *   · unmap 成功 / 记录不存在 → 归还物理块；
 *   · unmap 也失败 → **保留块（泄漏）**，绝不让树指向已 free 的块。
 */
void undo_map(mount& m, uint64_t* root, uint64_t owner_ino, const extent_t& e,
              bool free_phys)
{
    const int rc = extent_unmap(m, root, owner_ino, e);
    if (rc == RC_OK || rc == RC_ERR_NOT_FOUND) {
        if (free_phys) (void)m.blk_alloc_.free_run(extent_phys_of(e), e.length);
    }
}

/**
 * 给逻辑域 [l0, l1) **全部是洞**的区间分配物理块并逐段映射进树。
 *   · anchored = true 时先 occupy_tail 贴住左邻物理尾（物理连续 → map 融合）；
 *   · 其余走 alloc_soft（每次最多 want 块），直到域填满；
 *   · 失败：本次新分配段逆序 unmap + free，返回错误码（树零改动）。
 */
int alloc_map_hole(mount& m, uint64_t* root, uint64_t owner_ino, uint64_t l0,
                   uint64_t l1, bool anchored, uint64_t anchor_phys_end,
                   seg_list* segs)
{
    const uint32_t mark = segs->n;
    uint64_t cur  = l0;
    uint64_t need = l1 - l0;
    bool use_anchor = anchored;

    while (need > 0) {
        if (use_anchor) {
            use_anchor = false;
            uint64_t got = 0;
            const int rc = m.blk_alloc_.occupy_tail(anchor_phys_end - 1, need, &got);
            if (rc == RC_ERR_IO || rc == RC_ERR_STATE) {
                (void)rollback_segments(m, root, owner_ino, segs, mark);
                return rc;
            }
            if (got > 0) {
                extent_t e = make_extent(cur, got, anchor_phys_end);
                const int mrc = extent_map(m, root, owner_ino, e);
                if (mrc != RC_OK) {
                    undo_map(m, root, owner_ino, e, true);
                    (void)rollback_segments(m, root, owner_ino, segs, mark);
                    return mrc;
                }
                if (!segs->push(e)) {
                    undo_map(m, root, owner_ino, e, true);
                    (void)rollback_segments(m, root, owner_ino, segs, mark);
                    return RC_ERR_STATE;
                }
                cur  += got;
                need -= got;
                continue;
            }
            /* occupy 一块都没拿到 → 退回软分配 */
        }

        uint64_t b = 0, got = 0;
        const int rc = m.blk_alloc_.alloc_soft(need, &b, &got);
        if (rc != RC_OK) {
            (void)rollback_segments(m, root, owner_ino, segs, mark);
            return rc;
        }
        extent_t e = make_extent(cur, got, b);
        const int mrc = extent_map(m, root, owner_ino, e);
        if (mrc != RC_OK) {
            undo_map(m, root, owner_ino, e, true);
            (void)rollback_segments(m, root, owner_ino, segs, mark);
            return mrc;
        }
        if (!segs->push(e)) {
            undo_map(m, root, owner_ino, e, true);
            (void)rollback_segments(m, root, owner_ino, segs, mark);
            return RC_ERR_STATE;
        }
        cur  += got;
        need -= got;
    }
    return RC_OK;
}

/**
 * extent 态 pwrite 的规划：扫描 [d0, d1) 中的洞，逐洞分配 + 映射。
 * 左邻记录终点恰等于洞起点 → 锚定左邻物理尾（map 会左融合，减少树条目）。
 *
 * 每轮重新 begin（walk 到 cur）：map 会改写树节点，任何跨调用的扫描缓存都
 * 不可信；重扫一次是 O(log n) 节点读，比“缓存失效判断”可靠。
 */
int alloc_holes(mount& m, uint64_t* root, uint64_t owner_ino, uint64_t d0, uint64_t d1,
                seg_list* segs)
{
    uint64_t cur = d0;
    while (cur < d1) {
        extent_scan sc;
        int rc = sc.begin(m, *root, cur);
        if (rc != RC_OK) return rc;
        extent_t rec{};
        const int r = sc.next(m, &rec);
        if (r < 0) return -r;

        if (r == 0) {                          /* 树尾：剩余全是洞 */
            return alloc_map_hole(m, root, owner_ino, cur, d1, false, 0, segs);
        }
        if (rec.fblkbase > cur) {              /* 记录间隙洞 [cur, rec.start) */
            const uint64_t h1 = min_u64(rec.fblkbase, d1);
            bool anchored = false;
            uint64_t anchor = 0;
            if (cur > 0) {                     /* 左邻 = 覆盖 cur-1 的记录 */
                extent_scan ps;
                rc = ps.begin(m, *root, cur - 1);
                if (rc != RC_OK) return rc;
                extent_t prev{};
                if (ps.next(m, &prev) == 1 &&
                    prev.fblkbase + prev.length == cur) {
                    anchored = true;
                    anchor = extent_phys_of(prev) + prev.length;
                }
            }
            rc = alloc_map_hole(m, root, owner_ino, cur, h1, anchored, anchor, segs);
            if (rc != RC_OK) return rc;
            cur = h1;
            continue;
        }
        const uint64_t e = rec.fblkbase + rec.length;
        cur = (e > cur) ? e : (cur + 1);
    }
    return RC_OK;
}

/**
 * 把用户字节域写进 extent 文件（[d0,d1) 必须已全部映射；洞 = 内部错误）。
 *   · 本次新分配的块：零垫底后叠加（inline 迁出时 block0 先垫旧 inline 内容）；
 *   · 旧块：整块覆盖直写，否则读-改-写。
 * segs 升序，块号升序推进 → 单游标 O(1) 判定“新块”。
 */
int write_extent_domain(mount& m, uint64_t root, uint64_t d0, uint64_t d1,
                        uint64_t offset, uint64_t end, const uint8_t* user,
                        seg_list* segs, bool from_inline, const uint8_t* inline_data,
                        uint64_t old_inline_len)
{
    extent_scan sc;
    int rc = sc.begin(m, root, d0);
    if (rc != RC_OK) return rc;

    uint64_t cur  = d0;
    uint32_t seg_i = 0;
    uint8_t blk[fb];
    extent_t rec{};

    while (cur < d1) {
        const int r = sc.next(m, &rec);
        if (r < 0) return r;
        if (r == 0) return RC_ERR_STATE;           /* 洞未分配 = 规划/映射不自洽 */
        if (rec.fblkbase > cur) return RC_ERR_STATE;

        uint64_t bend = rec.fblkbase + rec.length;
        if (bend > d1) bend = d1;
        const uint64_t rphys = extent_phys_of(rec);

        for (uint64_t b = cur; b < bend; ) {
            while (seg_i < segs->n &&
                   b >= segs->v[seg_i].fblkbase + segs->v[seg_i].length)
                ++seg_i;
            const bool is_new = (seg_i < segs->n && b >= segs->v[seg_i].fblkbase);
            const uint64_t phys = rphys + (b - rec.fblkbase);
            const uint64_t b_off = b * fb;
            const uint64_t ws = (offset > b_off) ? offset : b_off;
            const uint64_t we = (end < b_off + fb) ? end : (b_off + fb);

            if (ws == b_off && we == b_off + fb) {
                /* 整块写：同一 extent 记录内 phys 逐块连续、源也连续 → 聚合成
                 * 一次 write_blocks。否则 1 MiB 追加会退化成 256 条 4K 命令
                 * （真盘实测 21 MiB/s；聚合后走 DMA scratch 分片，数量级恢复）。 */
                uint64_t run = 1;
                while (b + run < bend) {
                    const uint64_t nb_off = (b + run) * fb;
                    if (offset > nb_off || end < nb_off + fb) break;
                    ++run;
                }
                if (!m.io_.write_blocks(phys, run, user + (b_off - offset)))
                    return RC_ERR_IO;
                b += run;
                continue;
            }
            if (is_new) {
                __builtin_memset(blk, 0, fb);
                if (from_inline && b == 0 && old_inline_len > 0) {
                    const uint64_t n = min_u64(old_inline_len, inline_cap);
                    __builtin_memcpy(blk, inline_data, n);
                }
            } else {
                if (!m.io_.read_block(phys, blk)) return RC_ERR_IO;
            }
            if (we > ws)
                __builtin_memcpy(blk + (ws - b_off), user + (ws - offset), we - ws);
            if (!m.io_.write_block(phys, blk)) return RC_ERR_IO;
            ++b;
        }
        cur = bend;
    }
    return RC_OK;
}

/// 树查找 + RMW 清零文件字节域 [lo, hi)（洞跳过；越 EOF 由调用方裁剪）
int zero_extent_bytes(mount& m, uint64_t root, uint64_t lo, uint64_t hi)
{
    if (lo >= hi) return RC_OK;
    uint8_t blk[fb];
    uint64_t cur = lo;
    while (cur < hi) {
        const uint64_t b  = cur / fb;
        const uint64_t b_off = b * fb;
        const uint64_t we = min_u64(hi, b_off + fb);
        uint64_t phys = 0;
        const int rc = extent_lookup(m, root, b, &phys);
        if (rc == RC_OK) {
            if (!m.io_.read_block(phys, blk)) return RC_ERR_IO;
            __builtin_memset(blk + (cur - b_off), 0, we - cur);
            if (!m.io_.write_block(phys, blk)) return RC_ERR_IO;
        } else if (rc != RC_ERR_NOT_FOUND) {
            return rc;                              /* 洞读零，不用碰盘 */
        }
        cur = we;
    }
    return RC_OK;
}

/* ── 形态迁移：inline → extent / direct → extent（旧 run 零搬移映射）── */

int64_t inline_to_extent(mount& m, raven_Inode_t& in, uint64_t offset,
                         const uint8_t* user, uint64_t len, uint64_t newsize,
                         uint64_t owner_ino)
{
    const uint64_t end = offset + len;
    const uint64_t d0  = offset / fb;
    const uint64_t d1  = (end + fb - 1) / fb;
    const uint64_t old_size = in.size;
    const uint8_t* old_inline = in.inline_data;

    uint64_t root = 0;
    int rc = extent_new_root_leaf(m, owner_ino, &root);
    if (rc != RC_OK) return -rc;

    seg_list segs(m.heap());
    /* 写域不覆盖 block0 → 先把 inline 内容物化到 block0（god phase1/phase3 同款） */
    if (d0 >= 1) {
        rc = alloc_map_hole(m, &root, owner_ino, 0, 1, false, 0, &segs);
        if (rc != RC_OK) {
            (void)rollback_segments(m, &root, owner_ino, &segs, 0);
            (void)extent_discard_tree(m, root);
            return -rc;
        }
        uint8_t blk[fb];
        __builtin_memset(blk, 0, fb);
        if (old_size > 0)
            __builtin_memcpy(blk, old_inline, min_u64(old_size, inline_cap));
        if (!m.io_.write_block(extent_phys_of(segs.v[0]), blk)) {
            (void)rollback_segments(m, &root, owner_ino, &segs, 0);
            (void)extent_discard_tree(m, root);
            return -RC_ERR_IO;
        }
    }

    rc = alloc_map_hole(m, &root, owner_ino, d0, d1, false, 0, &segs);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        (void)extent_discard_tree(m, root);
        return -rc;
    }

    rc = write_extent_domain(m, root, d0, d1, offset, end, user, &segs, true,
                             old_inline, old_size);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        (void)extent_discard_tree(m, root);
        return -rc;
    }

    in.size      = newsize;
    in.data_root = root;
    RFS_INO1_SET_DIRECT(in, 0);
    return (int64_t)len;
}

int64_t direct_to_extent(mount& m, raven_Inode_t& in, uint64_t offset,
                         const uint8_t* user, uint64_t len, uint64_t newsize,
                         uint64_t owner_ino)
{
    const uint64_t base    = in.data_root;
    const uint64_t oldceil = ceil_blocks(in.size);
    const uint64_t newceil = ceil_blocks(newsize);
    const uint64_t end     = offset + len;
    if (ptr_is_invalid(base)) return -RC_ERR_STATE;
    if (newceil < oldceil) return -RC_ERR_STATE;

    uint64_t root = 0;
    int rc = extent_new_root_leaf(m, owner_ino, &root);
    if (rc != RC_OK) return -rc;

    /* 旧 direct run 零搬移映射进树（块仍被引用：不拷贝、不 free） */
    rc = extent_map(m, &root, owner_ino, make_extent(0, oldceil, base));
    if (rc != RC_OK) {
        (void)extent_discard_tree(m, root);
        return -rc;
    }

    seg_list segs(m.heap());
    uint64_t cur = oldceil;
    /* 先重认物理尾前缀（调用方在换 run 失败时已归还，这里重新占） */
    if (newceil > oldceil) {
        uint64_t got = 0;
        const int orc = m.blk_alloc_.occupy_tail(base + oldceil - 1, newceil - oldceil, &got);
        if (orc == RC_ERR_IO || orc == RC_ERR_STATE) {
            (void)extent_discard_tree(m, root);
            return -orc;
        }
        if (got > 0) {
            extent_t e = make_extent(oldceil, got, base + oldceil);
            const int mrc = extent_map(m, &root, owner_ino, e);
            if (mrc != RC_OK) {
                undo_map(m, &root, owner_ino, e, true);
                (void)extent_discard_tree(m, root);
                return -mrc;
            }
            if (!segs.push(e)) {
                undo_map(m, &root, owner_ino, e, true);
                (void)extent_discard_tree(m, root);
                return -RC_ERR_STATE;
            }
            cur += got;
        }
    }

    const bool anchored = (cur > oldceil);
    const uint64_t anchor = anchored ? (base + cur) : 0;
    rc = alloc_map_hole(m, &root, owner_ino, cur, newceil, anchored, anchor, &segs);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        (void)extent_discard_tree(m, root);
        return -rc;
    }

    const uint64_t d0 = offset / fb;
    const uint64_t d1 = (end + fb - 1) / fb;
    rc = write_extent_domain(m, root, d0, d1, offset, end, user, &segs, false,
                             nullptr, 0);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        (void)extent_discard_tree(m, root);
        return -rc;
    }

    in.size      = newsize;
    in.data_root = root;
    RFS_INO1_SET_DIRECT(in, 0);
    return (int64_t)len;
}

int64_t extent_pwrite_dispatch(mount& m, raven_Inode_t& in, uint64_t offset,
                               const uint8_t* user, uint64_t len, uint64_t newsize,
                               uint64_t owner_ino)
{
    uint64_t root = in.data_root;
    if (ptr_is_invalid(root)) return -RC_ERR_STATE;

    const uint64_t end = offset + len;
    const uint64_t d0  = offset / fb;
    const uint64_t d1  = (end + fb - 1) / fb;

    seg_list segs(m.heap());
    int rc = alloc_holes(m, &root, owner_ino, d0, d1, &segs);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        in.data_root = root;          /* 树形态可能已变（分裂/收缩），根跟着改 */
        return -rc;
    }
    rc = write_extent_domain(m, root, d0, d1, offset, end, user, &segs, false,
                             nullptr, 0);
    if (rc != RC_OK) {
        (void)rollback_segments(m, &root, owner_ino, &segs, 0);
        in.data_root = root;
        return -rc;
    }

    in.size      = newsize;
    in.data_root = root;
    RFS_INO1_SET_DIRECT(in, 0);
    return (int64_t)len;
}

/// 把 extent 树里落在 [l0, l1) 的记录段逐段 unmap（打洞/缩容共用）
int unmap_tree_range(mount& m, uint64_t* root, uint64_t owner_ino, uint64_t l0,
                     uint64_t l1)
{
    uint64_t cur = l0;
    int guard = 0;
    while (cur < l1) {
        if (++guard > 1000000) return RC_ERR_STATE;

        extent_scan sc;
        int rc = sc.begin(m, *root, cur);
        if (rc != RC_OK) return rc;

        extent_t rec{};
        bool found = false;
        int r = sc.next(m, &rec);
        while (r == 1) {
            if (rec.fblkbase >= l1) break;
            if (rec.fblkbase + rec.length > cur) { found = true; break; }
            r = sc.next(m, &rec);
        }
        if (r < 0) return -r;
        if (!found) break;

        const uint64_t s = max_u64(cur, rec.fblkbase);
        const uint64_t t = min_u64(l1, rec.fblkbase + rec.length);
        if (s >= t) break;

        extent_t cut = make_extent(s, t - s, extent_phys_of(rec) + (s - rec.fblkbase));
        rc = extent_unmap(m, root, owner_ino, cut);
        if (rc != RC_OK) return rc;
        rc = defer_range(m, owner_ino, extent_phys_of(cut), cut.length);
        if (rc != RC_OK) return rc;
        cur = t;
    }
    return RC_OK;
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * 形态判据
 * ════════════════════════════════════════════════════════════════ */
file_shape file_shape_of(const raven_Inode_t& in)
{
    /* god ftype：size 优先；direct 位只在 size > 160 时有意义 */
    if (in.size <= inline_cap) return file_shape::inline_file;
    return RFS_INO1_GET_DIRECT(in.word1) ? file_shape::direct : file_shape::extent;
}

bool file_direct_run(const raven_Inode_t& in, uint64_t* base, uint64_t* blocks)
{
    if (file_shape_of(in) != file_shape::direct) return false;
    if (ptr_is_invalid(in.data_root)) return false;
    if (base != nullptr)   *base   = in.data_root;
    if (blocks != nullptr) *blocks = ceil_blocks(in.size);
    return true;
}

/* ════════════════════════════════════════════════════════════════
 * pwrite
 * ════════════════════════════════════════════════════════════════ */
static int64_t file_pwrite_impl(mount& m, raven_Inode_t& in, uint64_t offset,
                                const void* buf, uint64_t len, run_ref* superseded,
                                uint64_t owner_ino)
{
    if (superseded != nullptr) *superseded = run_ref{};
    if (len == 0) return 0;                       /* POSIX：零长写不扩文件 */
    if (buf == nullptr) return -RC_ERR_STATE;
    if (len > (uint64_t)INT64_MAX) return -RC_ERR_STATE;
    if (offset > ~0ULL - len) return -RC_ERR_STATE;

    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;

    const uint8_t* user = static_cast<const uint8_t*>(buf);
    const uint64_t end  = offset + len;
    const uint64_t newsize = (end > in.size) ? end : in.size;
    const file_shape shape = file_shape_of(in);

    /* ── inline：容量内直接写；溢出 → direct 候选，失败再 extent 回退 ── */
    if (shape == file_shape::inline_file) {
        if (newsize <= inline_cap) {
            if (offset > in.size)
                __builtin_memset(in.inline_data + in.size, 0, (uint64_t)(offset - in.size));
            __builtin_memcpy(in.inline_data + offset, user, len);
            in.size = newsize;
            return (int64_t)len;
        }

        const uint64_t newceil = ceil_blocks(newsize);
        uint64_t base = 0;
        const int rc = m.blk_alloc_.alloc_contiguous(newceil, &base);
        if (rc == RC_OK) {
            new_run_plan plan{};
            plan.base        = base;
            plan.blocks      = newceil;
            plan.from_inline = true;
            plan.old_inline  = in.inline_data;
            plan.old_size    = in.size;
            plan.offset      = offset;
            plan.end         = end;
            plan.user        = user;

            if (!build_new_run(m.io_, plan)) {
                (void)m.blk_alloc_.free_run(base, newceil);
                return -RC_ERR_IO;
            }
            in.size      = newsize;
            in.data_root = base;
            RFS_INO1_SET_DIRECT(in, 1);
            return (int64_t)len;
        }
        if (rc != RC_ERR_NO_BLOCK) return -rc;
        return inline_to_extent(m, in, offset, user, len, newsize, owner_ino);
    }

    /* ── direct ── */
    if (shape == file_shape::direct) {
        if (ptr_is_invalid(in.data_root)) return -RC_ERR_STATE;
        const uint64_t base    = in.data_root;
        const uint64_t oldceil = ceil_blocks(in.size);
        const uint64_t newceil = ceil_blocks(newsize);

        /* (a) 覆盖写 / 增长未跨块界：零新段，原地 RMW，不重拷旧数据 */
        if (newceil <= oldceil) {
            if (offset > in.size) {
                if (!zero_direct_range(m.io_, base, in.size, offset)) return -RC_ERR_IO;
            }
            if (!write_direct_range(m.io_, base, offset, end, user)) return -RC_ERR_IO;
            in.size = newsize;
            return (int64_t)len;
        }

        /* (b) 增长：先尝试物理尾原地扩（occupy_tail 前缀认领） */
        const uint64_t extra = newceil - oldceil;
        const uint64_t tail  = base + oldceil;
        const uint64_t avail = (tail < m.blk_alloc_.data_end())
                                   ? m.blk_alloc_.data_end() - tail
                                   : 0;
        uint64_t got = 0;
        int orc = RC_ERR_NO_BLOCK;
        if (extra <= avail) {
            orc = m.blk_alloc_.occupy_tail(base + oldceil - 1, extra, &got);
            if (orc == RC_ERR_IO || orc == RC_ERR_STATE) return -orc;
        }

        if (orc == RC_OK && got == extra) {
            if (offset > in.size) {
                const uint64_t old_gap_end = min_u64(offset, oldceil * fb);
                if (!zero_direct_range(m.io_, base, in.size, old_gap_end)) {
                    (void)m.blk_alloc_.free_run(tail, got);
                    return -RC_ERR_IO;
                }
            }
            if (!write_new_suffix(m.io_, base, oldceil, newceil, offset, end, user)) {
                (void)m.blk_alloc_.free_run(tail, got);
                return -RC_ERR_IO;
            }
            const uint64_t old_user_end = min_u64(end, oldceil * fb);
            if (offset < old_user_end) {
                if (!write_direct_range(m.io_, base, offset, old_user_end, user)) {
                    (void)m.blk_alloc_.free_run(tail, got);
                    return -RC_ERR_IO;
                }
            }
            in.size = newsize;
            return (int64_t)len;
        }

        /* 部分认领也要先归还（它们从未被 inode 引用），再走零搬移转 extent */
        if (got > 0) (void)m.blk_alloc_.free_run(tail, got);

        /* (c) 尾被占 / 认领不足 → **零搬移转 extent**。
         *
         * 这里不再 alloc_contiguous(整个文件) + build_new_run：那等于把旧数据
         * 逐 4K 块读出来再整份重写一遍（O(file size) 同步读写 + 逐块读），
         * 1 GiB 级文件一步就是秒级卡顿（8 GiB fullmemdump 实测 46~127 s 空档）。
         * direct_to_extent 只把旧 direct run 按一条记录映射进树（块仍被引用：
         * 不拷贝、不 free），只为新增的洞分配块。
         * superseded 保持空：旧 run 已由树引用，调用方不得再 free（见 rfs_file.h）。 */
        rfs_log(m.env, LOG_LEVEL_WARNING,
                "rfs_file: tail-blocked ino=%llu old_blocks=%llu extra=%llu "
                "got=%llu size=%llu -> extent",
                (unsigned long long)owner_ino, (unsigned long long)oldceil,
                (unsigned long long)extra, (unsigned long long)got,
                (unsigned long long)in.size);

        const int64_t done = direct_to_extent(m, in, offset, user, len, newsize,
                                              owner_ino);
        if (done >= 0) {
            rfs_log(m.env, LOG_LEVEL_INFO,
                    "rfs_file: direct->extent ino=%llu old_blocks=%llu "
                    "new_blocks=%llu root=%llu size=%llu",
                    (unsigned long long)owner_ino, (unsigned long long)oldceil,
                    (unsigned long long)ceil_blocks(in.size),
                    (unsigned long long)in.data_root,
                    (unsigned long long)in.size);
        }
        return done;
    }

    /* ── extent ── */
    return extent_pwrite_dispatch(m, in, offset, user, len, newsize, owner_ino);
}

/* 唯一公开入口：写完（含部分写）就把 mtime/ctime 推到"此刻"。
 * 包在 impl 外层而不是塞进十几处 return：成功语义只有一个判据（返回值 > 0），
 * 失败路径绝不能改时间戳——那会让"写失败"和"写成功"在宿主侧长得一样。 */
int64_t file_pwrite(mount& m, raven_Inode_t& in, uint64_t offset,
                    const void* buf, uint64_t len, run_ref* superseded,
                    uint64_t owner_ino)
{
    const int64_t r = file_pwrite_impl(m, in, offset, buf, len, superseded, owner_ino);
    if (r > 0) inode_touch_modify(in, m.env);
    return r;
}

/* ════════════════════════════════════════════════════════════════
 * pread
 * ════════════════════════════════════════════════════════════════ */
int64_t file_pread(mount& m, const raven_Inode_t& in, uint64_t offset,
                   void* buf, uint64_t len)
{
    if (len == 0) return 0;
    if (buf == nullptr) return -RC_ERR_STATE;
    if (len > (uint64_t)INT64_MAX) return -RC_ERR_STATE;
    if (offset > ~0ULL - len) return -RC_ERR_STATE;

    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;

    if (offset >= in.size) return 0;              /* 越 EOF：正常短读 0 */
    uint64_t n = in.size - offset;
    if (n > len) n = len;

    uint8_t* dst = static_cast<uint8_t*>(buf);
    const file_shape shape = file_shape_of(in);

    if (shape == file_shape::inline_file) {
        __builtin_memcpy(dst, in.inline_data + offset, n);
        return (int64_t)n;
    }

    if (shape == file_shape::direct) {
        if (ptr_is_invalid(in.data_root)) return -RC_ERR_STATE;
        const uint64_t base = in.data_root;
        uint8_t blk[fb];
        uint64_t done = 0;
        while (done < n) {
            const uint64_t abs = offset + done;
            const uint64_t b   = abs / fb;
            const uint64_t lo  = abs % fb;
            uint64_t       chunk = fb - lo;
            if (chunk > n - done) chunk = n - done;
            if (!m.io_.read_block(base + b, blk)) return -RC_ERR_IO;
            __builtin_memcpy(dst + done, blk + lo, chunk);
            done += chunk;
        }
        return (int64_t)n;
    }

    /* ── extent：树查找 + 洞读零 ── */
    const uint64_t root = in.data_root;
    if (ptr_is_invalid(root)) return -RC_ERR_STATE;

    const uint64_t end = offset + n;
    uint64_t cur = offset / fb;
    const uint64_t d1 = (end + fb - 1) / fb;

    extent_scan sc;
    int rc = sc.begin(m, root, cur);
    if (rc != RC_OK) return -rc;

    uint8_t blk[fb];
    extent_t rec{};
    while (cur < d1) {
        const int r = sc.next(m, &rec);
        if (r < 0) return r;
        const uint64_t hole_lo = max_u64(cur * fb, offset);
        if (r == 0) {                                  /* 树尾洞 */
            __builtin_memset(dst + (hole_lo - offset), 0, end - hole_lo);
            break;
        }
        if (rec.fblkbase >= d1) {                      /* 记录在写域之后：尾部洞 */
            __builtin_memset(dst + (hole_lo - offset), 0, end - hole_lo);
            break;
        }
        if (rec.fblkbase > cur) {                      /* 记录间隙洞 */
            const uint64_t hz_end = min_u64(rec.fblkbase * fb, end);
            if (hz_end > hole_lo)
                __builtin_memset(dst + (hole_lo - offset), 0, hz_end - hole_lo);
            cur = rec.fblkbase;
        }
        uint64_t bend = rec.fblkbase + rec.length;
        if (bend > d1) bend = d1;
        const uint64_t rphys = extent_phys_of(rec);
        for (uint64_t b = cur; b < bend; ) {
            const uint64_t b_off = b * fb;
            const uint64_t lo = max_u64(offset, b_off);
            const uint64_t hi = min_u64(end, b_off + fb);
            if (lo >= hi) { ++b; continue; }
            if (lo == b_off && hi == b_off + fb) {
                /* 整块读：phys/逻辑/目标都连续 → 一次 read_blocks（与写路径对称） */
                uint64_t run = 1;
                while (b + run < bend) {
                    const uint64_t nb_off = (b + run) * fb;
                    if (offset > nb_off || end < nb_off + fb) break;
                    ++run;
                }
                if (!m.io_.read_blocks(rphys + (b - rec.fblkbase), run,
                                       dst + (b_off - offset)))
                    return -RC_ERR_IO;
                b += run;
                continue;
            }
            if (!m.io_.read_block(rphys + (b - rec.fblkbase), blk)) return -RC_ERR_IO;
            __builtin_memcpy(dst + (lo - offset), blk + (lo - b_off), hi - lo);
            ++b;
        }
        cur = bend;
    }
    return (int64_t)n;
}

/* ════════════════════════════════════════════════════════════════
 * punch_hole
 * ════════════════════════════════════════════════════════════════ */
int file_punch_hole(mount& m, raven_Inode_t& in, uint64_t offset, uint64_t len,
                    uint64_t owner_ino)
{
    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;
    if (len == 0) return 0;
    if (offset > ~0ULL - len) return -RC_ERR_STATE;
    if (offset >= in.size) return 0;                        /* 越过 EOF：no-op */

    const file_shape shape = file_shape_of(in);
    const uint64_t size = in.size;
    const uint64_t end = offset + len;

    if (shape == file_shape::inline_file) {
        const uint64_t he = min_u64(end, size);
        if (he > offset) __builtin_memset(in.inline_data + offset, 0, he - offset);
        return 0;
    }

    const uint64_t roundup = ceil_blocks(size) * fb;
    const uint64_t clamp_end = min_u64(end, roundup);
    if (offset >= clamp_end) return 0;
    const uint64_t db_start = (offset + fb - 1) / fb;
    const uint64_t db_end = clamp_end / fb;
    const uint64_t oldceil = ceil_blocks(size);

    if (shape == file_shape::direct) {
        const uint64_t base = in.data_root;
        if (ptr_is_invalid(base)) return -RC_ERR_STATE;

        if (db_start >= db_end) {                            /* 无整块域：就地清零 */
            if (!zero_direct_range(m.io_, base, offset, clamp_end)) return -RC_ERR_IO;
            return 0;
        }

        /* direct → extent 物化（旧 run 零搬移映射进树） */
        uint64_t root = 0;
        int rc = extent_new_root_leaf(m, owner_ino, &root);
        if (rc != RC_OK) return -rc;
        if (db_start > 0) {
            rc = extent_map(m, &root, owner_ino, make_extent(0, db_start, base));
            if (rc != RC_OK) { (void)extent_discard_tree(m, root); return -rc; }
        }
        if (db_end < oldceil) {
            rc = extent_map(m, &root, owner_ino,
                            make_extent(db_end, oldceil - db_end, base + db_end));
            if (rc != RC_OK) { (void)extent_discard_tree(m, root); return -rc; }
        }
        /* 残块字节清零（此时 inode 仍 direct，物理 = base + 块号） */
        if (!zero_direct_range(m.io_, base, offset, db_start * fb)) {
            (void)extent_discard_tree(m, root);
            return -RC_ERR_IO;
        }
        if (!zero_direct_range(m.io_, base, db_end * fb, clamp_end)) {
            (void)extent_discard_tree(m, root);
            return -RC_ERR_IO;
        }

        in.data_root = root;
        RFS_INO1_SET_DIRECT(in, 0);
        /* 洞整块域：inode 提交后归还 */
        rc = defer_range(m, owner_ino, base + db_start, db_end - db_start);
        return (rc == RC_OK) ? 0 : -rc;
    }

    /* ── extent ── */
    uint64_t root = in.data_root;
    if (ptr_is_invalid(root)) return -RC_ERR_STATE;

    /* 残块先按字节清零（它们在保留块里，unmap 之后再查也没问题，这里更直观） */
    int rc = zero_extent_bytes(m, root, offset, db_start * fb);
    if (rc != RC_OK) { in.data_root = root; return -rc; }
    rc = zero_extent_bytes(m, root, db_end * fb, clamp_end);
    if (rc != RC_OK) { in.data_root = root; return -rc; }

    if (db_start < db_end) {
        rc = unmap_tree_range(m, &root, owner_ino, db_start, db_end);
        if (rc != RC_OK) {
            in.data_root = root;
            return -rc;                 /* 部分生效（god §5.4 同口径） */
        }
    }
    in.data_root = root;
    return 0;
}

/* ════════════════════════════════════════════════════════════════
 * truncate
 * ════════════════════════════════════════════════════════════════ */
static int file_truncate_impl(mount& m, raven_Inode_t& in, uint64_t new_size,
                              uint64_t owner_ino)
{
    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) return -RC_ERR_IS_DIR;
    if (type != INODE_TYPE_REGULAR) return -RC_ERR_STATE;
    if (new_size == in.size) return 0;

    const file_shape shape = file_shape_of(in);
    const uint64_t size = in.size;

    /* ── 扩容 ── */
    if (new_size > size) {
        if (shape == file_shape::inline_file && new_size <= inline_cap) {
            __builtin_memset(in.inline_data + size, 0, new_size - size);
            in.size = new_size;
            return 0;
        }
        if (shape == file_shape::extent) {
            in.size = new_size;                 /* 真稀疏：不分配、读零 */
            return 0;
        }
        /* inline>160 / direct：分片零写（direct 语义要求无洞） */
        uint8_t zeros[fb];
        __builtin_memset(zeros, 0, sizeof(zeros));
        uint64_t off = size;
        while (off < new_size) {
            uint64_t chunk = new_size - off;
            if (chunk > sizeof(zeros)) chunk = sizeof(zeros);
            const int64_t w = file_pwrite(m, in, off, zeros, chunk, nullptr, owner_ino);
            if (w != (int64_t)chunk) return (w < 0) ? (int)w : -RC_ERR_IO;
            off += chunk;
        }
        return 0;
    }

    /* ── 缩容 ── */
    if (shape == file_shape::inline_file) {
        __builtin_memset(in.inline_data + new_size, 0, size - new_size);
        in.size = new_size;
        return 0;
    }

    const uint64_t oldceil = ceil_blocks(size);
    const uint64_t newceil = ceil_blocks(new_size);

    /* 缩到 inline 容量内：读回前 new_size 字节 → 回迁 inline → 释放外置资产 */
    if (new_size <= inline_cap) {
        uint8_t keep[inline_cap];
        const int64_t got = file_pread(m, in, 0, keep, new_size);
        if (got != (int64_t)new_size) return (got < 0) ? (int)got : -RC_ERR_STATE;

        const uint64_t old_root = in.data_root;
        const uint64_t old_blocks = oldceil;

        in.size = new_size;
        in.data_root = PTR_INVALID;
        RFS_INO1_SET_DIRECT(in, 0);
        __builtin_memset(in.inline_data, 0, sizeof(in.inline_data));
        __builtin_memcpy(in.inline_data, keep, new_size);

        if (shape == file_shape::direct) {
            const int rc = defer_range(m, owner_ino, old_root, old_blocks);
            return (rc == RC_OK) ? 0 : -rc;
        }
        const int rc = extent_release_tree(m, old_root, owner_ino);
        return (rc == RC_OK) ? 0 : -rc;
    }

    if (shape == file_shape::direct) {
        const uint64_t base = in.data_root;
        if (ptr_is_invalid(base)) return -RC_ERR_STATE;
        if ((new_size % fb) != 0) {                    /* EOF 残块清零到块上界 */
            if (!zero_direct_range(m.io_, base, new_size, newceil * fb))
                return -RC_ERR_IO;
        }
        in.size = new_size;
        const int rc = defer_range(m, owner_ino, base + newceil, oldceil - newceil);
        return (rc == RC_OK) ? 0 : -rc;
    }

    /* ── extent 缩容 ── */
    uint64_t root = in.data_root;
    if (ptr_is_invalid(root)) return -RC_ERR_STATE;

    if ((new_size % fb) != 0) {                        /* T3：EOF 残块越界字节清零 */
        const int zrc = zero_extent_bytes(m, root, new_size, newceil * fb);
        if (zrc != RC_OK) { in.data_root = root; return -zrc; }
    }

    int rc = unmap_tree_range(m, &root, owner_ino, newceil, oldceil);
    if (rc != RC_OK) {
        in.data_root = root;
        return -rc;
    }

    /* 出口坍缩判定：根叶 + 单条 + 整域覆盖 [0,newceil) → 回 direct */
    bool collapse = false;
    uint64_t collapse_base = 0;
    {
        extent_trace tr;
        rc = extent_walk(m, root, 0, &tr);
        if (rc == RC_OK && tr.depth == 1) {
            uint8_t* lbuf = static_cast<uint8_t*>(
                rfs_heap_alloc(m.heap(), extent_node_bytes));
            if (lbuf == nullptr) { in.data_root = root; return -RC_ERR_STATE; }
            if (!m.io_.read_piece(tr.blocks[0], lbuf)) {
                rfs_heap_free(m.heap(), lbuf);
                in.data_root = root;
                return -RC_ERR_IO;
            }
            Bptree_extent_leaf_node_t* leaf =
                reinterpret_cast<Bptree_extent_leaf_node_t*>(lbuf);
            if (!RFS_PP_IS_INNER(leaf->meta.parent_ptr) &&
                (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr) == 1) {
                const extent_t e0 = leaf->extents[0];
                if (e0.fblkbase == 0 && e0.fblkbase + e0.length == newceil) {
                    collapse = true;
                    collapse_base = extent_phys_of(e0);
                }
            }
            rfs_heap_free(m.heap(), lbuf);
        } else if (rc != RC_OK) {
            in.data_root = root;
            return -rc;
        }
    }

    in.size = new_size;
    if (collapse) {
        RFS_INO1_SET_DIRECT(in, 1);
        in.data_root = collapse_base;
        rc = defer_range(m, owner_ino, root, extent_node_blocks);
    } else {
        RFS_INO1_SET_DIRECT(in, 0);
        in.data_root = root;
    }
    return (rc == RC_OK) ? 0 : -rc;
}

/* 唯一公开入口：截断成功才动时间戳（rc == 0）。缩容路径内部会调 file_pwrite
 * 做零搬移，那层的包装已经推过一次；这里再推一次是同一瞬间的幂等写。 */
int file_truncate(mount& m, raven_Inode_t& in, uint64_t new_size, uint64_t owner_ino)
{
    const int rc = file_truncate_impl(m, in, new_size, owner_ino);
    if (rc == 0) inode_touch_modify(in, m.env);
    return rc;
}

} // namespace rfs
