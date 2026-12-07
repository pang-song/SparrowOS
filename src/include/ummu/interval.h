#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/interval.h — 一段连续虚拟区间（VMA）
 *
 * 存储：**堆分配**（kpoolmemmgr）。理由：per-process、无共享、无全局遍历需求；
 * 生命周期跟 VMA/mmap 走。放置 new 后插入 process_vm_table；释放前必须先从
 * intervals 树 erase、并清空 bindings（否则侵入链悬空）。
 *
 * process_vm_table 用的是拥有式 RBTree<ummu_interval_t*>：
 *   · 树逐次分配节点（逐节点分配）；
 *   · 树节点只存 interval 指针，interval 对象本身独立堆分配；
 *   · 所以本结构**不内嵌**树节点（无 by_vbase / hooks）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include <lib/Ktemplats.h>

#include "memory/memory_base.h"    /* pgaccess */
#include "ummu/proxy.h"

class process_vm_table;   /* process_vm_table.h */

struct ummu_interval_t {
    uint64_t vbase = 0;
    uint64_t vend = 0;                /* [vbase, vend) */
    /* 该 VMA 的页权限模板（PTE 权限来源）。UMMU 只存元数据，真正写 PTE 由
     * AddressSpace 按此 pgaccess 生成；v0.0.0 一个 interval 权限统一。 */
    pgaccess prot{};
    proxy_binding_list_t bindings;    /* 按 vbase 升序（insert_sorted） */
    process_vm_table* owner_slot = nullptr;   /* 回指进程 VMA 表 */

    ummu_interval_t() = default;
    ummu_interval_t(const ummu_interval_t&) = delete;
    ummu_interval_t& operator=(const ummu_interval_t&) = delete;
};
