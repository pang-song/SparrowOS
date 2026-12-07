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

    /* 插入 interval（树存指针）：拒绝 [vbase, vend) 与既有区间重叠 / 等键。 */
    bool insert_interval(ummu_interval_t& iv);

    bool erase_interval(ummu_interval_t& iv);

    size_t interval_count() const { return count_; }

    AddressSpace* address_space = nullptr;   /* 反查刷 TLB 用 */
    spinrwlock_cpp_t lock;        /* mmap_lock 语义（util/lock.h，全局命名空间） */

private:
    Ktemplats::RBTree<ummu_interval_t*, ummu_interval_ptr_cmp> intervals;
    size_t count_ = 0;            /* RBTree::size() 是 O(n)，这里维护 O(1) 计数 */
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
