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
