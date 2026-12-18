/* ════════════════════════════════════════════════════════════════════════
 * scheduler/process_registry.cpp — 全局用户进程登记树（D5，2026-12-18）
 *
 * 见 src/include/Scheduler/process_registry.h 与
 * Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md §4。
 * 锁：process_registry_lock 是短持有 irq-save 叶锁，保护树根/旋转/queued 位；
 * 锁内不分配、不睡眠、不嵌套其它锁。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/process_registry.h"

spinlock_cpp_t process_registry_lock{};

namespace {

using process_registry_tree =
    Ktemplats::RBTreeIntrusive<process, proc_reg_hooks, proc_reg_cmp>;

process_registry_tree g_process_registry;

}  // namespace

int proc_reg_cmp(const process& a, const process& b)
{
    if (a.pid < b.pid) return -1;
    if (a.pid > b.pid) return 1;
    return 0;
}

bool process_registry_insert(process* p)
{
    if (p == nullptr) return false;
    spinlock_interrupt_about_guard g(process_registry_lock);
    return g_process_registry.insert(*p);
}

bool process_registry_erase(process* p)
{
    if (p == nullptr) return false;
    spinlock_interrupt_about_guard g(process_registry_lock);
    return g_process_registry.erase_node(p->reg_node);
}

uint32_t process_registry_count()
{
    spinlock_interrupt_about_guard g(process_registry_lock);
    return static_cast<uint32_t>(g_process_registry.size());
}

namespace {

void copy_path(char* dst, const char* src)
{
    uint32_t i = 0;
    if (src != nullptr) {
        for (; i + 1 < PROC_REG_PATH_MAX && src[i] != '\0'; ++i) dst[i] = src[i];
    }
    dst[i] = '\0';
}

proc_reg_snapshot_t snapshot_one(const process& p)
{
    proc_reg_snapshot_t r{};
    r.pid = p.pid;
    r.launch_us = p.launch_us;
    r.proc_flags = p.proc_flags;
    r.zombie = __atomic_load_n(&p.zombie, __ATOMIC_RELAXED) ? 1u : 0u;
    r.exit_status = __atomic_load_n(&p.exit_status, __ATOMIC_RELAXED);
    r.termination_kind = p.termination.kind;
    copy_path(r.path, p.path);
    return r;
}

}  // namespace

uint32_t process_registry_snapshot(proc_reg_snapshot_t* out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return 0;
    spinlock_interrupt_about_guard g(process_registry_lock);
    uint32_t n = 0;
    for (process* p = g_process_registry.first(); p != nullptr;
         p = g_process_registry.next(*p)) {
        if (n >= cap) break;
        out[n++] = snapshot_one(*p);
    }
    return n;
}

process* process_registry_find(uint64_t pid)
{
    spinlock_interrupt_about_guard g(process_registry_lock);
    process probe{};
    probe.pid = pid;
    return g_process_registry.find(probe);
}
