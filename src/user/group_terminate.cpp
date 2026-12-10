/* ════════════════════════════════════════════════════════════════════════
 * user/group_terminate.cpp — 组终止共享核心（exit_group / fault 同源）
 *
 * 见 Docs/SparrowOS_user_call/user_terminate_signal_draft.md §7：
 *   · send_pending：L1 置位（在 target->task_lock 内写，不唤醒）；
 *   · do_group_terminate：权威锁进程码 → 快照线程 → 兄弟发 pending → 自己退；
 *   · group_terminate_main：priv_stack 影子落地业务体（fault 发起者 / 被连坐兄弟）；
 *   · user_prepare_group_terminate_redirect：配 priv_ctx 落到 shadow entry。
 *
 * 线程级退出走 syscall.cpp 暴露的 user_thread_exit（内部即 do_thread_exit）。
 * ════════════════════════════════════════════════════════════════════════ */
#include "user/group_terminate.h"

#include <stdint.h>

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/scheduler_types.h"          // task_state_t / INIT_DEFAULT_RFLAGS
#include "arch/x86_64/Interrupt_system/loacl_processor.h"  // K_cs_idx / K_ds_ss_idx
#include "boot/panic_v2.h"
#include "util/lock.h"

extern "C" char user_syscall_shadow_entry;      // priv shadow 落地 stub（asm）

bool send_pending(task* target, uint8_t kind, uint64_t status)
{
    if (target == nullptr) return false;
    spinlock_interrupt_about_guard g(target->task_lock);
    const task_state_t st = target->get_state();
    if (st == task_state_t::zombie || st == task_state_t::dead) return false;
    target->pending_signals |= SIGNAL_TERMINATE;
    target->pending_status   = status;
    target->pending_kind     = kind;
    return true;
}

void user_prepare_group_terminate_redirect(task* t)
{
    if (t == nullptr) return;
    __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
    t->priv_ctx.rdi = (uint64_t)t;
    t->priv_ctx.rsi = (uint64_t)&group_terminate_main;
    t->priv_ctx.core_ctx.idtctx.iret.rip = (uint64_t)&user_syscall_shadow_entry;
    t->priv_ctx.core_ctx.idtctx.iret.rsp =
        t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
    t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;
    t->choose = task::ctx_choose::priv;
}

[[noreturn]] void do_group_terminate(task* t, process* p, uint64_t status,
                                     uint8_t kind,
                                     const termination_record_t* rec,
                                     uint64_t sibling_status)
{
    /* 1) 权威锁定进程终止码：先手者定，后来者（含最后退出线程）不覆盖。 */
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        if (!p->termination_locked) {
            p->termination_locked = true;
            p->exit_status = status;
            if (rec != nullptr) {
                p->termination = *rec;
            } else {
                p->termination = termination_record_t{};
                p->termination.kind = kind;
            }
        }
    }

    /* 2) 快照线程集合：threads_lock 是叶锁，出锁后再逐个取目标 task_lock。 */
    task* snap[64];
    uint32_t n = 0;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        for (task* x = p->threads; x != nullptr; x = x->next_thread) {
            if (n >= 64) break;
            snap[n++] = x;
        }
    }

    /* 3) 向兄弟发 terminate pending：绝不远程 set_zombie。 */
    for (uint32_t i = 0; i < n; ++i) {
        if (snap[i] == t) continue;
        (void)send_pending(snap[i], (uint8_t)termination_kind_t::killed,
                           sibling_status);
    }

    /* 4) 自己线程级结算并切走。 */
    user_thread_exit(t, p, status);
}

[[noreturn]] void group_terminate_main(task* t)
{
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        panic_v2(nullptr, "group_terminate_main: null task/uctx/proc");
    }
    process* p = t->uctx->proc;

    /* 被连坐的兄弟：已收到 pending，直接自裁（不再广播）。 */
    if ((t->pending_signals & SIGNAL_TERMINATE) != 0) {
        const uint64_t st = t->pending_status;
        t->pending_signals &= ~SIGNAL_TERMINATE;
        user_thread_exit(t, p, st);
    }

    /* fault 发起者：按现场发起组终止。 */
    termination_record_t rec{};
    rec.kind    = (uint8_t)termination_kind_t::fault;
    rec.vector  = t->fault_vec;
    rec.errcode = t->fault_err;
    rec.address = t->fault_cr2_valid ? t->fault_cr2 : 0;
    rec.rip     = t->fault_rip;
    const uint64_t status = 128ull + (uint64_t)t->fault_vec;
    do_group_terminate(t, p, status, (uint8_t)termination_kind_t::fault,
                       &rec, status);
}

void user_deliver_pending(task* t)
{
    if (t == nullptr) return;
    if ((t->pending_signals & SIGNAL_TERMINATE) == 0) return;
    process* p = (t->uctx != nullptr) ? t->uctx->proc : nullptr;
    if (p == nullptr) return;
    const uint64_t st = t->pending_status;
    t->pending_signals &= ~SIGNAL_TERMINATE;
    user_thread_exit(t, p, st);
}
