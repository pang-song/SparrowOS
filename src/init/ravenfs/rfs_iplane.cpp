/**
 * rfs_iplane.cpp — 全局 inode 数据面的映射面实现（W7.5）
 *
 * 逐项对照（只读参考，不复制类）：
 *   ravenfs/juvenile_god/fs_allocator.cpp
 *     · inode_data_plane_t::init      —— 两态解析 + extent 不变量校验
 *     · inode_data_plane_t::locate    —— lblk → 片基 + 片内偏移
 *     · inode_data_plane_t::grow_locked —— 2k 块/8K 对齐、邻接扩尾或插入、
 *                                          pieces += k、fr += 32k、失败退片
 *   ravenfs/juvenile_god/ravenfs_juvenile.cpp
 *     · all_sycn ①a —— 单连续段写 direct；否则整棵重建映射 B+tree 换 ctl；
 *                      旧树延迟释放；SB.pieces 同步
 *   盘结构真值：<ravenfs/disk_struct_v2.0.h>（RFS_IDP_CTL_* / RFS_IDP_PIECE_* /
 *   Bptree_inode_data_extent_* / extent_t）+ <ravenfs/magics.h>
 *
 * 复用纪律：B+tree 轮子一律走 rfs_extent.{h,cpp} 的 `bptree_kind::inode_data`
 * 参数化档（节点布局与文件区段树逐字节同构，仅魔数不同）——**没有**第二份
 * 树实现。
 */
#include "init/ravenfs/rfs_iplane.h"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_extent.h"

namespace rfs {
namespace {

/* 树节点指针域（52 位）的 INVALID 判定，与 rfs_extent.cpp 的 is_invalid52 同口径 */
inline bool node_ptr_invalid(uint64_t v) { return v == ip_ptr_invalid; }

/* 逻辑 4K 块坐标：映射树 / extent_t 的唯一坐标（inode 坐标 = lblk << 4）。 */
inline uint64_t lblk_of(uint64_t ino) { return ino >> RFS_IDP_SHIFT_INODE_BLOCK; }

/* 物理区间上界检查：块世界 [0, bitmap_start) 之外是位图区，绝不能指过去。 */
inline bool phys_range_ok(uint64_t phys, uint64_t length, const geom& g)
{
    if (phys > g.bitmap_start) return false;
    if (length > g.bitmap_start - phys) return false;
    return true;
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * 生命周期
 * ════════════════════════════════════════════════════════════════ */
void iplane::clear()
{
    rfs_heap_free(heap_, ext_);
    ext_ = nullptr;
    n_   = 0;
    cap_ = 0;
}

void iplane::shutdown()
{
    /* 未提交的 dirty / prepared 态只丢弃：SB 未换 ⇒ 盘上旧结构仍然自洽。
     * 新树节点若已落盘（prepare 成功但没走到 finalize），块只泄漏，绝不
     * 当旧结构的块释放（那会让盘上树指向已 free 块）。 */
    clear();
    pieces_           = 0;
    committed_pieces_ = 0;
    disk_direct_      = true;
    disk_base_        = 0;
    disk_root_        = ip_ptr_invalid;
    dirty_            = false;
    prepared_         = false;
    new_ctl_          = 0;
    new_tree_root_    = ip_ptr_invalid;
}

bool iplane::push(uint64_t lblk, uint64_t phys, uint64_t length)
{
    if (n_ == cap_) {
        const uint32_t nc = (cap_ == 0) ? 8 : (cap_ * 2);
        ip_extent* nv = static_cast<ip_extent*>(
            rfs_heap_alloc(heap_, (uint64_t)nc * sizeof(ip_extent)));
        if (nv == nullptr) return false;
        for (uint32_t i = 0; i < n_; ++i) nv[i] = ext_[i];
        rfs_heap_free(heap_, ext_);
        ext_ = nv;
        cap_ = nc;
    }
    ext_[n_].lblk   = lblk;
    ext_[n_].phys   = phys;
    ext_[n_].length = length;
    ++n_;
    return true;
}

int iplane::init(mount& m)
{
    shutdown();

    heap_ = m.heap();

    const uint64_t ctl = m.sb.inode_data_ctl;
    const uint64_t ptr = RFS_IDP_CTL_PTR(ctl);
    if (RFS_IDP_CTL_RSV(ctl) != 0) return RC_ERR_STATE;
    if (ptr == RFS_IDP_CTL_PTR_INVALID) return RC_ERR_STATE;

    const uint64_t pieces = RFS_IDP_PIECE_COUNT(m.sb.inode_data_plane_pieces_count);
    if (pieces == 0 || pieces > (1ULL << 32)) return RC_ERR_STATE;

    disk_direct_ = RFS_IDP_CTL_IS_DIRECT(ctl) != 0;

    if (disk_direct_) {
        /* ── direct 态：单段 [0, pieces×2) → ptr ── */
        if ((ptr & 1ULL) != 0) return RC_ERR_STATE;         /* 8K 片基必须偶 */
        if (!phys_range_ok(ptr, pieces * 2ULL, m.g)) return RC_ERR_STATE;
        if (!push(0, ptr, pieces * 2ULL)) return RC_ERR_STATE;
    } else {
        /* ── tree 态：整棵映射面读回（叶链顺序），逐条校验 ── */
        if ((ptr & 1ULL) != 0 || !phys_range_ok(ptr, extent_node_blocks, m.g))
            return RC_ERR_STATE;

        extent_scan sc;
        int rc = sc.begin(m, ptr, 0, bptree_kind::inode_data);
        if (rc != RC_OK) return rc;

        uint64_t expect = 0;
        for (;;) {
            extent_t e{};
            rc = sc.next(m, &e);
            if (rc < 0) return -rc;
            if (rc == 0) break;

            const uint64_t phys = RFS_PTR_ADDR(e.block_base);
            /* 不变量：偶对齐 / length 偶且 > 0 / 逻辑稠密（无洞、不重叠、有序） */
            if (e.length == 0 || (e.length & 1ULL) != 0) {
                rfs_log(m.env, LOG_LEVEL_ERROR,
                        "ravenfs: iplane tree bad length=%llu (extent #%u)",
                        (unsigned long long)e.length, (unsigned)n_);
                return RC_ERR_STATE;
            }
            if ((e.fblkbase & 1ULL) != 0 || (phys & 1ULL) != 0) {
                rfs_log(m.env, LOG_LEVEL_ERROR,
                        "ravenfs: iplane tree bad align lblk=%llu phys=%llu (extent #%u)",
                        (unsigned long long)e.fblkbase,
                        (unsigned long long)phys, (unsigned)n_);
                return RC_ERR_STATE;
            }
            if (e.fblkbase != expect) {
                rfs_log(m.env, LOG_LEVEL_ERROR,
                        "ravenfs: iplane tree non-dense fblk=%llu expect=%llu (extent #%u)",
                        (unsigned long long)e.fblkbase,
                        (unsigned long long)expect, (unsigned)n_);
                return RC_ERR_STATE;
            }
            if (e.fblkbase > ~0ULL - e.length) return RC_ERR_STATE;
            if (!phys_range_ok(phys, e.length, m.g)) {
                rfs_log(m.env, LOG_LEVEL_ERROR,
                        "ravenfs: iplane tree phys out of range phys=%llu len=%llu (extent #%u)",
                        (unsigned long long)phys,
                        (unsigned long long)e.length, (unsigned)n_);
                return RC_ERR_STATE;
            }
            if (n_ >= (1u << 20)) {
                rfs_log(m.env, LOG_LEVEL_ERROR,
                        "ravenfs: iplane tree too many extents (>%u) pieces=%llu",
                        (unsigned)n_, (unsigned long long)pieces);
                return RC_ERR_STATE;
            }
            if (!push(e.fblkbase, phys, e.length)) return RC_ERR_STATE;
            expect += e.length;
        }
        if (expect != pieces * 2ULL) {
            rfs_log(m.env, LOG_LEVEL_ERROR,
                    "ravenfs: iplane tree sum=%llu != pieces*2=%llu (extents=%u)",
                    (unsigned long long)expect,
                    (unsigned long long)(pieces * 2ULL), (unsigned)n_);
            return RC_ERR_STATE;
        }

        /* 物理区间两两不重叠（条数很小；不排序，直接 O(n²)） */
        for (uint32_t i = 0; i < n_; ++i) {
            for (uint32_t j = i + 1; j < n_; ++j) {
                const uint64_t a0 = ext_[i].phys, a1 = a0 + ext_[i].length;
                const uint64_t b0 = ext_[j].phys, b1 = b0 + ext_[j].length;
                if (a0 < b1 && b0 < a1) return RC_ERR_STATE;
            }
        }
        disk_root_ = ptr;
    }

    pieces_           = pieces;
    committed_pieces_ = pieces;
    dirty_            = false;

    /* 几何回填：pieces 是 inode 上限的唯一真值；物理上界用于分配器结构区推导 */
    m.g.inode_pieces    = pieces;
    m.g.inode_plane_base = ext_[0].phys;
    uint64_t end = 0;
    for (uint32_t i = 0; i < n_; ++i) {
        const uint64_t e = ext_[i].phys + ext_[i].length;
        if (e > end) end = e;
    }
    m.g.inode_plane_end = end;
    return RC_OK;
}

bool iplane::locate(const mount& m, uint64_t ino, uint64_t* piece_blk, uint64_t* off) const
{
    if (piece_blk == nullptr || off == nullptr) return false;
    if (n_ == 0 || ino >= m.inode_count()) return false;

    const uint64_t lblk = lblk_of(ino);

    /* 最后一个 ext.lblk <= lblk（映射稠密 ⇒ 覆盖判定只看 ext 尾） */
    uint32_t lo = 0, hi = n_;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (ext_[mid].lblk <= lblk) lo = mid + 1;
        else                        hi = mid;
    }
    if (lo == 0) return false;
    const ip_extent& e = ext_[lo - 1];
    if (lblk >= e.lblk + e.length) return false;      /* 逻辑洞（不该出现） */

    /* 片基 = 覆盖 lblk 的偶块起点；片内偏移 = (inum & 31) × 256 */
    *piece_blk = e.phys + ((lblk - e.lblk) & ~1ULL);
    *off       = (ino & (RFS_IDP_INODES_PER_PIECE - 1)) * RFS_IDP_INODE_BYTES;
    return true;
}

/* ════════════════════════════════════════════════════════════════
 * grow —— fr 用尽时增片
 * ════════════════════════════════════════════════════════════════ */
int iplane::grow(mount& m, uint32_t batch_pieces)
{
    if (n_ == 0) return RC_ERR_STATE;
    if (pieces_ > (~0ULL >> 1)) return RC_ERR_STATE;

    uint32_t k = (batch_pieces != 0) ? batch_pieces : 1;
    uint64_t blk = 0;

    const uint64_t tail_phys = ext_[n_ - 1].phys + ext_[n_ - 1].length;

    for (;;) {
        const uint64_t want = (uint64_t)k * 2ULL;

        /* ① 物理尾优先：god 的「邻接 → 扩尾」分支要真正可达。纯靠 alloc_aligned
         *    的 hint 扫描，在 fr 快照区 / 对齐留白之后经常落不到尾块，于是
         *    “连续空间”也会退化成 tree 态。这里用地址定向的 occupy_tail 先把
         *    尾块认下来；只认到一部分则原样退回（零副作用）。 */
        if (tail_phys >= m.blk_alloc_.meta_floor() &&
            tail_phys < m.blk_alloc_.data_end()) {
            uint64_t got = 0;
            const int trc = m.blk_alloc_.occupy_tail(tail_phys - 1, want, &got);
            if (trc == RC_ERR_IO) return trc;
            if (trc == RC_OK && got == want) { blk = tail_phys; break; }
            if (trc == RC_OK && got > 0) {
                (void)m.blk_alloc_.free_run(tail_phys, got);   /* 部分认领退回 */
            }
        }

        const int rc = m.blk_alloc_.alloc_aligned(want, 2, &blk);
        if (rc == RC_OK) break;
        if (rc != RC_ERR_NO_BLOCK) return rc;
        if (k <= 1) return RC_ERR_NO_BLOCK;
        k >>= 1;                                            /* god：k 折半重试 */
    }

    const uint64_t add_len  = (uint64_t)k * 2ULL;
    const uint64_t new_lblk = pieces_ * 2ULL;               /* 逻辑尾（稠密无洞） */

    /* ② 映射：与最后一条逻辑/物理都紧邻 → 扩尾；否则插入新 extent */
    bool merged = false;
    if (n_ > 0) {
        ip_extent& last = ext_[n_ - 1];
        if (last.lblk + last.length == new_lblk && last.phys + last.length == blk) {
            last.length += add_len;
            merged = true;
        }
    }
    if (!merged) {
        if (!push(new_lblk, blk, add_len)) {
            (void)m.blk_alloc_.free_run(blk, add_len);      /* 退片 */
            return RC_ERR_STATE;
        }
    }

    /* ③ fr：**先推进 pieces 再计入** [old_pieces×32, k×32)——god grow_locked
     *    的顺序（`pieces_ += k` 在 insert_both 之前），否则新区间会被
     *    「base ≥ inode_count」的范围校验拒绝。 */
    const uint64_t old_pieces = pieces_;
    pieces_ += k;
    m.g.inode_pieces = pieces_;
    const int frc = m.fr_alloc_.add_free_range(old_pieces * RFS_IDP_INODES_PER_PIECE,
                                               (uint64_t)k * RFS_IDP_INODES_PER_PIECE);
    if (frc != RC_OK) {
        pieces_ -= k;
        m.g.inode_pieces = pieces_;
        if (merged) ext_[n_ - 1].length -= add_len;
        else        --n_;
        (void)m.blk_alloc_.free_run(blk, add_len);          /* 退片 */
        return frc;
    }

    if (blk + add_len > m.g.inode_plane_end) m.g.inode_plane_end = blk + add_len;
    dirty_ = true;
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * 提交（sync）：prepare → SB 换根 → finalize
 * ════════════════════════════════════════════════════════════════ */
int iplane::prepare(mount& m)
{
    if (!dirty_) return RC_OK;

    /* 单段 [0, pieces×2) → direct 态（无映射树） */
    const bool single = (n_ == 1 && ext_[0].lblk == 0 &&
                         ext_[0].length == pieces_ * 2ULL);
    if (single) {
        new_ctl_        = RFS_IDP_CTL_PACK(1, ext_[0].phys);
        new_tree_root_  = ip_ptr_invalid;
        prepared_       = true;
        return RC_OK;
    }

    /* 否则**整棵重建**映射 B+tree（god bulk build，非增量补丁）：
     * 新根叶 → 逐 extent 插入（逻辑升序 → 纯插/末项扩尾）→ 换 ctl。
     * 失败原子：新树建成前旧树只读；失败把新树节点归还，旧树无损。 */
    uint64_t root = 0;
    int rc = extent_new_root_leaf(m, RFS_ROOT_INODE_IDX, &root, bptree_kind::inode_data);
    if (rc != RC_OK) return rc;

    for (uint32_t i = 0; i < n_; ++i) {
        extent_t e{};
        e.fblkbase = ext_[i].lblk;
        e.length   = ext_[i].length;
        RFS_PTR_SET_ADDR(e.block_base, ext_[i].phys);
        RFS_PTR_SET_FREE(e.block_base, 0);
        rc = extent_map(m, &root, RFS_ROOT_INODE_IDX, e, bptree_kind::inode_data);
        if (rc != RC_OK) {
            (void)extent_discard_tree(m, root, bptree_kind::inode_data);
            return rc;
        }
    }

    new_tree_root_ = root;
    new_ctl_       = RFS_IDP_CTL_PACK(0, root);
    prepared_      = true;
    return RC_OK;
}

void iplane::abort(mount& m)
{
    if (prepared_ && !node_ptr_invalid(new_tree_root_)) {
        (void)extent_discard_tree(m, new_tree_root_, bptree_kind::inode_data);
    }
    prepared_      = false;
    new_tree_root_ = ip_ptr_invalid;
}

void iplane::finalize(mount& m)
{
    if (!prepared_) { dirty_ = false; return; }

    /* 旧树（盘上原 tree 态）的节点块：SB 已换根，旧树不再被引用 → 延迟释放。
     * 数据区间是 inode 片，绝不在回收范围内（只回收节点）。 */
    if (!disk_direct_ && !node_ptr_invalid(disk_root_)) {
        (void)extent_release_tree_nodes(m, disk_root_, RFS_ROOT_INODE_IDX,
                                        bptree_kind::inode_data);
    }

    if (RFS_IDP_CTL_IS_DIRECT(new_ctl_)) {
        disk_direct_ = true;
        disk_base_   = RFS_IDP_CTL_PTR(new_ctl_);
        disk_root_   = ip_ptr_invalid;
    } else {
        disk_direct_ = false;
        disk_root_   = RFS_IDP_CTL_PTR(new_ctl_);
    }
    committed_pieces_ = pieces_;
    dirty_            = false;
    prepared_         = false;
    new_tree_root_    = ip_ptr_invalid;
}

} // namespace rfs
