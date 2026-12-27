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
#include "ummu/fault.h"            /* ummu_fault_fn / ummu_fault_ctx_t */
#include "ummu/host.h"

class process_vm_table;   /* process_vm_table.h */

struct ummu_interval_t {
    uint64_t vbase = 0;
    uint64_t vend = 0;                /* [vbase, vend) */
    /* 该 VMA 的页权限模板（PTE 权限来源）。UMMU 只存元数据，真正写 PTE 由
     * AddressSpace 按此 pgaccess 生成；v0.0.0 一个 interval 权限统一。 */
    pgaccess prot{};
    ummu_binding_list_t bindings;    /* 按 vbase 升序（insert_sorted） */
    process_vm_table* owner_slot = nullptr;   /* 回指进程 VMA 表 */

    /* VMA 生命周期闸门：由 owner_slot->lock 保护状态变更与租约获取。
     * active_users 覆盖 vm 锁外的缺页/安装阶段；dying 标记后不再接受新租约，
     * 摘树方在锁外等待租约清零后才可撤 PTE、解绑和 delete。本字段是原子计数，
     * 不另设锁。 */
    uint32_t active_users = 0;
    bool dying = false;

    /* MAP_SHARED 文件的打开模式凭证。只读 fd 建立的映射不能由 mprotect
     * 升级为可写；匿名 / MAP_PRIVATE 保持 false。由 vm.lock 保护。 */
    bool shared_file = false;
    bool shared_file_writeable = false;

    /* 唯一缺页回调（ummu/fault.h）。nullptr = 本 VMA 不可缺页：命中即拒绝。
     * 回调是 VMA 策略覆盖点：默认实现按所绑定 proxy 的 flags 分派
     * anon / blob / inode，特殊 VMA（如栈增长）可换成自己的实现。 */
    ummu_fault_fn fault = nullptr;

    /* 找 vaddr 命中的绑定；找不到返回 nullptr。
     * 绑定链按 vbase 升序，线性扫最后一个 vbase <= vaddr 的节点，
     * 再校验 vaddr 落在 interval [vbase, vend) 与该次绑定的
     * [vbase, vbase+bytes) 窗口内、host 非空。
     * 不再读 host->window_size（D10）：越界由 ummu_bind 的 host->ops->range_ok
     * 与 host 的 chunk 路径按各自权威口径拒绝（inode 看 i_size）。
     * 只读、无锁：调用方须保证本 interval 的 bindings 不在并发增删。 */
    binding_t* find_binding(uint64_t vaddr);

    ummu_interval_t() = default;
    ummu_interval_t(const ummu_interval_t&) = delete;
    ummu_interval_t& operator=(const ummu_interval_t&) = delete;
};

/* 以下生命周期操作的调用约束：try_hold / mark_dying 由调用方持
 * owner_slot->lock；put 在对应租约完成后调用；wait 不持 vm.lock。 */
bool ummu_interval_try_hold(ummu_interval_t* iv);
void ummu_interval_put(ummu_interval_t* iv);
void ummu_interval_mark_dying(ummu_interval_t* iv);
void ummu_interval_wait_quiescent(ummu_interval_t* iv);

inline binding_t* ummu_interval_t::find_binding(uint64_t vaddr)
{
    if (vaddr < vbase || vaddr >= vend) return nullptr;

    binding_t* best = nullptr;
    for (auto it = bindings.begin(); it != bindings.end(); ++it) {
        if (it->vbase > vaddr) break;
        best = &*it;
    }
    if (best == nullptr || best->host == nullptr) return nullptr;

    const uint64_t off = vaddr - best->vbase;
    if (off >= best->bytes) return nullptr;
    return best;
}
