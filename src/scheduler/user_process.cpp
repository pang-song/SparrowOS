/* ════════════════════════════════════════════════════════════════════════
 * scheduler/user_process.cpp — 用户进程收尸（WP5）
 *
 * 定位：exit 只做「逻辑终止」（set_zombie + 退出码 + 切走）；本文件是 reap，
 *       由 kshell / 未来的父进程 wait4 在任务【已离核】后调用。
 *
 * 2026-12-08 拆分：物理归还顺序（VMA → AS → vm → 镜像 → uctx → 内核栈 →
 * task → PCB）与 process_create 的失败回滚完全同构，已合并到
 * Scheduler/process_teardown.cpp::process_release_resources；本文件只保留
 * 收尸特有的「认领 + 离核等待 + 状态码映射」。
 *
 * 纪律（Docs/SparrowOS_user_call/user_process_exit_reap_draft.md）：
 *   · 先认领（zombie → dead，task_lock 下）再释放，防 double-reap；
 *   · 必须等 sched_owner_cpu(t) < 0（有界自旋）：任务仍可能占着内核栈；仍不满足
 *     就返回 TASK_STILL_ON_CPU，本轮不释放；
 *   · 部分失败不静默：记录首个失败原因，继续归还剩余资源，最后返回失败 KURD。
 *
 * 锁序：process_vm_table.lock > mem_access_proxy_t.lock（Docs/LockDiscipline.md）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/kthread_abi.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "Scheduler/process_teardown.h"
#include "Scheduler/sched_handoff.h"

#include "abi/os_error_definitions.h"
#include "log/printk.h"

/* ────────────────────────────────────────────────────────────────────────
 * release_user_process — 用户进程收尸
 *
 * 返回：成功 = KTHREADS/EVENT_CODE_RELEASE_USER_PROCESS 的 SUCCESS；
 *       失败 = 同一 event 下 release_user_process_results::FAIL_REASONS 的
 *              KURD，或 task_pool::get_by_tid 的原始失败 KURD。
 * ──────────────────────────────────────────────────────────────────────── */
ckurd release_user_process(uint64_t tid)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::release_user_process_results::FAIL_REASONS;

    auto mksuccess = []() -> KURD_t {
        return KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
                      Scheduler::KTHREADS,
                      ev::EVENT_CODE_RELEASE_USER_PROCESS,
                      level_code::INFO, err_domain::CORE_MODULE);
    };
    auto mkfail = [](uint16_t reason) -> KURD_t {
        return KURD_t(result_code::FAIL, reason, module_code::SCHEDULER,
                      Scheduler::KTHREADS,
                      ev::EVENT_CODE_RELEASE_USER_PROCESS,
                      level_code::ERROR, err_domain::CORE_MODULE);
    };

    KURD_t find_kurd{};
    task* t = task_pool::get_by_tid(tid, find_kurd);
    if (t == nullptr) return kurd_get_raw(find_kurd);

    /* uctx / proc / as / vm 在 launch 之后不可变（只有本函数会拆它们）。
     * 在「认领 dead」之前校验：若这不是用户进程，不能让 task 停在 dead——
     * dead 没有回 zombie 的路径，等于把它永久钉死、也无法交给别的收尸者。 */
    if (t->uctx == nullptr) return kurd_get_raw(mkfail(fr::NULL_UCTX));
    process* p = t->uctx->proc;
    if (p == nullptr) return kurd_get_raw(mkfail(fr::NULL_PROCESS));
    if (p->as == nullptr) return kurd_get_raw(mkfail(fr::NULL_ADDRESS_SPACE));
    if (p->vm == nullptr) return kurd_get_raw(mkfail(fr::NULL_VM_TABLE));

    /* ── 收尸握手（0.1 多线程）：先等整组线程离核，再统一认领 zombie→dead ──
     * 两遍式：
     *   ① 等待：任一 task 仍登记在某核 running/leaving ⇒ 本轮不释放（栈 UAF）；
     *   ② 认领：全部离核后逐个 zombie→dead，只有第一个收尸者能成功。
     * 先等后认领，避免「认领了一部分、另一个还在核上」的半拆状态。 */
    task* list_head = (p->threads != nullptr) ? p->threads : t;

    for (task* q = list_head; q != nullptr; q = q->next_thread) {
        if (sched_owner_cpu(q) >= 0) {
            for (uint32_t relax = 0; relax < 2000000u; ++relax) {
                if (sched_owner_cpu(q) < 0) break;
                asm volatile("pause" ::: "memory");
            }
        }
        if (sched_owner_cpu(q) >= 0)
            return kurd_get_raw(mkfail(fr::TASK_STILL_ON_CPU));
    }

    for (task* q = list_head; q != nullptr; q = q->next_thread) {
        spinlock_interrupt_about_guard g(q->task_lock);
        if (q->get_state() != task_state_t::zombie)
            return kurd_get_raw(mkfail(fr::TASK_NOT_ZOMBIE));
        if (!q->set_dead())
            return kurd_get_raw(mkfail(fr::BAD_STATE));
    }

    process_release_report rep;
    process_release_resources(p, &rep);

    if (rep.failed) {
        KURD_t k = mkfail(rep.reason);
        /* free_to_use 留作诊断：低位是内层失败 KURD 的 result+reason。 */
        k.free_to_use = static_cast<uint16_t>(rep.inner_raw);
        return kurd_get_raw(k);
    }
    return kurd_get_raw(mksuccess());
}
