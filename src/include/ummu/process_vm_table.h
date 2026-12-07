#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/process_vm_table.h — 每进程 VMA 表
 *
 * 下面这些方法**不自带锁**：调用方负责持 lock（读路径 = read guard，
 * 写路径 = write guard）。这样同一临界区里可以做多步操作而不反复加解锁。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include <lib/Ktemplats.h>
#include <util/lock.h>

#include "ummu/interval.h"

class AddressSpace;   /* 页表机制层；本层只持指针 */

class process_vm_table {
public:
    process_vm_table() = default;
    process_vm_table(const process_vm_table&) = delete;
    process_vm_table& operator=(const process_vm_table&) = delete;

    /* 区间查找：lower_bound + 前驱 + 范围判定（区间树不是精确键树）。 */
    ummu_interval_t* find_by_vaddr(uint64_t vaddr);

    /* 插入 interval：拒绝 [vbase, vend) 与既有区间重叠 / 等键。 */
    bool insert_interval(ummu_interval_t& iv);

    bool erase_interval(ummu_interval_t& iv) { return intervals.erase(iv); }

    size_t interval_count() const { return intervals.size(); }

    AddressSpace* address_space = nullptr;   /* 反查刷 TLB 用 */
    spinrwlock_cpp_t lock;        /* mmap_lock 语义（util/lock.h，全局命名空间） */

private:
    Ktemplats::RBTreeIntrusive<ummu_interval_t, ummu_interval_hooks,
                               ummu_interval_cmp> intervals;
};

inline ummu_interval_t* process_vm_table::find_by_vaddr(uint64_t vaddr)
{
    ummu_interval_t probe{};   /* 值初始化：by_vbase.linked = false */
    probe.vbase = vaddr;
    probe.vend  = vaddr;

    ummu_interval_t* lo = intervals.lower_bound(probe);
    ummu_interval_t* cand = nullptr;
    if (lo && lo->vbase == vaddr)
        cand = lo;
    else if (lo)
        cand = intervals.prev(*lo);
    else
        cand = intervals.last();

    if (cand && vaddr >= cand->vbase && vaddr < cand->vend)
        return cand;
    return nullptr;
}

inline bool process_vm_table::insert_interval(ummu_interval_t& iv)
{
    if (iv.vbase >= iv.vend) return false;

    ummu_interval_t probe{};
    probe.vbase = iv.vbase;
    probe.vend  = iv.vend;

    ummu_interval_t* lo = intervals.lower_bound(probe);
    if (lo && lo->vbase < iv.vend) return false;          /* 后邻重叠 / 等键 */
    if (lo) {
        ummu_interval_t* pv = intervals.prev(*lo);
        if (pv && pv->vend > iv.vbase) return false;      /* 前邻重叠 */
    } else {
        ummu_interval_t* last = intervals.last();
        if (last && last->vend > iv.vbase) return false;  /* 前邻重叠 */
    }
    return intervals.insert(iv);
}
