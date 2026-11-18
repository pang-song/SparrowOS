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
 *               （append-only、逻辑尾邻接扩尾）+ grow 增片。
 *
 * 容器形态（2026-11-18 设计方拍板，**替换旧的 rfs_elem_region 固定池**）：
 *
 *   主树 = Ktemplats::RBTree（stl_like：容器拥有节点）→ 节点**必须动态分配**，
 *          内存统一走注入的 `heap_env_t`（abi/env_properties.h）；
 *   副树 = Ktemplats::RBTreeIntrusive（节点嵌在元素里，零分配）。
 *
 * 一份元素只占一块内存：元素作为主树 Node 的 `data` 存在，`by_size` 钩子就在
 * 元素里，副树直接指向它。因此：
 *   · 插入 = 主树先（唯一真相源，可能向 heap 要节点）、从树后（不分配）；
 *   · 删除 = 从树先、主树后（主树 erase 才真正归还节点内存）；
 *   · 主树 erase 不搬 `data`（RBTree 旋转/后继顶替只搬节点指针），
 *     所以元素地址在它存活期间稳定，副树的指针不会悬空。
 *
 * 节点分配纪律：
 *   · 每个主树自带一条**空闲节点链**：erase 下来的节点先挂链，下一次 insert
 *     优先复用 —— 净 ≤ 0 的「摘了再插」不会触碰 heap，也就不会因 OOM 失败；
 *   · 净 > 0 的操作（纯插入 / 一次切两段）先 `prepare(n)` 把节点备好，
 *     再动树；prepare 失败 → `RC_ERR_STATE`，树一位不动（先备后用）；
 *   · `reset()/clear()` 把活节点与待用节点**全部**还给 heap。
 *   · heap 回调不承诺线程安全；本层的锁序是 `fr > extent > slice > heap`，
 *     heap 位于最底层。
 *
 * 世界边界：
 *   · 本文件**不 include** rfs_platform.h / rfs_internal.h / mount / I/O；
 *     宿主单测直接链接 rfs_alloc_core.cpp，自备一个 heap_env_t；
 *   · 锁只在本层出现（USER_MODE = std::mutex/std::shared_mutex；
 *     init/panic = 空实现）。**kernel.elf 接线时必须换成 kmutex/krwlock**，
 *     见文件末尾 TODO。
 *   · 错误码统一 RC_*（ravenfs/rc.hpp）；成功 = RC_OK，失败树/位图状态不变
 *     （「先备后用」；释放类不可逆的路径除外，逐条注明）。
 */

#include <stdint.h>
#include <stddef.h>
#include <new>          /* placement new：主树节点就地构造 */

#include "ravenfs/rc.hpp"
#include "abi/env_properties.h"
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
 * 主树基座：容器拥有节点，节点内存来自注入的 heap_env_t
 *
 * 严格 stl_like 语义：**每次 insert 真向 heap 要一块 Node，每次 erase 立刻
 * 把 Node 还给 heap**。树本身不缓存、不预留任何已释放节点。
 *
 * 唯一的内存预占是 `prepare(n)`：在「一次操作要插 n 条」之前，先把这 n 个
 * 待用节点从 heap 要到手里（挂在 spare 链上）。随后 insert 优先消费它们，
 * 因而不会半路 OOM；操作结束调用 `trim()` 把没用掉的待用节点还给 heap。
 * 这不是池：待用链的生命周期只覆盖**一次操作**，trim 后树里一位不剩。
 *
 * prepare 失败 → 返回 false，调用方放弃本次操作（树一位不动，先备后用）。
 * ════════════════════════════════════════════════════════════════════════ */
inline constexpr uint8_t rfs_align_log2(uint64_t alignment)
{
    uint8_t n = 0;
    uint64_t p = 1;
    while (p < alignment) {
        p <<= 1;
        ++n;
    }
    return n;
}

template <typename T, int (*Compare)(const T&, const T&)>
class rfs_nodetree : public Ktemplats::RBTree<T, Compare> {
public:
    using Base = Ktemplats::RBTree<T, Compare>;
    using Node = typename Base::Node;

    rfs_nodetree() = default;
    rfs_nodetree(const rfs_nodetree&) = delete;
    rfs_nodetree& operator=(const rfs_nodetree&) = delete;
    ~rfs_nodetree() { reset(); }

    /// 绑定 heap 并清空（重复 init 等价于 reset + 绑定）。
    void init(const heap_env_t* heap)
    {
        reset();
        heap_ = heap;
    }

    /// 拆树：活节点全部还给 heap，再清空待用链（幂等）。
    void reset()
    {
        Base::clear();          /* 逐节点 deallocate_node → 立即 heap->free */
        release_spare();
        heap_ = nullptr;
    }

    /// 预备 n 个待用节点：保证接下来 n 次 insert 不再触碰 heap。
    /// 失败返回 false（已备到的节点留给 trim 清理），树不动。
    bool prepare(uint64_t n)
    {
        if (heap_ == nullptr) return false;
        while (spare_ < n) {
            Node* node = raw_alloc();
            if (node == nullptr) return false;
            node->right = spare_head_;      /* 未进树，借用 right 串待用链 */
            spare_head_ = node;
            ++spare_;
        }
        return true;
    }

    /// 把没用掉的待用节点还给 heap（活节点不动）。
    void trim() { release_spare(); }

    /// 树里当前的元素数（O(1)；对比 RBTree::size() 的 O(n)）。
    uint64_t live() const { return live_; }
    /// 当前待用节点数（只可能出现在一次操作的窗口内）。
    uint64_t spare() const { return spare_; }
    /// 历史最大同时存活元素数。
    uint64_t peak() const { return peak_; }

    /// 首个「key ≥ probe」的元素；无 → nullptr。
    T* lower_bound_probe(const T& key)
    {
        Node* cur = this->root;
        Node* best = nullptr;
        while (cur != nullptr) {
            if (Compare(cur->data, key) < 0) {
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return (best != nullptr) ? &best->data : nullptr;
    }
    const T* lower_bound_probe(const T& key) const
    {
        const Node* cur = this->root;
        const Node* best = nullptr;
        while (cur != nullptr) {
            if (Compare(cur->data, key) < 0) {
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return (best != nullptr) ? &best->data : nullptr;
    }

    /// 首个「key > probe」的元素；无 → nullptr。
    T* upper_bound_probe(const T& key)
    {
        Node* cur = this->root;
        Node* best = nullptr;
        while (cur != nullptr) {
            if (Compare(cur->data, key) <= 0) {
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return (best != nullptr) ? &best->data : nullptr;
    }

    /// 最大的「key < probe」的元素；无 → nullptr。
    T* prev_probe(const T& key)
    {
        Node* cur = this->root;
        Node* best = nullptr;
        while (cur != nullptr) {
            if (Compare(cur->data, key) < 0) {
                best = cur;
                cur = cur->right;
            } else {
                cur = cur->left;
            }
        }
        return (best != nullptr) ? &best->data : nullptr;
    }
    const T* prev_probe(const T& key) const
    {
        const Node* cur = this->root;
        const Node* best = nullptr;
        while (cur != nullptr) {
            if (Compare(cur->data, key) < 0) {
                best = cur;
                cur = cur->right;
            } else {
                cur = cur->left;
            }
        }
        return (best != nullptr) ? &best->data : nullptr;
    }

protected:
    Node* allocate_node(const T& val) override
    {
        Node* node = spare_head_;
        if (node != nullptr) {
            spare_head_ = node->right;                /* 消费一个待用节点 */
            if (spare_ != 0) --spare_;
        } else {
            node = raw_alloc();                       /* 真分配：直接向 heap 要 */
            if (node == nullptr) return nullptr;      /* insert 返回 false，树不动 */
        }
        new (node) Node(val);
        ++live_;
        if (live_ > peak_) peak_ = live_;
        return node;
    }

    void deallocate_node(Node* node) override
    {
        if (node == nullptr) return;
        if (live_ != 0) --live_;
        if (heap_ != nullptr && heap_->free != nullptr)
            heap_->free(heap_->ctx, node);            /* 真释放：立即还 heap */
    }

private:
    Node* raw_alloc()
    {
        if (heap_ == nullptr || heap_->alloc_alignlog2 == nullptr) return nullptr;
        return static_cast<Node*>(
            heap_->alloc_alignlog2(heap_->ctx, sizeof(Node),
                                   rfs_align_log2(alignof(Node))));
    }

    void release_spare()
    {
        if (heap_ == nullptr || heap_->free == nullptr) {
            spare_head_ = nullptr;
            spare_ = 0;
            return;
        }
        while (spare_head_ != nullptr) {
            Node* node = spare_head_;
            spare_head_ = node->right;
            heap_->free(heap_->ctx, node);
        }
        spare_ = 0;
    }

    const heap_env_t* heap_ = nullptr;
    Node*    spare_head_ = nullptr;
    uint64_t spare_ = 0;
    uint64_t live_ = 0;
    uint64_t peak_ = 0;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 空闲面 fr — 主树 owning/dynamic（by base）+ 副树侵入式（by size）
 *
 * 主树 by base（唯一真相源，节点来自 heap_env_t）；从树 by (len, base)
 * （best-fit 索引，钩子嵌在元素里）。单位 = inode（256B 槽），坐标 = inode 序号。
 * 纪律（逐条对位 god / 现有 fr_allocator）：
 *   · 插入 = 主树先、从树后；删除 = 从树先、主树后；
 *   · alloc = best-fit 取 len 最小（同 len 取 base 最小），头部下挖；
 *   · free_inode = 幂等、单槽、**邻接不合并**（god inode 面的实际语义）；
 *   · 装载拒绝 base==0 / 越界 / 重叠；纯邻接合法；len==0 跳过；
 *   · 元素 = 主树节点里的 `data`：从树指针只在元素存活期间有效。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_fr_range {
    uint64_t base;
    uint64_t len;
};

struct rfs_fr_elem {
    uint64_t base;
    uint64_t len;
    Ktemplats::RBIntrusiveNode by_size;      ///< 从树钩子（嵌在元素里）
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

using rfs_fr_pos_tree  = rfs_nodetree<rfs_fr_elem, rfs_fr_cmp_base>;
using rfs_fr_size_tree = Ktemplats::RBTreeIntrusive<rfs_fr_elem, rfs_fr_size_hooks,
                                                   rfs_fr_cmp_size>;

struct rfs_fr_cfg {
    const rfs_fr_range* ranges = nullptr;  ///< 初始空闲段（可空，count=0）
    uint64_t count = 0;                     ///< 初始空闲段条数
    uint64_t total_inodes = 0;              ///< 合法 inode 空间 [0, total)
};

class fr_space {
public:
    fr_space() = default;
    fr_space(const fr_space&) = delete;
    fr_space& operator=(const fr_space&) = delete;
    ~fr_space() { clear(); }

    /// 建树 + 装载（节点按需向 heap 要）。
    /// @return RC_OK / RC_ERR_STATE（heap 缺失 / 越界 / 重叠 / OOM；失败后全清）
    int init(const rfs_fr_cfg& cfg, const heap_env_t* heap);

    /// 拆树并把节点全部还给 heap（幂等）。
    void clear();

    /// best-fit 取 1 个 inode（头部下挖）。空 → RC_ERR_NO_INODE。
    int alloc(uint64_t* out_inum);

    /// 单槽释放：inum==0/越界 → RC_OK（忽略）；已空闲 → RC_OK（幂等）；
    /// OOM → RC_ERR_STATE（树不动）。
    int free_inode(uint64_t inum);

    /// grow 注入一段新空闲 inode（纯插入，不合并）。OOM → RC_ERR_STATE。
    int add_range(uint64_t base, uint64_t len);

    /// 预取一个节点（grow「先备后用」：extent 变更前先占住，变更后 add_range
    /// 必有节点，失败面归零）。已预取 → true。
    bool reserve();
    void unreserve();

    /// 增长合法空间上界（只由 grow 在 extent 落位后调用）。
    void set_total(uint64_t total_inodes) { total_inodes_ = total_inodes; }

    bool contains(uint64_t inum) const;

    uint64_t entry_count() const { return count_; }
    uint64_t free_count() const { return free_; }
    /// 当前在树里的元素数（= entry_count）。
    uint64_t node_live() const { return pos_.live(); }
    /// 当前待用节点数（正常操作窗口之外恒为 0）。
    uint64_t node_spare() const { return pos_.spare(); }
    /// 历史最大同时元素数。
    uint64_t node_peak() const { return pos_.peak(); }
    bool     inited() const { return inited_; }

    /// 按 base 升序导出（最多 cap 条）；返回实际条数。
    uint64_t dump(rfs_fr_range* out, uint64_t cap) const;

    /// 双树一致性自检（O(n)，调试/单测用）：从 ⊆ 主、计数字段对账。
    bool check() const;

private:
    /// 插一段（主树先、从树后）。false = 等键或 OOM，树不动。
    bool link(uint64_t base, uint64_t len);
    /// 摘一段（从树先、主树后）。未命中返回 false。
    bool unlink(uint64_t base, uint64_t len);

    rfs_fr_pos_tree  pos_;      ///< 主树（owning，节点来自 heap）
    rfs_fr_size_tree size_;     ///< 副树（侵入式，指向 pos_ 里的元素）
    uint64_t count_ = 0;
    uint64_t free_ = 0;
    uint64_t total_inodes_ = 0;
    bool     inited_ = false;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 翻译面 — extent 树（key = lblk，容器拥有节点，节点来自 heap）
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_inode_extent {
    uint64_t lblk;      ///< 逻辑 4K 块起点（偶、稠密无洞）
    uint64_t phys;      ///< 物理 FS_block 起点（偶、8K 片基）
    uint64_t length;    ///< 逻辑块数（偶且 > 0）
};
int rfs_ip_cmp(const rfs_inode_extent& a, const rfs_inode_extent& b);

class rfs_extent_tree : public rfs_nodetree<rfs_inode_extent, rfs_ip_cmp> {
public:
    using Base = rfs_nodetree<rfs_inode_extent, rfs_ip_cmp>;
    using Node = Base::Node;

    /// 绑定 heap（节点按需分配）。
    /// @return RC_OK / RC_ERR_STATE（heap 回调缺失）
    int init(const heap_env_t* heap);
    void reset() { Base::reset(); }               ///< clear + 节点全部还 heap
    uint64_t in_use() const { return live(); }
    uint64_t node_peak() const { return peak(); }

    /// 按 lblk 取覆盖该逻辑块的映射；未命中 nullptr（调用方在锁内用）。
    const rfs_inode_extent* find_cover(uint64_t lblk) const;
};

/* ════════════════════════════════════════════════════════════════════════
 * block 片 — mgr_slice_t 翻译（全局位号、位粒度、主 owning + 副侵入）
 *
 * 与 god 的差异只有容器与内存：主树节点来自注入的 heap；所有操作在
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
    Ktemplats::RBIntrusiveNode by_size;      ///< 从树钩子（嵌在元素里）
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

using rfs_blk_pos_tree  = rfs_nodetree<rfs_blk_elem, rfs_blk_cmp_base>;
using rfs_blk_size_tree = Ktemplats::RBTreeIntrusive<rfs_blk_elem, rfs_blk_size_hooks,
                                                    rfs_blk_cmp_size>;

struct rfs_blk_slice_cfg {
    const uint8_t* bits = nullptr;   ///< 本片位图源（1=占用）；调用返回后不再引用
    uint64_t origin = 0;             ///< 本片在全局位号系的起点
    uint64_t count = 0;              ///< 本片位数
};

class blk_slice {
public:
    blk_slice() = default;
    blk_slice(const blk_slice&) = delete;
    blk_slice& operator=(const blk_slice&) = delete;
    ~blk_slice() { shutdown(); }

    /// 从位图切片建双树。@return RC_OK / RC_ERR_STATE（参数非法 / OOM）
    int init(const rfs_blk_slice_cfg& cfg, const heap_env_t* heap);

    /// 拆树、节点全部还 heap（幂等）。init 的对位。
    void shutdown();

    /// 硬分配：片内 best-fit + 头部上挖 + 2^align_log2 对齐；不部分分配。
    /// OOM（需要劈出新余段且备不出节点）→ RC_ERR_STATE，树不动。
    int alloc_hard(uint8_t align_log2, uint64_t need, uint64_t* out_base);

    /// 释放 + 邻接融合；重叠 → RC_ERR_OVERLAP，越界 → RC_ERR_STATE。
    /// 纯插入且 OOM → RC_ERR_STATE，树不动。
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
    /// 当前空闲区间元素数。
    uint64_t elem_live() const { return pos_.live(); }
    /// 当前待用节点数（正常操作窗口之外恒为 0）。
    uint64_t node_spare() const { return pos_.spare(); }
    /// 历史最大同时元素数。
    uint64_t elem_peak() const { return pos_.peak(); }
    bool     workable() const { return workable_; }
    /// 双树一致性 + 空闲总量自检（O(n)，调试/单测用）。
    bool check() const;

    /// 片锁（路由层持有；本类方法要求调用方已持锁，自身不加锁）。
    mutable rfs_mutex lock;

private:
    bool link(uint64_t base, uint64_t len);
    bool unlink(uint64_t base, uint64_t len);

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
 * 片数组 / preferred 数组由本组从 heap 申请，shutdown 归还。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_blk_group_cfg {
    const uint8_t* bitmap = nullptr;  ///< 整卷位图（1=占用）；4K 对齐；只读
    uint64_t nbits = 0;               ///< 位数
    uint32_t cpu_slots = 1;           ///< per-CPU preferred 槽数（≥1）
    uint64_t min_slice_bits = 32768;  ///< 片下限（位）；生产 = 1 个位图块
    uint32_t (*cpu_id)() = nullptr;   ///< 取当前 CPU；nullptr → 恒 0（宿主单测）
};

class blk_group {
public:
    blk_group() = default;
    blk_group(const blk_group&) = delete;
    blk_group& operator=(const blk_group&) = delete;
    ~blk_group() { shutdown(); }

    /// 片数组 / preferred / 各片双树（节点按需向 heap 要）。
    int init(const rfs_blk_group_cfg& cfg, const heap_env_t* heap);
    /// 拆全部片 + 归还片数组（幂等）。
    void shutdown();

    /// 硬分配（单片完成、不跨片）。
    /// @return RC_OK / RC_ERR_NO_BLOCK（全片无空间）/ RC_ERR_STATE（参数非法或
    ///         某片 OOM；*out 均不动）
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
    /// 各片当前空闲元素数 / 历史峰值（heap 用量标定用）。
    uint64_t elem_used() const;
    uint64_t elem_peak() const;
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
    const heap_env_t* heap_ = nullptr;
};

/* ════════════════════════════════════════════════════════════════════════
 * inode 数据面 — fr 空闲面 + extent 翻译面 + grow
 *
 * 锁序（硬）：fr > extent、fr > block 片锁 > heap（与 god 一致）。
 *   locate = extent 读；alloc = fr 写（用尽 → fr 写内 extent 写 + 片锁）；
 *   free/test = fr 写/读。
 * append-only：运行期只 grow 追加 / 扩尾，不改已有 extent 的映射。
 * fr_ 与 ext_ 的节点全部来自注入的 heap（动态分配，无容量上限）。
 * ════════════════════════════════════════════════════════════════════════ */
struct rfs_inode_space_cfg {
    uint64_t pieces = 0;
    const rfs_inode_extent* extents = nullptr;
    uint64_t extent_count = 0;
    const rfs_fr_range* fr = nullptr;
    uint64_t fr_count = 0;
    uint32_t grow_batch_pieces = 1;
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
    int init(const rfs_inode_space_cfg& cfg, const heap_env_t* heap,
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
    uint64_t fr_node_live() const;
    uint64_t fr_node_spare() const;
    uint64_t fr_node_peak() const;
    uint64_t ext_node_peak() const;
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
 *   · heap_env_t 由挂载入口（rfs_env.h 的 heap 表）注入；kernel 世界应给
 *     可失败、线程安全的堆（kpoolmemmgr 包装），满足本层「alloc 返回 nullptr
 *     = 可回滚」的契约。
 *   · 挂载期把位图 / extent / fr 快照喂给 blk_group / inode_space。
 * ═══════════════════════════════════════════════════════════════════════ */
