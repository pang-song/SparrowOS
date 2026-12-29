/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/kill_waiter.cpp — 单等待者登记 / 死亡唤醒（terminate 草案 §7.4）
 *
 * 设计要点：
 *   · kill_waiter 存在 victim 上，由 victim->task_lock 保护；
 *   · on_death 先持 victim 锁取走指针并清空，**出锁后**再取 waiter 锁唤醒
 *     （两个 task_lock 不嵌套，LockDiscipline §3.3 ABBA 禁令）；
 *   · waiter 尚未 blocked（刚登记完）时置 wake_pending，由它即将进入的
 *     sched_commit_publish 补投 set_ready + 入队（与 bq_flush_pending
 *     [FIX-F4] 同一套「仍在核栈上」处理）；
 *   · 等待者自己死亡时撤销 waiting_on，防止 victim 之后唤醒已释放的 task。
 * ════════════════════════════════════════════════════════════════════════ */
#include "abi/base_types.h"
#include "Scheduler/kill_waiter.h"

#include "Scheduler/task.h"
#include "Scheduler/per_processor_scheduler.h"   // task_pick_cpu / insert_ready_task
#include "Scheduler/sched_handoff.h"             // sched_owner_cpu
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"  // send_resched_ipi
#include "arch/x86_64/cpuid_intel.h"             // fast_get_processor_id
#include "boot/panic_v2.h"
#include "panic.h"

namespace {

/* 唤醒一个「等到目标死」的 waiter。只在锁外调用。 */
void wake_kill_waiter(task* w)
{
    bool enqueue = false;
    {
        spinlock_interrupt_about_guard g(w->task_lock);
        /* 等待已完成：撤销 waiting_on，避免目标之后被 release 时仍被反指。 */
        w->waiting_on = nullptr;
        const task_state_t st = w->get_state();
        if (st == task_state_t::blocked) {
            if (sched_owner_cpu(w) >= 0) {
                /* 还没真正切离拥有核的栈：交给它的 sched() 交接点补投。 */
                w->wake_pending = true;
                w->wake_pending_rax = 0;   // wait 返回 0（已等到）
                return;
            }
            w->wake_pending = false;
            if (!w->set_ready())
                panic_v2(nullptr, "kill_waiter: set_ready rejected tid=%llu",
                         (unsigned long long)w->get_tid());
            w->task_event_shift(task::event_type_t::offline);
            enqueue = true;
        } else if (st == task_state_t::running) {
            /* 刚登记完、还没走到 set_blocked/sched：登记延迟唤醒，
             * 由它即将进入的 sched_commit_publish 消费。 */
            w->wake_pending = true;
            w->wake_pending_rax = 0;
        }
        /* ready：稍后自然被调度；init/zombie/dead：无需动作。 */
    }
    if (!enqueue) return;

    const u32 self = fast_get_processor_id();
    const u32 target_cpu = task_pick_cpu(w, w->belonged_processor_id, self);
    per_processor_scheduler* target = get_other_scheduler(target_cpu);
    {
        spinlock_interrupt_about_guard gs(target->sched_lock);
        int ins_rc = target->insert_ready_task(w, false);
        if (ins_rc < 0)
            panic_v2(nullptr, "kill_waiter: insert_ready failed tid=%llu rc=%d",
                     (unsigned long long)w->get_tid(), ins_rc);
    }
    if (target_cpu != self) send_resched_ipi(target_cpu);
}

} // namespace

kill_wait_reg kill_waiter_register(task* target, task* waiter)
{
    if (target == nullptr || waiter == nullptr || target == waiter) {
        panic_v2(nullptr, "kill_waiter_register: null/self (t=%llx w=%llx)",
                 (unsigned long long)(u64)target,
                 (unsigned long long)(u64)waiter);
    }

    spinlock_interrupt_about_guard g(target->task_lock);
    const task_state_t st = target->get_state();
    if (st == task_state_t::zombie || st == task_state_t::dead)
        return kill_wait_reg::already_dead;
    if (target->kill_waiter != nullptr)
        return kill_wait_reg::busy;
    target->kill_waiter = waiter;
    return kill_wait_reg::registered;
}

void kill_waiter_on_death(task* self)
{
    if (self == nullptr) return;

    /* ① 我是 victim：有人在等我死 → 取走并唤醒（锁外）。 */
    task* w = nullptr;
    {
        spinlock_interrupt_about_guard g(self->task_lock);
        w = self->kill_waiter;
        self->kill_waiter = nullptr;
    }
    if (w != nullptr) {
        /* 等的人也可能恰好是我自己（不会：register 拒绝 self），此处不判。 */
        wake_kill_waiter(w);
    }

    /* ② 我是 waiter：撤销反指，避免 victim 之后向已释放的 task* 发唤醒。
     *    waiting_on 只在「登记成功后」被 victim 清空，本地写与 victim 写
     *    在时间上串行（victim 必须等 register 成功才看得到本指针）。 */
    task* v = self->waiting_on;
    self->waiting_on = nullptr;
    if (v != nullptr) {
        spinlock_interrupt_about_guard g(v->task_lock);
        if (v->kill_waiter == self) v->kill_waiter = nullptr;
    }
}
