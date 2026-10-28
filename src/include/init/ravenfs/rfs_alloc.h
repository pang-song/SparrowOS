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
#include "ravenfs/disk_struct_v2.0.h"

namespace rfs {

struct mount;

/* ── 位图窗口粒度：1 窗 = 1 个盘上位图块（4K × 8bit）──
 * 与 rfs_internal.h 的 fs_block_bytes 同值（位图块恒 4K），rfs_alloc.cpp
 * 里有 static_assert 锁死同源；此处不 include rfs_internal.h（避免环形包含）。 */
inline constexpr uint64_t bitmap_window_bytes = 4096;
inline constexpr uint64_t bitmap_window_bits  = bitmap_window_bytes * 8;  ///< 32768 bit = 128MiB 数据区

/// fr 内存态条目上限（一个 4K 盘上块能装下的条目数 = (4096-64)/16；超过 = NOT_SUPPORTED）
inline constexpr uint64_t fr_mem_max_entries = (bitmap_window_bytes - 64) / 16;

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
    int  find_free_run(uint64_t need, uint64_t from, uint64_t to, uint64_t* out);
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
 * inode 数据面 fr（空闲 inode 区间）：装载 / 分配 / 写回（W2）。挂在 mount 上。
 * 条目坐标 = inode（256B），半开区间 [base, base+len)；分配 first-fit。
 */
class fr_allocator {
public:
    fr_allocator() = default;
    ~fr_allocator() { shutdown(); }
    fr_allocator(const fr_allocator&) = delete;
    fr_allocator& operator=(const fr_allocator&) = delete;

    /// boot 内调用：读 SB 指向的快照区首块并校验（magic / crc32 / 条目数交叉）。
    int load(mount* m);

    /// 从 fr 切走 count 个连续 inode 槽；成功 *ino = 首槽索引。
    int alloc(uint64_t count, uint64_t* ino);

    /// 写回快照区（整块重写 hdr + 条目 + crc；条目数有变时追加单块写 SB）。clean 时 no-op。
    int sync();

    /// 卸载：兜底 best-effort 落盘 dirty 快照 + 清内存态。幂等。
    void shutdown();

    /* ── 观察口 ── */
    uint64_t entry_count() const { return entry_count_; }
    const inode_dataplane_coordinate_free_range_t* entries() const { return entries_; }
    uint64_t region_base() const { return region_base_; }
    uint64_t region_blocks() const { return region_blocks_; }
    bool     loaded() const { return loaded_; }

private:
    mount*   m_ = nullptr;
    inode_dataplane_coordinate_free_range_t entries_[fr_mem_max_entries] = {};
    uint64_t entry_count_   = 0;
    uint64_t region_base_   = 0;   ///< 快照区首块（SB.inode_data_fr_ctl.ptr）
    uint64_t region_blocks_ = 0;   ///< 区块数（由 hdr.capacity 推导）
    uint64_t capacity_      = 0;   ///< 区内容量（hdr.capacity；写回不越它）
    bool     loaded_        = false;
    bool     dirty_         = false;
};

} // namespace rfs
