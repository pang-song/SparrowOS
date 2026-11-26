#pragma once
/**
 * rfs_alloc.h — 裁剪版 RavenFS 的分配器（W2：block 位图窗口 + inode 数据面 fr）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h>；
 *   · 单线程、同步、无锁；错误一律走 RC_*（<ravenfs/rc.hpp>），不自造错误码。
 *
 * block 块分配（W4，2026-11-18 换芯）：
 *   旧的「4K 位图窗口 + hint 扫描」的 blk_allocator 已删除；块操作全部走
 *   mount 的 blk_* 包装 → `blk_group`（单分片，位图全量常驻，见 rfs_internal.h）。
 *   本文件保留 inode 数据面 fr 的空闲区间装载 / 分配 / 写回。
 *
 * inode 数据面 fr（空闲 inode 区间，扁快照坐标 = inode = 256B）：
 *   · 装载 = 读 SB 指向的快照区（W7.5 起可多块），magic / crc32 / 条目数 /
 *     capacity 交叉校验；
 *   · 分配 = best-fit（主从双树）从最小可用区间头部下挖；
 *   · 写回 = 整段重写快照；**条目数变化或片数变化 → 先换新区（capacity=cnt）、
 *     再单块写 SB 换指针，旧区延迟释放**（掉电只会留孤儿区 = 泄漏）。
 */
#include <stdint.h>
#include <new>                          /* placement new：RBTree 节点走注入堆 */
#include "init/ravenfs/rfs_platform.h"
#include "abi/env_properties.h"         /* heap_env_t */
#include "lib/Ktemplats.h"
#include "ravenfs/disk_struct_v2.0.h"

namespace rfs {

struct mount;

/* 位图粒度常量已随块分配器换芯（W4，2026-11-18）移到 rfs_internal.h：
 * `bitmap_block_bytes` / `bitmap_block_bits`。本文件不再持有窗口概念。 */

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
 * 规模与内存：W7.5 起快照区按条目数**重分配**（多块），条目上限不再是
 * 单块 252 条；内存约束回到「条目数 ≤ inode 总数」（每个条目至少覆盖 1 个
 * inode）。树节点走 init/panic 世界的 operator new（init.elf → g_init_heap），
 * 2 棵树 × 条目数 × ~56B，1024 inode 的卷最坏 ~115KB，仍远小于 1MiB 位图。
 *
 * fr_mem_max_entries 是 W2 单块快照时代的容量常量，**只作历史参考**：
 * load 不再用它拒绝盘面（W7.5 的多块快照合法），见 rfs_alloc.cpp。
 */
inline constexpr uint64_t fr_mem_max_entries = (4096 - 64) / 16;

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
 * fr 的 RBTree 节点**必须走注入堆**（rfs_env.h 接线条款：分配器节点缓冲属于
 * 核心堆账，不属于世界的 ::operator new）。默认 RBTree 用 `new Node`：
 *   · init 世界 → 全局 operator new → 2 MiB 的 init 堆，OOМ 是 trap；
 *   · 真实脏卷（46k 条 fr）两棵树 ≈ 4.4 MB，必爆。
 * 因此派生两个树类型，把 allocate_node / deallocate_node 覆写到 env heap：
 * OOM 变成可回滚的 nullptr（insert 返回 false），盘面一位不动。
 *
 * 析构纪律（Ktemplats.h 头注）：RBTree 基类没有虚析构，节点释放只能靠
 * **派生类析构先 clear()**；否则成员树析构时节点全部泄漏。heap_ 是派生类
 * 成员，析构顺序在基类之后……所以 clear() 必须在 ~fr_*_tree 函数体内、
 * heap_ 仍然有效时完成。
 */
class fr_pos_tree : public Ktemplats::RBTree<fr_interval, cmp_fr_pos> {
public:
    ~fr_pos_tree() { this->clear(); }
    void bind_heap(const heap_env_t* h) { heap_ = h; }

protected:
    using Base = Ktemplats::RBTree<fr_interval, cmp_fr_pos>;
    using Node = typename Base::Node;
    Node* allocate_node(const fr_interval& val) override
    {
        if (heap_ == nullptr || heap_->alloc == nullptr) return nullptr;
        void* p = heap_->alloc(heap_->ctx, sizeof(Node));
        if (p == nullptr) return nullptr;
        return new (p) Node(val);
    }
    void deallocate_node(Node* n) override
    {
        if (n == nullptr) return;
        n->~Node();
        if (heap_ != nullptr && heap_->free != nullptr)
            heap_->free(heap_->ctx, n);
    }

private:
    const heap_env_t* heap_ = nullptr;
};

class fr_size_tree : public Ktemplats::RBTree<fr_interval, cmp_fr_size> {
public:
    ~fr_size_tree() { this->clear(); }
    void bind_heap(const heap_env_t* h) { heap_ = h; }

protected:
    using Base = Ktemplats::RBTree<fr_interval, cmp_fr_size>;
    using Node = typename Base::Node;
    Node* allocate_node(const fr_interval& val) override
    {
        if (heap_ == nullptr || heap_->alloc == nullptr) return nullptr;
        void* p = heap_->alloc(heap_->ctx, sizeof(Node));
        if (p == nullptr) return nullptr;
        return new (p) Node(val);
    }
    void deallocate_node(Node* n) override
    {
        if (n == nullptr) return;
        n->~Node();
        if (heap_ != nullptr && heap_->free != nullptr)
            heap_->free(heap_->ctx, n);
    }

private:
    const heap_env_t* heap_ = nullptr;
};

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

    /**
     * 增片时把新增的空闲区间计入 fr（god `grow_locked` 里的
     * `insert_both(fr_pos_, fr_size_, old_pieces*32, k*32)` 对位）。
     * 邻接不合并（与 free_inode 同语义）；已是 fr 一部分的区间由调用方保证不重叠。
     */
    int add_free_range(uint64_t base, uint64_t len);

    /// 释放单个 inode 槽：幂等、邻接不合并、idx0 与越界忽略（god free_inode 语义）。
    int free_inode(uint64_t inum);

    /**
     * 崩溃恢复：用「已用 inode 位图」重建内存态空闲集。
     *
     * 背景（2026-11-26）：inode 写入是即时写穿，而 fr 快照只在 meta_sync 落盘；
     * 掉电后盘上 fr 会把已分配的 inode 仍当空闲 —— 下次挂载再分配就会覆盖
     * 活 inode（实测把 `sparrowOS_logs/` 目录本身覆盖成普通文件）。本函数按
     * 调用方算出的可达集（bit=1 = used，覆盖 [0, total)）重建空闲区间。
     *
     * 只在**已经确认上次会话非正常结束**时由 mount::reconcile_inode_free_set
     * 调用；重建后在原快照区就地重写（容量不足 → RC_ERR_NOT_SUPPORTED，
     * 绝不从脏位图分配新块），再交由调用方 sync()。
     *
     * @param used   已用位图（小端位序：used[i>>3] & (1<<(i&7))）
     * @param total  inode 总数（含 root 0）
     * @return RC_OK / RC_ERR_STATE（参数/未装载/OOM，失败后 dirty_ 保持 false）/
     *         RC_ERR_NOT_SUPPORTED（空闲区间数超出当前快照区容量）
     */
    int rebuild_from_used(const uint8_t* used, uint64_t total);

    /// 该 inode 当前是否空闲（god fr_contains：upper_bound 的前驱覆盖判定）。
    bool contains(uint64_t inum) const;

    /**
     * 提交全部元数据（W7.5 起是 sync 的**唯一编排点**）：
     *   ① 映射面 prepare（需要时重建 inode 数据面 B+tree，节点先落盘）；
     *   ② fr 快照：capacity 不足 / 片数变化 → 新块（1 块对齐，capacity = count），
     *      否则原地重写；
     *   ③ 新分配（树节点 / 新快照区）的位图落盘；
     *   ④ io.flush → **单块写 SB**（ctl / pieces / fr ptr / fr count 一起可见）；
     *   ⑤ finalize：旧映射树节点、旧 fr 区挂 pending(0) 并延迟释放。
     * 任一步失败：旧 SB 不动（新结构已建的节点/区块只泄漏），返回对应 RC。
     * clean 时 no-op。
     */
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
    uint64_t capacity() const { return capacity_; }         ///< 本区条目容量（hdr.capacity）

private:
    bool insert_both(uint64_t base, uint64_t len);          ///< 主树先、从树后
    bool erase_both(const fr_interval& iv);                 ///< 从树先、主树后
    /// 快照区块数 = ceil((64 + count×16) / 4096)（god all_sycn 同式，最少 1 块）
    static uint64_t snapshot_blocks(uint64_t count);
    /// 把 count 条目 + hdr（capacity = count、crc32）整段写到 [base, base+blocks)
    int write_snapshot(mount& m, uint64_t base, uint64_t blocks, uint64_t count);

    mount* m_ = nullptr;
    fr_pos_tree  pos_;                                      ///< 主树：base 唯一
    fr_size_tree size_;                                     ///< 从树：(len,base)
    uint64_t entry_count_   = 0;
    uint64_t fr_free_       = 0;   ///< 空闲 inode 总数（god fr_free_ 对位）
    uint64_t region_base_   = 0;   ///< 快照区首块（SB.inode_data_fr_ctl.ptr）
    uint64_t region_blocks_ = 0;   ///< 区块数（由 hdr.capacity 推导）
    uint64_t capacity_      = 0;   ///< 区内容量（hdr.capacity；写回不越它）
    bool     loaded_        = false;
    bool     dirty_         = false;
};

} // namespace rfs
