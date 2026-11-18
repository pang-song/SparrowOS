#pragma once
/**
 * rfs_iplane.h — 全局 inode 数据面的**映射面**（W7.5）
 *
 * 定位（draft §2 W7.5 / §4「inode 平面 tree 态」）：
 *   · 数据面 = 逻辑紧密堆叠的 256B inode 数组，物理以 8K 片（2 × 4K 块）增长；
 *     SB.inode_data_ctl 两态：
 *       direct = 单连续段 [0, pieces×2) → phys（ctl.ptr = 首块）；
 *       tree   = 盘上 B+tree（Bptree_inode_data_extent_*，魔数 INODE_DATA_EXTENT_*）
 *                把逻辑 4K 块映射到物理 FS_block。
 *   · 本层是**全链路唯一换算入口**：inum → (8K 片首块, 片内字节偏移)。
 *     换算规范（disk_struct_v2.0.h §5）：lblk = inum >> 4；
 *     phys = ext.phys + ((lblk - ext.lblk) & ~1)；off = (inum & 31) × 256。
 *   · 内存映射表 = **按 lblk 升序的定长数组**（append-only；grow 只在尾部追加
 *     或扩最后一条）。单线程、无锁、无缓存失效问题：mount 建档后只有增长。
 *
 * 不变量（god `inode_data_plane_t::init` 对位，disk_layout v2.0 §6）：
 *   稠密无洞（排序后 [0] 起于 0，逐条紧邻）、lblk 偶、phys_base 偶、
 *   length 偶且 > 0、Σlength == pieces×2；物理区间两两不重叠且不越位图区。
 *   任一不符 = 挂载失败 RC_ERR_STATE（绝不静默改写盘面）。
 *
 * 提交纪律（W7.5 §C）：
 *   prepare() 只把**新结构**写到盘上（新树节点 / 直接态无需节点），不碰 SB；
 *   abort()   丢弃新结构（SB 未换 ⇒ 旧态必须完好）；
 *   finalize() 在 SB 成功换根之后调用：旧树节点挂 mount.pending_（延迟释放）。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_env.h"
#include "ravenfs/disk_struct_v2.0.h"   /* RFS_IDP_* 坐标宏（唯一真相源） */

namespace rfs {

struct mount;

/// 52 位指针域的 INVALID（与 W6 `is_invalid52` 同口径；不是 PTR_INVALID 整字）
inline constexpr uint64_t ip_ptr_invalid = (1ULL << 52) - 1;

/// 一条映射（god `fs_inode_extent_t` 对位；单位 = 4K 块）
struct ip_extent {
    uint64_t lblk;    ///< 逻辑 4K 块起点（偶）
    uint64_t phys;    ///< 物理 FS_block 起点（偶，8K 片基）
    uint64_t length;  ///< 块数（偶且 > 0）
};

/**
 * inode 数据面映射表 + 挂载/增长/提交。
 * 挂在 mount 上（boot 内 init，shutdown 幂等）。
 */
class iplane {
public:
    iplane() = default;
    ~iplane() { shutdown(); }
    iplane(const iplane&) = delete;
    iplane& operator=(const iplane&) = delete;

    /// 挂载：解析 SB.inode_data_ctl 两态，读树（tree 态）并校验不变量。
    /// 同时把 pieces / 物理区间上界写回 mount.geom。
    int init(mount& m);

    void shutdown();

    /**
     * inum → (8K 片首块, 片内字节偏移)。越界 / 逻辑洞 / 未挂载 → false。
     * 片首块恒偶（8K 片可 read_piece/write_piece）。
     */
    bool locate(const mount& m, uint64_t ino, uint64_t* piece_blk, uint64_t* off) const;

    /**
     * fr 用尽时增片（god `inode_data_plane_t::grow_locked` 对位）：
     *   · 2k 块、8K 对齐（blk_alloc(2k, 1)，align_log2 = 1 块），失败 k 折半重试到 1；
     *   · 先试**物理尾**（与最后一条映射紧邻 → 扩尾合并；这也是 god 的
     *     merge 分支），否则插入新 extent（lblk = pieces×2）；
     *   · 映射落位后再把 [old_pieces×32, k×32) 计入 fr（god 同序）；
     *   · 任一步失败退片（块归还位图 + 映射/片数/fr 全复原）。
     * @return RC_OK / RC_ERR_NO_BLOCK / RC_ERR_STATE / RC_ERR_IO
     */
    int grow(mount& m, uint32_t batch_pieces);

    /// 提交第一阶段：按需**重建**映射树（tree 态）或算出 direct ctl；只写节点。
    int prepare(mount& m);

    /// 提交第一阶段失败：丢弃新建的树（SB 未换，旧结构只读）。
    void abort(mount& m);

    /// 提交第二阶段（SB 已成功换根后）：采纳新态 + 旧树节点挂 pending(0)。
    void finalize(mount& m);

    /* ── 观察口（自测 / 调试；不构成盘面契约）── */
    bool     dirty() const { return dirty_; }
    uint32_t extent_count() const { return n_; }
    const ip_extent* extent_at(uint32_t i) const { return (i < n_) ? &ext_[i] : nullptr; }
    uint64_t pieces() const { return pieces_; }
    uint64_t committed_pieces() const { return committed_pieces_; }
    bool     disk_is_direct() const { return disk_direct_; }
    uint64_t disk_ptr() const { return disk_direct_ ? disk_base_ : disk_root_; }
    uint64_t built_ctl() const { return new_ctl_; }
    bool     prepared() const { return prepared_; }

private:
    bool push(uint64_t lblk, uint64_t phys, uint64_t length);
    void clear();

    const heap_env_t* heap_ = nullptr;  ///< 堆能力（init 时取自 mount；nullptr = 迁移期旧路径）
    ip_extent* ext_ = nullptr;      ///< lblk 升序映射表（堆，append-only）
    uint32_t   n_   = 0;
    uint32_t   cap_ = 0;

    uint64_t pieces_           = 0;  ///< 内存片数（= SB.pieces 的内存真值）
    uint64_t committed_pieces_ = 0;  ///< 上次成功换 SB 的片数

    bool     disk_direct_ = true;    ///< 盘上当前态（boot 读 / finalize 采纳）
    uint64_t disk_base_   = 0;       ///< direct 态物理首块
    uint64_t disk_root_   = ip_ptr_invalid;  ///< tree 态根块（INVALID = 无）

    bool     dirty_    = false;      ///< 映射或片数变更，等下一次 sync 提交
    bool     prepared_ = false;      ///< prepare() 已建好新结构（未换 SB）
    uint64_t new_ctl_  = 0;          ///< prepare() 算出的新 ctl
    uint64_t new_tree_root_ = ip_ptr_invalid; ///< prepare() 新建的树根（direct 态 = INVALID）
};

} // namespace rfs
