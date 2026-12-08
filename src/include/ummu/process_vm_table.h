#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/process_vm_table.h — 每进程 VMA 表
 *
 * 容器：拥有式 Ktemplats::RBTree<ummu_interval_t*>（逐节点分配）。
 *   · 树节点由 RBTree 在 insert 时 new、erase/clear 时 delete；
 *   · 树只存 interval 指针；interval 对象本身由调用方堆分配（见 interval.h）。
 *   · 因此 ummu_interval_t 不内嵌树节点，插入/删除不以对象地址为前提。
 *
 * 下面这些方法**不自带锁**：调用方负责持 lock（读路径 = read guard，
 * 写路径 = write guard）。这样同一临界区里可以做多步操作而不反复加解锁。
 *
 * 注：RBTree::insert 会在锁内 new 节点；取 lock 必须用 irq-save guard，
 *     满足 Docs/LockDiscipline.md §3.4.1「IF=0 自旋锁内分配」的受控例外。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include <lib/Ktemplats.h>
#include <util/lock.h>

#include "ummu/interval.h"

class AddressSpace;   /* 页表机制层；本层只持指针 */

/* 用户低半区 VA 分配窗（v0.0.0 固定策略）：
 *   · 底部避开 0..64K 的哨兵/保留区；
 *   · 顶部取 4 级页表用户半区上界（不含），end 允许等于该值。
 * 分配从上次分配末尾继续向上吞；失败后回退到窗口内空洞重扫。 */
inline constexpr uint64_t USER_VA_ARENA_BOTTOM = 0x0000000000010000ull;  /* 64 KiB */
inline constexpr uint64_t USER_VA_ARENA_TOP    = 0x0000800000000000ull;  /* 低半区顶（不含） */

/* RBTree 的 Compare 签名是 int(const T&, const T&)，T = ummu_interval_t*。 */
inline int ummu_interval_ptr_cmp(ummu_interval_t* const& a, ummu_interval_t* const& b)
{
    if (a->vbase < b->vbase) return -1;
    if (a->vbase > b->vbase) return 1;
    return 0;
}

class process_vm_table {
public:
    process_vm_table() = default;
    ~process_vm_table() { intervals.clear(); }   /* RBTree 无析构：显式清节点 */
    process_vm_table(const process_vm_table&) = delete;
    process_vm_table& operator=(const process_vm_table&) = delete;

    /* 区间查找：首个 vbase > vaddr 的前驱 + 范围判定（区间树不是精确键树）。 */
    ummu_interval_t* find_by_vaddr(uint64_t vaddr);

    /* 首个 vbase >= vaddr 的 interval；不要求 vaddr 落入区间。
     * 供「跨空洞向上扫描」（部分 munmap / brk 收缩）使用：find_by_vaddr 在
     * 空洞里返回 nullptr，无法继续向右走，必须靠本函数跳到下一个区间。 */
    ummu_interval_t* find_first_at_or_after(uint64_t vaddr);

    /* 插入 interval（树存指针）：拒绝 [vbase, vend) 与既有区间重叠 / 等键。 */
    bool insert_interval(ummu_interval_t& iv);

    bool erase_interval(ummu_interval_t& iv);

    /* 摘除并返回当前最小 vbase 的 interval（只摘树，不销毁对象）。
     * 供 reap 逐段拆除：pop -> 清 bindings/proxy -> destroy interval。 */
    ummu_interval_t* pop_first_interval();

    /* 在用户低半区空洞里吞一段 [vbase, vbase+size)（只返回基址，不插入）。
     * 不自带锁：调用方必须持本表写锁，并在同一临界区里完成 insert_interval，
     * 否则 alloc 与 insert 之间会被别的分配插队。
     * 返回 0 = 窗口内没有足够连续空间。 */
    uint64_t alloc_available_space(uint64_t size, uint64_t align = 0x1000);

    size_t interval_count() const { return count_; }

    AddressSpace* address_space = nullptr;   /* 反查刷 TLB 用 */
    spinrwlock_cpp_t lock;        /* mmap_lock 语义（util/lock.h，全局命名空间） */

private:
    Ktemplats::RBTree<ummu_interval_t*, ummu_interval_ptr_cmp> intervals;
    size_t count_ = 0;            /* RBTree::size() 是 O(n)，这里维护 O(1) 计数 */
    uint64_t last_alloc_end_ = 0; /* 上次 alloc 的末尾；连续向上吞的快路径 */
};

inline ummu_interval_t* process_vm_table::find_by_vaddr(uint64_t vaddr)
{
    if (intervals.empty()) return nullptr;

    /* 首个 vbase > vaddr 的节点；cmp(cur) = cur->vbase > vaddr ? 1 : -1（永不为 0）。 */
    auto gt = intervals.upper_bound_by([vaddr](ummu_interval_t* const& cur) -> int {
        return cur->vbase > vaddr ? 1 : -1;
    });

    ummu_interval_t* cand = nullptr;
    if (gt == intervals.end()) {
        auto it = intervals.end();
        --it;
        cand = *it;                 /* 全部 <= vaddr：最大节点 */
    } else if (gt != intervals.begin()) {
        auto it = gt;
        --it;
        cand = *it;                 /* gt 的前驱 */
    } else {
        return nullptr;             /* 全部 > vaddr */
    }

    if (cand && vaddr >= cand->vbase && vaddr < cand->vend)
        return cand;
    return nullptr;
}

inline ummu_interval_t* process_vm_table::find_first_at_or_after(uint64_t vaddr)
{
    if (intervals.empty()) return nullptr;

    /* cmp(cur) = cur->vbase >= vaddr ? 1 : -1：upper_bound_by 给首个「判定为 1」
     * 的节点，即首个 vbase >= vaddr。没有则返回 end()。 */
    auto ge = intervals.upper_bound_by([vaddr](ummu_interval_t* const& cur) -> int {
        return cur->vbase >= vaddr ? 1 : -1;
    });
    return (ge == intervals.end()) ? nullptr : *ge;
}

inline bool process_vm_table::insert_interval(ummu_interval_t& iv)
{
    if (iv.vbase >= iv.vend) return false;
    if (intervals.empty()) {
        if (!intervals.insert(&iv)) return false;
        ++count_;
        return true;
    }

    /* 首个 vbase >= iv.vbase 的节点；cmp(cur) = cur->vbase >= iv.vbase ? 1 : -1。 */
    auto ge = intervals.upper_bound_by([&iv](ummu_interval_t* const& cur) -> int {
        return cur->vbase >= iv.vbase ? 1 : -1;
    });

    if (ge != intervals.end()) {
        ummu_interval_t* succ = *ge;
        if (succ->vbase < iv.vend) return false;      /* 后邻重叠 / 等键 */
        if (ge != intervals.begin()) {
            auto it = ge;
            --it;
            ummu_interval_t* pred = *it;
            if (pred->vend > iv.vbase) return false;  /* 前邻重叠 */
        }
    } else {
        auto it = intervals.end();
        --it;
        ummu_interval_t* pred = *it;
        if (pred->vend > iv.vbase) return false;      /* 前邻重叠 */
    }

    if (!intervals.insert(&iv)) return false;
    ++count_;
    return true;
}

inline bool process_vm_table::erase_interval(ummu_interval_t& iv)
{
    if (!intervals.erase(&iv)) return false;
    --count_;
    return true;
}

inline ummu_interval_t* process_vm_table::pop_first_interval()
{
    if (intervals.empty()) return nullptr;
    auto it = intervals.begin();
    ummu_interval_t* iv = *it;
    if (!intervals.erase(iv)) return nullptr;
    --count_;
    return iv;
}

inline uint64_t process_vm_table::alloc_available_space(uint64_t size, uint64_t align)
{
    if (size == 0) return 0;
    if (align == 0) align = 0x1000;
    if ((align & (align - 1)) != 0) return 0;                  /* 只接受 2 的幂 */
    if (size > USER_VA_ARENA_TOP - USER_VA_ARENA_BOTTOM) return 0;

    auto round_up = [align](uint64_t v) -> uint64_t {
        return (v + align - 1) & ~(align - 1);
    };

    /* 从 start 起向上扫：跳过既有 interval，返回第一个装得下的洞。
     * intervals 按 vbase 升序。 */
    auto scan_from = [&](uint64_t start) -> uint64_t {
        uint64_t cand = round_up(start);
        if (cand < USER_VA_ARENA_BOTTOM) cand = round_up(USER_VA_ARENA_BOTTOM);
        if (cand > USER_VA_ARENA_TOP || size > USER_VA_ARENA_TOP - cand) return 0;

        for (auto it = intervals.begin(); it != intervals.end(); ++it) {
            ummu_interval_t* iv = *it;
            if (iv->vend <= cand) continue;
            if (iv->vbase >= cand + size) return cand;          /* 洞够大 */
            cand = round_up(iv->vend);                          /* 与区间重叠：推到尾部 */
            if (cand > USER_VA_ARENA_TOP || size > USER_VA_ARENA_TOP - cand)
                return 0;
        }
        return cand;
    };

    uint64_t got = 0;
    if (last_alloc_end_ != 0) {
        /* 快路径：从上次分配末尾继续向上吞。 */
        got = scan_from(last_alloc_end_);
    }
    if (got == 0 && !intervals.empty()) {
        /* 次选：从最高 interval 之后继续吞（与 kspace_vm_table 同序）。 */
        auto it = intervals.end();
        --it;
        got = scan_from((*it)->vend);
    }
    if (got == 0) {
        /* 兜底：从窗口底部重扫空洞（munmap 之后复用低地址）。 */
        got = scan_from(USER_VA_ARENA_BOTTOM);
    }
    if (got != 0) last_alloc_end_ = got + size;
    return got;
}
