#pragma once
/**
 * rfs_alloc.h — 裁剪版 RavenFS 的分配器（W2：block 位图窗口 + inode 数据面 fr）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h>；
 *   · 单线程、同步、无锁；错误一律走 RC_*（<ravenfs/rc.hpp>），不自造错误码。
 *
 * block 位图窗口分配器（2026-10-28 二次拍板：单 4K 窗 + 单调 hint）：
 *   · 位图内存态 = 单个 4K 窗口（= 1 个盘上位图块 = 32768 bit = 128MiB 数据区）；
 *   · 换窗前 dirty 窗必先回写；free 直接切窗清位，无懒返还、无批量状态；
 *   · 跨窗 run 按窗边界分段循环处理，不引入跨窗批量结构；
 *   · 崩溃窗口语义不变：只允许泄漏，不允许同一块被两个 inode 引用
 *     （分配先在位图标 used；写回只发生在 sync / 窗淘汰）。
 *   · 位盘格式零改动：bit 序 / 置位=占用 / 结构区与尾垫恒 1 的不变量照旧。
 *
 * inode 数据面 fr（空闲 inode 区间，扁快照坐标 = inode = 256B）：
 *   · 装载 = 读 SB 指向的快照区首块，magic / crc32 / 条目数交叉校验；
 *   · 分配 = first-fit 从条目 base 切走 count 个 inode 槽；
 *   · 写回 = 整块重写快照区（条目数有变时单块写 SB 提交）。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_platform.h"
#include "lib/Ktemplats.h"
#include "ravenfs/disk_struct_v2.0.h"

namespace rfs {

struct mount;

/* ── 位图窗口粒度：1 窗 = 1 个盘上位图块（4K × 8bit）──
 * 与 rfs_internal.h 的 fs_block_bytes 同值（位图块恒 4K），rfs_alloc.cpp
 * 里有 static_assert 锁死同源；此处不 include rfs_internal.h（避免环形包含）。 */
inline constexpr uint64_t bitmap_window_bytes = 4096;
inline constexpr uint64_t bitmap_window_bits  = bitmap_window_bytes * 8;  ///< 32768 bit = 128MiB 数据区

/**
 * block 位图窗口分配器。挂在 mount 上（boot 内 init，shutdown 幂等）。
 *
 * hint = 下一个候选块号，随分配单调推进（free 不回退）；初值 = 数据区首块
 * （几何推导的结构区上界，绝不落入元数据 / fr / SB / 位图区）。两遍扫描：
 * 从 hint 顺扫到数据区尾，再从数据区首块回扫到 hint；两遍无果 = RC_ERR_NO_BLOCK。
 */
class blk_allocator {
public:
    blk_allocator() = default;
    ~blk_allocator() { shutdown(); }
    blk_allocator(const blk_allocator&) = delete;
    blk_allocator& operator=(const blk_allocator&) = delete;

    /// boot 后调用：绑定 mount 并推导 hint = 数据区首块。先 shutdown，幂等。
    bool init(mount* m);

    /**
     * 分配 count 个连续 FS_block；成功 *base = 首块。
     * @return RC_OK / RC_ERR_NO_BLOCK（两遍无果或需求超数据区）/
     *         RC_ERR_STATE（参数非法）/ RC_ERR_IO（窗口 I/O 失败）。
     */
    int alloc_contiguous(uint64_t count, uint64_t* base);

    /**
     * 带对齐的连续分配（W6：B+tree 节点恒 8K = 2 块、起点必须 2 块对齐，
     * 盘结构纪律「物理片 8K 对齐」）。align 单位 = FS_block，必须 ≤ count。
     * 语义与 alloc_contiguous 相同（两遍扫描 / 先标 used / hint 单调）。
     */
    int alloc_aligned(uint64_t count, uint64_t align, uint64_t* base);

    /**
     * 软分配（W6 extent 回退的主力，对齐 god `block_alloc_soft`）：从 hint
     * 起找**首个空闲块**，把它所在连续空闲 run **最多 want 块**整段占下。
     *
     * @param got 成功时 = 实占块数 ∈ [1, want]（run 比 want 短就只占 run）。
     * @return RC_OK / RC_ERR_NO_BLOCK（两遍无空闲位）/ RC_ERR_STATE /
     *         RC_ERR_IO。与 alloc_contiguous 的差别：不要求一次满足 want，
     *         所以碎片卷上也能每次至少拿到 1 块（调用方循环榨取）。
     *         失败面零副作用（一块都没占）。
     */
    int alloc_soft(uint64_t want, uint64_t* base, uint64_t* got);

    /**
     * 原地扩尾（W5 追加走这条，不重拷旧数据）：从 after_base（已持有 run 的
     * 物理尾块）的紧邻块起做**前缀认领**，最多 count 块——逐块验证空闲，
     * 遇首个占用位即止（对齐真 block_occupy_soft 的 AL_BLK_OCCUPY_* 语义）。
     *
     * @param got 成功时 = 实占块数 *got ∈ [1, count]：== count 全满足；
     *            < count 为**部分认领**（前缀断），调用方对剩余走拷贝/extent 回退。
     *            调用方必须检查 *got，不得假定全额。
     * @return RC_OK（含部分认领）/ RC_ERR_NO_BLOCK（一位未占，*got = 0）/
     *         RC_ERR_STATE（参数非法或结构区）/ RC_ERR_IO（窗口 I/O 失败）。
     * 被占块零部分占用：认领的只是 [tail, tail+*got)，不会越界覆盖他人块。
     */
    int occupy_tail(uint64_t after_base, uint64_t count, uint64_t* got);

    /// 释放 [base, base + count)：目标不在窗内 = 直接切窗过去清位。hint 不回退。
    int free_run(uint64_t base, uint64_t count);

    /// dirty 窗回写（调用链顺序将来是 位图→fr→SB→flush，W4 接线）。
    int sync();

    /// 卸载：兜底 best-effort 落盘 dirty 窗（失败只泄漏、不双发）+ 释放窗口页。幂等。
    void shutdown();

    /* ── 观察口（自测 / 调试用，不构成盘面契约）── */
    uint64_t hint() const { return hint_; }
    uint64_t data_start() const { return data_start_; }
    uint64_t data_end() const { return data_end_; }
    bool     window_valid() const { return win_valid_; }

private:
    bool load_window(uint64_t win);                     ///< 切窗（旧窗 dirty 必先回写）
    int  find_free_run(uint64_t need, uint64_t align, uint64_t from, uint64_t to,
                       uint64_t* out);
    int  mark_range(uint64_t base, uint64_t count, bool used);   ///< 跨窗按窗边界分段
    bool first_used(uint64_t base, uint64_t count, uint64_t* off); ///< 首个占用位（认领半程）

    mount*   m_          = nullptr;
    dma_mem  win_mem_{};                           ///< 窗口页（恰好 1 页，惰性分配）
    uint8_t* win_         = nullptr;               ///< win_mem_.va 的字节视图
    uint64_t win_idx_     = 0;                     ///< 已载入窗口号（窗 w 覆盖块 [w<<15, (w+1)<<15)）
    bool     win_valid_   = false;
    bool     dirty_       = false;
    uint64_t hint_        = 0;                     ///< 单调推进的候选块号
    uint64_t data_start_  = 0;                     ///< 数据区首块（结构区上界）
    uint64_t data_end_    = 0;                     ///< 数据区尾（= bitmap_start，开区间）
};

/**
 * inode 数据面 fr（空闲 inode 区间）——**忠实翻译上帝类**
 * （ravenfs/juvenile_god/fs_allocator.cpp · inode_data_plane_t）的
 * 全量内存主从双红黑树，用 Ktemplats::RBTree 承载（设计方 2026-10-28 拍板：
 * 算法经大量验证，移植可靠性优先于手写简化结构）：
 *
 *   · 主树 by base（唯一真相源；序列化按它升序 = god dump_fr 顺序）；
 *   · 从树 by (len, base)（best-fit 索引：升序首个 len ≥ need 即最优，
 *     同 len 取 base 最小者）；
 *   · 装载：magic / crc32 / 条目数交叉校验 + base≠0、越界、重叠拒绝
 *     （邻接合法；len==0 条目跳过，与 god 同口径）；
 *   · 分配：best-fit 取区间**头部下挖**，残余 (base+need, len-need) 回插；
 *   · 释放：free_inode 幂等、单 inode、**邻接不合并**——god 的 inode 面
 *     就是这条语义（融合只存在于 block slice 的 free_interval，不在本面）；
 *   · fr_free_ = 空闲 inode 总数（god 同名字段语义）。
 *
 * 规模与内存：条目数受快照容量约束（fr_mem_max_entries）；树节点走
 * init/panic 世界的 operator new（init.elf → g_init_heap），最坏 ~2×252 节点
 * ≈ 28KB，与 block 位图 1MiB 不是一个量级，不构成 panic 现场负担。
 */
inline constexpr uint64_t fr_mem_max_entries = (bitmap_window_bytes - 64) / 16;

/// fr 区间（inode 坐标；主从双树各持一份副本，成对增删）
struct fr_interval {
    uint64_t base;
    uint64_t len;
};

/* 比较器（god fs_pos_less / 从树复合序对位）。
 * 必须是具外部链接的函数：Ktemplats::RBTree 的 Compare 是模板非类型参数。 */
int cmp_fr_pos(const fr_interval& a, const fr_interval& b);    ///< base 升序（唯一）
int cmp_fr_size(const fr_interval& a, const fr_interval& b);   ///< (len,base) 升序

/**
 * inode 数据面 fr：主从双红黑树的装载 / best-fit 分配 / 幂等释放 / 写回。
 * 挂在 mount 上（boot 内 load，shutdown 幂等）。
 */
class fr_allocator {
public:
    fr_allocator() = default;
    ~fr_allocator() { shutdown(); }
    fr_allocator(const fr_allocator&) = delete;
    fr_allocator& operator=(const fr_allocator&) = delete;

    /// boot 内调用：读 SB 指向的快照区首块并校验（magic / crc32 / 条目数交叉）。
    int load(mount* m);

    /// best-fit 从 fr 切走 count 个连续 inode 槽（头部下挖）；成功 *ino = 首槽。
    int alloc(uint64_t count, uint64_t* ino);

    /// 释放单个 inode 槽：幂等、邻接不合并、idx0 与越界忽略（god free_inode 语义）。
    int free_inode(uint64_t inum);

    /// 该 inode 当前是否空闲（god fr_contains：upper_bound 的前驱覆盖判定）。
    bool contains(uint64_t inum) const;

    /// 写回快照区（按主树 base 升序；条目数有变时追加单块 SB 提交）。clean 时 no-op。
    int sync();

    /// 卸载：兜底 best-effort 落盘 dirty 快照（失败只泄漏）+ 按从树→主树顺序拆树。
    void shutdown();

    /* ── 观察口（自测 / 调试用，不构成盘面契约）── */
    uint64_t entry_count() const { return entry_count_; }   ///< 双树条目数（= 主树节点数）
    uint64_t free_inodes() const { return fr_free_; }       ///< 空闲 inode 总数
    /// 按主树 base 升序导出前 cap 条（返回实际条数）。
    uint64_t dump(inode_dataplane_coordinate_free_range_t* out, uint64_t cap) const;
    uint64_t region_base() const { return region_base_; }
    uint64_t region_blocks() const { return region_blocks_; }
    bool     loaded() const { return loaded_; }

private:
    bool insert_both(uint64_t base, uint64_t len);          ///< 主树先、从树后
    bool erase_both(const fr_interval& iv);                 ///< 从树先、主树后

    mount* m_ = nullptr;
    Ktemplats::RBTree<fr_interval, cmp_fr_pos>  pos_;       ///< 主树：base 唯一
    Ktemplats::RBTree<fr_interval, cmp_fr_size> size_;      ///< 从树：(len,base)
    uint64_t entry_count_   = 0;
    uint64_t fr_free_       = 0;   ///< 空闲 inode 总数（god fr_free_ 对位）
    uint64_t region_base_   = 0;   ///< 快照区首块（SB.inode_data_fr_ctl.ptr）
    uint64_t region_blocks_ = 0;   ///< 区块数（由 hdr.capacity 推导）
    uint64_t capacity_      = 0;   ///< 区内容量（hdr.capacity；写回不越它）
    bool     loaded_        = false;
    bool     dirty_         = false;
};

} // namespace rfs
