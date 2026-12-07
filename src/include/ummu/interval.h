#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/interval.h — 一段连续虚拟区间（VMA）
 *
 * 存储：**堆分配**（kpoolmemmgr）。理由：per-process、无共享、无全局遍历需求；
 * 生命周期跟 VMA/mmap 走。放置 new 后插入 process_vm_table；释放前必须先从
 * intervals 树 erase、并清空 bindings（否则侵入链悬空）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include <lib/Ktemplats.h>

#include "ummu/proxy.h"

class process_vm_table;   /* process_vm_table.h */

struct ummu_interval_t {
    uint64_t vbase = 0;
    uint64_t vend = 0;                /* [vbase, vend) */
    proxy_binding_list_t bindings;    /* 按 vbase 升序（insert_sorted） */
    process_vm_table* owner_slot = nullptr;   /* 回指进程 VMA 表 */
    Ktemplats::RBIntrusiveNode by_vbase{};    /* 值初始化：linked=false */

    ummu_interval_t() = default;
    ummu_interval_t(const ummu_interval_t&) = delete;
    ummu_interval_t& operator=(const ummu_interval_t&) = delete;
};

inline int ummu_interval_cmp(const ummu_interval_t& a, const ummu_interval_t& b)
{
    if (a.vbase < b.vbase) return -1;
    if (a.vbase > b.vbase) return 1;
    return 0;
}

struct ummu_interval_hooks {
    static Ktemplats::RBIntrusiveNode& node(ummu_interval_t& iv) { return iv.by_vbase; }
    static ummu_interval_t& owner(Ktemplats::RBIntrusiveNode& n) {
        return *reinterpret_cast<ummu_interval_t*>(
            reinterpret_cast<char*>(&n) - offsetof(ummu_interval_t, by_vbase));
    }
};
