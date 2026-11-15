#pragma once
/**
 * rfs_alloc_core.h — fs_allocator 语义翻译（**纯内存 · 宿主可链接 · 无 I/O**）
 *
 * 真值来源：ravenfs/include/ravenfs/fs_allocator.hpp 与 juvenile_god/ 两个 .cpp。
 * 本文件只翻译「语义与不变量」，不搬 STL / Boost / 异常：
 *
 *   · block 组：mgr_slice_t（片内主从红黑树、全局位号、best-fit 头部下挖、
 *               free_interval 邻接融合、soft_occupy 锚定前缀）+ 路由
 *               （2^n 片数推导、per-CPU preferred、try_lock 忙则换片、
 *                定点对阻塞抢锁、跨片释放 / 跨片锚定续圈）；
 *   · inode 面：fr 主从红黑树（best-fit、幂等释放、不合并）+ extent 翻译树
 *               （append-only、逻辑尾邻接扩尾）+ grow 增片；
 *   · 元素内存：rfs_elem_region（挂载期一次要够、bump + 空闲链、**稳态零分配**）。
 *
 * 与 god 的三处**刻意差异**（均属内核化，不改变语义）：
 *   1. 从树用 Ktemplats::RBTreeIntrusive（节点嵌在元素里，零分配），
 *      元素本身来自 rfs_elem_region；FREE/切分需要的新元素一律「先备后用」；
 *   2. extent 树用 Ktemplats::RBTree（容器拥有节点），节点池覆写
 *      allocate_node/deallocate_node；insert 失败返回 false，树不动；
 *   3. 不移植 wring_tail / DEFRAG / 跨片软分配：本层不提供对应入口。
 *
 * 世界边界：
 *   · 本文件**不 include** rfs_platform.h / rfs_internal.h / mount / I/O；
 *     宿主单测直接链接 rfs_alloc_core.cpp；
 *   · 锁只在本层出现（USER_MODE = std::mutex/std::shared_mutex；
 *     init/panic = 空实现）。**kernel.elf 接线时必须换成 kmutex/krwlock**，
 *     见文件末尾 TODO。
 *   · 错误码统一 RC_*（ravenfs/rc.hpp）；成功 = RC_OK，失败树/位图状态不变
 *     （「先备后用」；释放类不可逆的路径除外，逐条注明）。
 */

#include <stdint.h>
#include <stddef.h>

#include "ravenfs/rc.hpp"
#include "lib/Ktemplats.h"

#if defined(USER_MODE)
#include <mutex>
#include <shared_mutex>
#endif

namespace rfs {

/* ════════════════════════════════════════════════════════════════════════
 * 锁（世界选择）
 *
 * USER_MODE  → 与 god 对位的可睡眠原语；
 * 其余世界   → 空实现（init.elf / panic.elf 的「同一时刻只有一个执行流」
 *              平台承诺）。kernel.elf 不能沿用空实现：接线时按
 *              Docs/ravenfs/allocator_port_wheels_draft.md §7 换成
 *              Scheduler/sleep_sync.h 的 kmutex / krwlock（RAII guard 同形）。
 * ════════════════════════════════════════════════════════════════════════ */
#if defined(USER_MODE)
using rfs_mutex  = std::mutex;
using rfs_rwlock = std::shared_mutex;
#else
class rfs_mutex {
public:
    void lock() {}
    bool try_lock() { return true; }
    void unlock() {}
};
class rfs_rwlock {
public:
    void lock() {}
    void unlock() {}
    void lock_shared() {}
    void unlock_shared() {}
};
#endif

/**
 * 极小 RAII guard（避免依赖 <mutex> 的 lock_guard 在非 USER_MODE 世界缺席）。
 */
class rfs_mutex_guard {
public:
    explicit rfs_mutex_guard(rfs_mutex& m) : m_(m) { m_.lock(); }
    ~rfs_mutex_guard() { m_.unlock(); }
    rfs_mutex_guard(const rfs_mutex_guard&) = delete;
    rfs_mutex_guard& operator=(const rfs_mutex_guard&) = delete;
private:
    rfs_mutex& m_;
};
class rfs_rwlock_shared {
public:
    explicit rfs_rwlock_shared(rfs_rwlock& l) : l_(l) { l_.lock_shared(); }
    ~rfs_rwlock_shared() { l_.unlock_shared(); }
    rfs_rwlock_shared(const rfs_rwlock_shared&) = delete;
    rfs_rwlock_shared& operator=(const rfs_rwlock_shared&) = delete;
private:
    rfs_rwlock& l_;
};
class rfs_rwlock_unique {
public:
    explicit rfs_rwlock_unique(rfs_rwlock& l) : l_(l) { l_.lock(); }
    ~rfs_rwlock_unique() { l_.unlock(); }
    rfs_rwlock_unique(const rfs_rwlock_unique&) = delete;
    rfs_rwlock_unique& operator=(const rfs_rwlock_unique&) = delete;
private:
    rfs_rwlock& l_;
};

/* ════════════════════════════════════════════════════════════════════════
 * rfs_elem_region — 挂载期一次要够的**元素内存区**（页组 + bump）
 *
 * 名字不叫 HCB：kernel.elf 的 HCB 是 kpoolmemmgr 的 Heap Control Block
 * （每 CPU 多堆、2 MiB/堆、位图空闲管理）。本类**不是**那层东西，也不走
 * kpoolmemmgr：它是 mount 期按预分析一次要到的连续页组，只做 8 字节对齐
 * bump，不做释放。把它叫 HCB 会让人误以为走了内核堆。
 *
 * 归属：本类**不持有**内存（无 malloc / 无 platform_dma_alloc）。
 *   · kernel.elf：mount 用 platform_dma_alloc 要页组，attach 进来；卸载时
 *     platform_dma_free；
 *   · 宿主单测：测试自己 aligned_alloc / free（见 src/tests/*）。
 * 这样同一份 .o 在 init / panic / kernel 三世界里都不用编译期宏。
 *
 * 分配全在挂载/建树期完成；运行期只从各池的**空闲链**取还，不再向本区要。
 * 线程安全：无锁；只在装配期（单线程）使用。
 * ════════════════════════════════════════════════════════════════════════ */
class rfs_elem_region {
public:
    rfs_elem_region() = default;
    rfs_elem_region(const rfs_elem_region&) = delete;
    rfs_elem_region& operator=(const rfs_elem_region&) = delete;

    /// 绑定页组（调用方保证生命周期覆盖整个挂载期；不要求已清零）。
    void attach(uint8_t* base, uint64_t bytes);
    /// 解绑（不动内存；free 由调用方负责）。
    void detach();

    /// bump 一段；bytes==0 返回 nullptr（调用方按「没有」处理）；空间不足 nullptr。
    void* alloc(uint64_t bytes, uint64_t align = 8);

    uint64_t capacity() const { return bytes_; }
    uint64_t used() const { return off_; }
    uint64_t remaining() const { return bytes_ - off_; }
    uint8_t* base() const { return base_; }

private:
    uint8_t* base_ = nullptr;
    uint64_t bytes_ = 0;
    uint64_t off_ = 0;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 空闲面 fr — 主从双侵入树（一对元素挂两棵树）
 *
 * 主树 by base（唯一真相源）；从树 by (len, base)（best-fit 索引）。
 * 单位 = inode（256B 槽），坐标 = inode 序号。
 * 纪律（逐条对位 god / 现有 fr_allocator）：
 *   · 插入 = 主树先、从树后；删除 = 从树先、主树后；
 *   · alloc = best-fit 取 len 最小（同 len 取 base 最小），头部下挖；
 *   · free_inode = 幂等、单槽、**邻接不合并**（god inode 面的实际语义）；
 *   · 装载拒绝 base==0 / 越界 / 重叠；纯邻接合法；len==0 跳过；
 *   · 元素来自 FR 池：free_inode 纯插入时先 take，池空 → RC_ERR_STATE，树不动。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_fr_range {
    uint64_t base;
    uint64_t len;
};

struct rfs_fr_elem {
    uint64_t base;
    uint64_t len;
    rfs_fr_elem* next_free;                 ///< 池空闲链（仅在链上有效）
    Ktemplats::RBIntrusiveNode by_base;      ///< 主树钩子
    Ktemplats::RBIntrusiveNode by_size;      ///< 从树钩子
};

struct rfs_fr_base_hooks {
    static Ktemplats::RBIntrusiveNode& node(rfs_fr_elem& e) { return e.by_base; }
    static rfs_fr_elem& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<rfs_fr_elem*>(
            reinterpret_cast<char*>(&n) - offsetof(rfs_fr_elem, by_base));
    }
};
struct rfs_fr_size_hooks {
    static Ktemplats::RBIntrusiveNode& node(rfs_fr_elem& e) { return e.by_size; }
    static rfs_fr_elem& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<rfs_fr_elem*>(
            reinterpret_cast<char*>(&n) - offsetof(rfs_fr_elem, by_size));
    }
};

/* 模板非类型参数要求外部链接：在 .cpp 定义。 */
int rfs_fr_cmp_base(const rfs_fr_elem& a, const rfs_fr_elem& b);
int rfs_fr_cmp_size(const rfs_fr_elem& a, const rfs_fr_elem& b);

using rfs_fr_pos_tree  = Ktemplats::RBTreeIntrusive<rfs_fr_elem, rfs_fr_base_hooks,
                                                   rfs_fr_cmp_base>;
using rfs_fr_size_tree = Ktemplats::RBTreeIntrusive<rfs_fr_elem, rfs_fr_size_hooks,
                                                   rfs_fr_cmp_size>;

struct rfs_fr_cfg {
    const rfs_fr_range* ranges = nullptr;  ///< 初始空闲段（可空，count=0）
    uint64_t count = 0;                     ///< 初始空闲段条数
    uint64_t total_inodes = 0;              ///< 合法 inode 空间 [0, total)
    uint64_t capacity = 0;                  ///< 元素池上限；0 → count
};

class fr_space {
public:
    fr_space() = default;
    fr_space(const fr_space&) = delete;
    fr_space& operator=(const fr_space&) = delete;

    /// 建池 + 装载。
    /// @return RC_OK / RC_ERR_STATE（池空 / 越界 / 重叠；失败后树为空、池复原）
    int init(const rfs_fr_cfg& cfg, rfs_elem_region* region);

    /// 拆树并把元素全部归还池（幂等）。
    void clear();

    /// best-fit 取 1 个 inode（头部下挖）。空 → RC_ERR_NO_INODE。
    int alloc(uint64_t* out_inum);

    /// 单槽释放：inum==0/越界 → RC_OK（忽略）；已空闲 → RC_OK（幂等）；
    /// 池空 → RC_ERR_STATE（树不动）。
    int free_inode(uint64_t inum);

    /// grow 注入一段新空闲 inode（纯插入，不合并）。池空 → RC_ERR_STATE。
    int add_range(uint64_t base, uint64_t len);

    /// 预取一个元素（grow「先备后用」：extent 变更前先占住，变更后 add_range
    /// 必有元素，失败面归零）。已预取 → true。
    bool reserve();
    void unreserve();

    /// 增长合法空间上界（只由 grow 在 extent 落位后调用）。
    void set_total(uint64_t total_inodes) { total_inodes_ = total_inodes; }

    bool contains(uint64_t inum) const;

    uint64_t entry_count() const { return count_; }
    uint64_t free_count() const { return free_; }
    uint64_t capacity() const { return pool_cap_; }
    /// 池 bump 高水位（= 历史最大同时元素数；free 复用不增长）。
    uint64_t pool_used() const { return pool_used_; }
    bool     inited() const { return inited_; }

    /// 按 base 升序导出（最多 cap 条）；返回实际条数。
    uint64_t dump(rfs_fr_range* out, uint64_t cap) const;

    /// 双树一致性自检（O(n)，调试/单测用）：从 ⊆ 主、计数字段对账。
    bool check() const;

private:
    rfs_fr_elem* pool_take();
    void         pool_give(rfs_fr_elem* e);
    void         free_elem(rfs_fr_elem* e);          ///< clear 用：摘双树 + 归还
    bool         insert_both(rfs_fr_elem* e);        ///< 主先从后；失败回滚主
    void         erase_both(rfs_fr_elem* e);         ///< 先从主后

    rfs_fr_elem* pool_ = nullptr;      ///< 池首（elem_region 连续数组）
    rfs_fr_elem* free_list_ = nullptr; ///< 空闲链
    rfs_fr_elem* reserved_ = nullptr;  ///< grow 预取槽
    uint64_t     pool_cap_ = 0;
    uint64_t     pool_used_ = 0;       ///< 已从 bump 取出的元素数

    rfs_fr_pos_tree  pos_;
    rfs_fr_size_tree size_;
    uint64_t count_ = 0;
    uint64_t free_ = 0;
    uint64_t total_inodes_ = 0;
    bool     inited_ = false;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 翻译面 — extent 树（key = lblk，容器拥有节点，节点池在 elem_region）
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_inode_extent {
    uint64_t lblk;      ///< 逻辑 4K 块起点（偶、稠密无洞）
    uint64_t phys;      ///< 物理 FS_block 起点（偶、8K 片基）
    uint64_t length;    ///< 逻辑块数（偶且 > 0）
};
int rfs_ip_cmp(const rfs_inode_extent& a, const rfs_inode_extent& b);

class rfs_extent_tree : public Ktemplats::RBTree<rfs_inode_extent, rfs_ip_cmp> {
public:
    using Base = Ktemplats::RBTree<rfs_inode_extent, rfs_ip_cmp>;
    using Node = Base::Node;

    /**
     * @param capacity 节点池上限（≥ 初始 extent 条数；余量供 grow 追加）
     * @return RC_OK / RC_ERR_STATE（region 不够）
     */
    int init(rfs_elem_region* region, uint64_t capacity);
    void reset();                                 ///< clear + 节点全部回池
    uint64_t in_use() const { return used_; }
    uint64_t capacity() const { return cap_; }

    /// 按 lblk 取覆盖该逻辑块的映射；未命中 nullptr（调用方在锁内用）。
    const rfs_inode_extent* find_cover(uint64_t lblk) const;

protected:
    Node* allocate_node(const rfs_inode_extent& val) override;
    void  deallocate_node(Node* node) override;

private:
    rfs_elem_region* region_ = nullptr;
    Node*    pool_ = nullptr;
    Node*    free_list_ = nullptr;
    uint64_t cap_ = 0;
    uint64_t bump_ = 0;
    uint64_t used_ = 0;
};

/* ════════════════════════════════════════════════════════════════════════
 * block 片 — mgr_slice_t 翻译（全局位号、位粒度、主从侵入树）
 *
 * 与 god 的差异只有容器与内存：元素来自本片自己的 elem_region 池；所有操作在
 * **调用方持片锁**下执行（本类不自锁）。enable 一次性消费调用方位图切片，
 * 之后不再引用它（与 god「借阅非持有」一致）。
 *
 * 位极性：1 = 已占用、0 = 空闲（与 god / 盘上位图一致）。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_blk_run {
    uint64_t base;
    uint64_t len;
};

struct rfs_blk_elem {
    uint64_t base;
    uint64_t len;
    rfs_blk_elem* next_free;
    Ktemplats::RBIntrusiveNode by_base;
    Ktemplats::RBIntrusiveNode by_size;
};
struct rfs_blk_base_hooks {
    static Ktemplats::RBIntrusiveNode& node(rfs_blk_elem& e) { return e.by_base; }
    static rfs_blk_elem& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<rfs_blk_elem*>(
            reinterpret_cast<char*>(&n) - offsetof(rfs_blk_elem, by_base));
    }
};
struct rfs_blk_size_hooks {
    static Ktemplats::RBIntrusiveNode& node(rfs_blk_elem& e) { return e.by_size; }
    static rfs_blk_elem& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<rfs_blk_elem*>(
            reinterpret_cast<char*>(&n) - offsetof(rfs_blk_elem, by_size));
    }
};
int rfs_blk_cmp_base(const rfs_blk_elem& a, const rfs_blk_elem& b);
int rfs_blk_cmp_size(const rfs_blk_elem& a, const rfs_blk_elem& b);

using rfs_blk_pos_tree  = Ktemplats::RBTreeIntrusive<rfs_blk_elem, rfs_blk_base_hooks,
                                                    rfs_blk_cmp_base>;
using rfs_blk_size_tree = Ktemplats::RBTreeIntrusive<rfs_blk_elem, rfs_blk_size_hooks,
                                                    rfs_blk_cmp_size>;

struct rfs_blk_slice_cfg {
    const uint8_t* bits = nullptr;   ///< 本片位图源（1=占用）；调用返回后不再引用
    uint64_t origin = 0;             ///< 本片在全局位号系的起点
    uint64_t count = 0;              ///< 本片位数
    uint64_t capacity = 0;           ///< 元素池上限（0 → 初始 run 数；余量供切分）
};

class blk_slice {
public:
    blk_slice() = default;
    blk_slice(const blk_slice&) = delete;
    blk_slice& operator=(const blk_slice&) = delete;

    /// 从位图切片建双树。@return RC_OK / RC_ERR_STATE（参数非法 / 池不够）
    int init(const rfs_blk_slice_cfg& cfg, rfs_elem_region* region);

    /// 拆树、元素回池（幂等）。init 的对位。
    void shutdown();

    /// 硬分配：片内 best-fit + 头部上挖 + 2^align_log2 对齐；不部分分配。
    /// 池空（需要劈出新余段）→ RC_ERR_STATE，树不动。
    int alloc_hard(uint8_t align_log2, uint64_t need, uint64_t* out_base);

    /// 释放 + 邻接融合；重叠 → RC_ERR_OVERLAP，越界 → RC_ERR_STATE。
    /// 纯插入且池空 → RC_ERR_STATE，树不动。
    int free_interval(uint64_t base, uint64_t len);

    /// 锚定软占领：从 base 起认领连续空闲前缀，≤ len - *rest。
    /// **rest 入 = 已满足量**（god 口径）；出 = 总缺口。
    int soft_occupy(uint64_t base, uint64_t len, uint64_t* rest);

    /// val=false 断言全空闲；val=true 断言全占用。
    int test_interval(bool val, uint64_t base, uint64_t len) const;

    /// 按 base 升序导出全部空闲区间；返回实际条数（cap 不足只导出 cap 条）。
    uint64_t dump(rfs_blk_run* out, uint64_t cap) const;

    uint64_t free_count() const { return free_count_; }
    uint64_t origin() const { return origin_; }
    uint64_t bits() const { return bits_; }
    uint64_t capacity() const { return pool_cap_; }
    /// 池 bump 高水位（= 历史最大同时元素数）。
    uint64_t pool_used() const { return pool_used_; }
    bool     workable() const { return workable_; }
    /// 双树一致性 + 空闲总量自检（O(n)，调试/单测用）。
    bool check() const;

    /// 片锁（路由层持有；本类方法要求调用方已持锁，自身不加锁）。
    mutable rfs_mutex lock;

private:
    rfs_blk_elem* pool_take();
    void          pool_give(rfs_blk_elem* e);
    void          free_elem(rfs_blk_elem* e);
    bool          insert_both(rfs_blk_elem* e);
    void          erase_both(rfs_blk_elem* e);

    const rfs_blk_elem* find_containing(uint64_t base) const;

    rfs_blk_elem* pool_ = nullptr;
    rfs_blk_elem* free_list_ = nullptr;
    uint64_t pool_cap_ = 0;
    uint64_t pool_used_ = 0;

    rfs_blk_pos_tree  pos_;
    rfs_blk_size_tree size_;
    uint64_t origin_ = 0;
    uint64_t bits_ = 0;
    uint64_t free_count_ = 0;
    uint64_t hint_ = 0;      ///< 只进不退（保留 god 字段；分配结果不依赖它）
    bool     workable_ = false;
};

/* ════════════════════════════════════════════════════════════════════════
 * block 路由 — fs_allocator_t block 组翻译
 *
 * 片数推导与 god 一致：n = 2^ceil(log2(cpu_slots))，受「每片 ≥ min_slice_bits」
 * 与「末片非空」约束；per = ceil(ceil(nbits/n)/min_slice_bits)*min_slice_bits。
 * 每片一把 rfs_mutex；分配 try_lock 忙则换片，定点对阻塞抢；绝不双持片锁。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_blk_group_cfg {
    const uint8_t* bitmap = nullptr;  ///< 整卷位图（1=占用）；4K 对齐；只读
    uint64_t nbits = 0;               ///< 位数
    uint32_t cpu_slots = 1;           ///< per-CPU preferred 槽数（≥1）
    uint64_t min_slice_bits = 32768;  ///< 片下限（位）；生产 = 1 个位图块
    uint32_t (*cpu_id)() = nullptr;   ///< 取当前 CPU；nullptr → 恒 0（宿主单测）
    uint64_t slack_per_slice = 0;     ///< 每片元素池在初始 run 数之外的余量
};

class blk_group {
public:
    blk_group() = default;
    blk_group(const blk_group&) = delete;
    blk_group& operator=(const blk_group&) = delete;

    /// 片数组 / preferred / 各片元素池都从 region 取。
    int init(const rfs_blk_group_cfg& cfg, rfs_elem_region* region);

    /// 硬分配（单片完成、不跨片）。
    /// @return RC_OK / RC_ERR_NO_BLOCK（全片无空间）/ RC_ERR_STATE（参数非法或
    ///         某片元素池耗尽；*out 均不动）
    int alloc_hard(uint64_t count, uint8_t align_log2, uint64_t* out_base);

    /// 跨片区间释放（物理连续 run 可跨片）。释放不可逆：已处理段不回滚。
    int free_run(uint64_t base, uint64_t count);

    /// 跨片锚定占领（god block_occupy_soft）：返回 RC_OK（≥1 块）/
    /// RC_ERR_NO_BLOCK（一块未占）；*rest 出 = 缺口。
    int occupy_soft(uint64_t base, uint64_t count, uint64_t* rest);

    /// 某块是否已占用（越界 false）。
    bool test_block(uint64_t blk) const;

    uint64_t free_total() const;
    uint32_t slice_count() const { return slice_count_; }
    uint64_t per_slice_bits() const { return per_slice_bits_; }
    uint32_t cpu_slots() const { return cpu_slots_; }
    uint32_t preferred_of(uint32_t cpu) const;
    /// 各片元素池的 bump 高水位 / 容量（region 标定用）。
    uint64_t elem_used() const;
    uint64_t elem_capacity() const;
    blk_slice* slice(uint32_t i) { return (i < slice_count_) ? &slices_[i] : nullptr; }
    const blk_slice* slice(uint32_t i) const
    {
        return (i < slice_count_) ? &slices_[i] : nullptr;
    }

private:
    blk_slice* slices_ = nullptr;
    uint32_t*  preferred_ = nullptr;
    uint32_t   slice_count_ = 0;
    uint32_t   cpu_slots_ = 0;
    uint64_t   per_slice_bits_ = 0;
    uint32_t (*cpu_id_)() = nullptr;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 数据面 — fr 空闲面 + extent 翻译面 + grow
 *
 * 锁序（硬）：fr > extent、fr > block 片锁（与 god 一致）。
 *   locate = extent 读；alloc = fr 写（用尽 → fr 写内 extent 写 + 片锁）；
 *   free/test = fr 写/读。
 * append-only：运行期只 grow 追加 / 扩尾，不改已有 extent 的映射。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_inode_space_cfg {
    uint64_t pieces = 0;
    const rfs_inode_extent* extents = nullptr;
    uint64_t extent_count = 0;
    const rfs_fr_range* fr = nullptr;
    uint64_t fr_count = 0;
    uint32_t grow_batch_pieces = 1;
    uint64_t fr_capacity = 0;     ///< 0 → fr_count
    uint64_t ext_capacity = 0;    ///< 0 → extent_count
};

struct rfs_inode_loc {
    uint64_t blkbase;      ///< 8K 片起始物理 FS_block（偶）
    uint16_t inblk_offset;  ///< 片内字节偏移 = (inum & 31) × 256
};

class inode_space {
public:
    inode_space() = default;
    inode_space(const inode_space&) = delete;
    inode_space& operator=(const inode_space&) = delete;
    ~inode_space() { shutdown(); }

    /// owner = block 路由（grow 取/退片）；可为 nullptr（纯只读测试）。
    int init(const rfs_inode_space_cfg& cfg, rfs_elem_region* region,
             blk_group* owner = nullptr);
    void shutdown();

    int locate(uint64_t inum, rfs_inode_loc* out) const;
    int alloc(uint64_t* out_inum);
    int free_inode(uint64_t inum);
    bool test_inode(uint64_t inum) const;

    /// 外部注入空闲 inode 区间（增片失败回滚 / 挂载装载用）。
    int add_free_range(uint64_t base, uint64_t len);

    /// 用尽时增片（god grow_locked 对位）。通常由 alloc 内部调用。
    int grow();

    uint64_t pieces() const;
    uint64_t free_total() const;
    uint64_t extent_count() const;
    uint64_t fr_entry_count() const;
    uint64_t fr_pool_used() const;
    uint64_t fr_pool_capacity() const;
    uint64_t dump_fr(rfs_fr_range* out, uint64_t cap) const;
    uint64_t dump_extents(rfs_inode_extent* out, uint64_t cap) const;
    bool fr_check() const;      ///< 单测：fr 双树一致性
    bool extent_ok() const;     ///< 单测：extent 覆盖 [0, pieces*2)
    const fr_space& fr() const { return fr_; }

private:
    int grow_locked();
    int alloc_locked(uint64_t* out_inum);

    blk_group* owner_ = nullptr;
    uint64_t   pieces_ = 0;
    uint32_t   grow_batch_ = 1;

    fr_space fr_;
    rfs_extent_tree ext_;
    mutable rfs_rwlock fr_lock_;
    mutable rfs_rwlock ext_lock_;
};

} // namespace rfs

/* ═══════════════════════════════════════════════════════════════════════
 * TODO(kernel 接线，W4/W8)：把本文件加入 ravenfs_module 之前必须先做：
 *   · rfs_mutex / rfs_rwlock 换成 sleep_sync.h 的 kmutex / krwlock；
 *     由于同一批 .o 同时链进 init.elf / panic.elf（无 Scheduler），
 *     最终形态应是 rfs_platform.h 的**链接期** lock 钩子（init/panic 空实现、
 *     kernel 真实现），而不是编译期宏 —— 否则 kernel.elf 会静默用到空锁。
 *   · rfs_elem_region 的页组由 mount 用 platform_dma_alloc 提供
 *     （大小 = 挂载期预分析）；本层只 attach，不分配、不释放。
 *   · 挂载期把位图 / extent / fr 快照喂给 blk_group / inode_space。
 * ═══════════════════════════════════════════════════════════════════════ */
