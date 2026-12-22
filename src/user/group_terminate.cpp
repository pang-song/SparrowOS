/* ════════════════════════════════════════════════════════════════════════
 * user/group_terminate.cpp — 组终止共享核心（exit_group / fault 同源）
 *
 * 见 Docs/SparrowOS_user_call/user_terminate_signal_draft.md §3.2 / §7：
 *   · send_pending：L1 置位；target 阻塞在高精度睡眠 / futex 等待上时主动
 *     唤醒；target 正 running 时另发定向 resched IPI，让它在最近安全点
 *     （sched 选主）看到 pending 自裁；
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
#include "Scheduler/per_processor_scheduler.h"  // task_pick_cpu / insert_ready_task
#include "Scheduler/sched_handoff.h"            // sched_owner_cpu（是否仍在拥有核栈上）
#include "arch/x86_64/Interrupt_system/loacl_processor.h"  // K_cs_idx / K_ds_ss_idx
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"  // send_resched_ipi
#include "arch/x86_64/cpuid_intel.h"            // fast_get_processor_id
#include "ktime.h"                              // timer_cancel_sync（摘 deadline 节点）
#include "Scheduler/futex.h"                    // futex_wake_killed（阻塞在 futex 的兄弟）
#include "boot/panic_v2.h"
#include "util/lock.h"

extern "C" char user_syscall_shadow_entry;      // priv shadow 落地 stub（asm）

/* ── 主动唤醒：只处理「阻塞在高精度睡眠」的兄弟 ────────────────────────────
 *
 * 用户线程目前唯一会挂进定时器红黑树的阻塞入口是 nanosleep
 * （user_task_sleep_hres → sleep_hres_commit：state=blocked + timer_node 入每核
 * deadline 队列）。futex 尚未实现，block_if_equal 等队列等待不做取消，按
 * terminate 草案 §7.5 的「不可打断阻塞」边界只保证醒来后发现已死。
 *
 * 为什么不能只置 pending 等它自然到点：兄弟可能睡了 30 s，进程 zombie 就被
 * 拖到 30 s 后（旧 uexec 1 s 上限会判超时）。摘队列让它立刻进 ready，sched()
 * 选中时因 pending_signals 命中走 resume 重定向，落地即自裁。
 *
 * 锁序：timer_cancel_sync 会跨核 IPI 并等待属主核执行，**绝不能持 task_lock
 * 调用**（属主核的时钟 ISR 回调 sched_timer_wake_task 也要取 task_lock，会
 * 互等）。故本函数只在 send_pending 释放 task_lock 之后进入。
 *
 * IF / 栈前提：本函数要求 **IF=1 且运行在任务自己的 priv_stack 上**
 * （priv shadow / kthread 上下文）。绝不能在 int-227 直通栈（每核 TSS.rsp0）
 * 上开中断调用：那里被抢占时保存的内核帧 rsp 不在 priv_stack，会触发
 * kthread_common_save OOR（2026-12-10 TCG 间歇性 panic 的根因）。
 * 因此 timer_cancel_sync 的 IF=1 断言保持开启，让违规调用当场炸而不是毁栈；
 * exit_group 已改为落 priv shadow 后再广播。
 */
static void wake_hres_sleeper(task* w)
{
    /* cancelled     = 节点已摘，回调此后不会执行 → 本函数负责把 w 放进 ready；
     * already_fired = 已到期（回调已把它 set_ready，或别的路径已唤醒）→ 无需动作；
     * failed        = 无法确认（IPI 超时，节点原样保留）→ 等它自然到点，
     *                 不在这里赌一把。 */
    if (ktime::timer_cancel_sync(w->timer_node) != ktime::cancel_result::cancelled)
        return;

    bool enqueue = false;
    {
        spinlock_interrupt_about_guard g(w->task_lock);
        if (w->get_state() != task_state_t::blocked) return;   // 别路已唤醒
        /* 节点虽已摘，但 w 可能还没真正切离拥有核的栈（sched() 交接点未走完）。
         * 与 wakeup_thread / bq_flush_pending 同款两段式：此时只登记
         * wake_pending，由拥有核在 sched_commit_publish 里补投 set_ready + 入队。 */
        if (sched_owner_cpu(w) >= 0) {
            w->wake_pending = true;
            w->on_blockers_queue_bit = false;
            w->wait_kind = (uint8_t)sync_wait_kind_t::wait_none;
            return;
        }
        w->on_blockers_queue_bit = false;
        w->wait_kind = (uint8_t)sync_wait_kind_t::wait_none;
        if (!w->set_ready())
            panic_v2(nullptr, "send_pending: hres waiter set_ready failed tid=%llu",
                     (unsigned long long)w->get_tid());
        w->task_event_shift(task::event_type_t::offline);
        enqueue = true;
    }
    if (!enqueue) return;

    const uint32_t self = fast_get_processor_id();
    const uint32_t target_cpu = task_pick_cpu(w, w->belonged_processor_id, self);
    per_processor_scheduler* target = get_other_scheduler(target_cpu);
    {
        spinlock_interrupt_about_guard gs(target->sched_lock);
        int ins_rc = target->insert_ready_task(w, false);
        if (ins_rc < 0)
            panic_v2(nullptr, "send_pending: hres waiter insert_ready failed tid=%llu rc=%d",
                     (unsigned long long)w->get_tid(), ins_rc);
    }
    /* 跨核唤醒：目标核可能在 hlt / 跑长任务，入队本身不踢它。 */
    if (target_cpu != self) send_resched_ipi(target_cpu);
}

void user_prepare_thread_exit_redirect(task* t)
{
    if (t == nullptr) return;
    __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
    t->priv_ctx.rdi = (uint64_t)t;
    t->priv_ctx.rsi = (uint64_t)&thread_exit_main;
    t->priv_ctx.core_ctx.idtctx.iret.rip = (uint64_t)&user_syscall_shadow_entry;
    t->priv_ctx.core_ctx.idtctx.iret.rsp =
        t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
    t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;
    t->choose = task::ctx_choose::priv;
}

[[noreturn]] void thread_exit_main(task* t)
{
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        panic_v2(nullptr, "thread_exit_main: null task/uctx/proc");
    }
    process* p = t->uctx->proc;
    if (!t->self_thread_exit_pending) {
        panic_v2(nullptr, "thread_exit_main: no pending thread exit");
    }
    t->self_thread_exit_pending = false;
    const uint64_t st = t->self_thread_exit_status;
    user_thread_exit(t, p, st);
}

bool send_pending(task* target, uint8_t kind, uint64_t status)
{
    if (target == nullptr) return false;

    bool sleep_hit = false;
    bool futex_hit = false;
    int ipi_cpu = -1;
    {
        spinlock_interrupt_about_guard g(target->task_lock);
        const task_state_t st = target->get_state();
        if (st == task_state_t::zombie || st == task_state_t::dead) return false;
        target->pending_signals |= SIGNAL_TERMINATE;
        target->pending_status   = status;
        target->pending_kind     = kind;

        /* 只对「blocked + 挂着自己的 wake_task 定时节点」走主动唤醒。
         * rb.queued 是启发式判据（ISR 会并发摘树）；权威判定交给
         * timer_cancel_sync 的返回值，摘不到就什么都不做。 */
        sleep_hit = (st == task_state_t::blocked) &&
                    target->on_blockers_queue_bit &&
                    target->timer_node.rb.queued &&
                    target->timer_node.kind == ktime::node_kind::wake_task;

        /* futex 等待：futex_home 非空 + claim==QUEUED。真正认领在桶锁内
         * 重验；这里只是启发式（可能在出锁后被 wake/timeout 抢先）。 */
        futex_hit = (st == task_state_t::blocked) &&
                    target->futex_home != nullptr &&
                    target->futex_claim == FUTEX_CLAIM_QUEUED;

        /* running 线程：与 request_kill 同口径补一发定向 resched IPI。
         * 目标正占着另一颗核的用户态，若只置 pending 就要等它的下个 20 ms
         * 定时心跳才会经过 sched 选主；IPI 让它在最近调度点就被选中并因
         * SIGNAL_TERMINATE 落到 priv shadow 自裁。同核不投（调用者正占本核，
         * target 不可能同时在本核 running）；blocked/ready 不投（唤醒路径自己
         * 会入队并踢核，选主时同样会检查 pending）。 */
        if (st == task_state_t::running) {
            const int owner = sched_owner_cpu(target);
            if (owner >= 0 && owner != (int)fast_get_processor_id())
                ipi_cpu = owner;
        }
    }

    if (futex_hit) {
        (void)futex_wake_killed(target);
    } else if (sleep_hit) {
        wake_hres_sleeper(target);
    }
    /* 锁外发 IPI：只写 ICR、不等待，没必要在 task_lock 临界区里做 MMIO。 */
    if (ipi_cpu >= 0) send_resched_ipi((uint32_t)ipi_cpu);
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

/* 收到 SIGNAL_TERMINATE 的线程落地前先权威锁定进程终止码（只锁先手）：
 *   · exit_group / fault 发起者已在 do_group_terminate 里钉死码，兄弟这里
 *     只看到 termination_locked==true，不覆盖；
 *   · kshell `kill <tid>` 没有发起者线程，首个到达安全点的 victim 线程在这里
 *     把 kind 钉成 pending_kind（killed）——否则最后一个线程走 do_thread_exit
 *     会把整组误记成 exited。 */
static void lock_termination_from_pending(task* t, process* p)
{
    const uint8_t kind = (t->pending_kind != 0)
                             ? t->pending_kind
                             : (uint8_t)termination_kind_t::killed;
    spinlock_interrupt_about_guard g(p->threads_lock);
    if (!p->termination_locked) {
        p->termination_locked = true;
        p->exit_status = t->pending_status;
        p->termination = termination_record_t{};
        p->termination.kind = kind;
    }
}

[[noreturn]] void group_terminate_main(task* t)
{
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        panic_v2(nullptr, "group_terminate_main: null task/uctx/proc");
    }
    process* p = t->uctx->proc;

    /* 被连坐的兄弟 / 被 kshell kill 的 victim：已收到 pending，直接自裁
     * （不再广播）。 */
    if ((t->pending_signals & SIGNAL_TERMINATE) != 0) {
        const uint64_t st = t->pending_status;
        t->pending_signals &= ~SIGNAL_TERMINATE;
        lock_termination_from_pending(t, p);
        user_thread_exit(t, p, st);
    }

    /* exit_group 自发起（do_exit_group 落影子前登记）：礼貌组终止。 */
    if (t->self_exit_pending) {
        t->self_exit_pending = false;
        const uint64_t st = t->self_exit_status;
        do_group_terminate(t, p, st, (uint8_t)termination_kind_t::exited,
                           /*rec=*/nullptr,
                           /*sibling_status=*/128ull + TERMINATE_CODE);
    }

    /* fault 发起者：按现场发起组终止。 */
    termination_record_t rec{};
    rec.kind    = (uint8_t)termination_kind_t::fault;
    rec.vector  = t->fault_vec;
    rec.errcode = t->fault_err;
    rec.address = t->fault_cr2_valid ? t->fault_cr2 : 0;
    rec.rip     = t->fault_rip;
    {
        /* kill 诊断由 user_fault_kill / user_fault_kill_from_uctx 在斩杀前
         * 暂存进 p->termination（threads_lock 保护）；快照带走进权威记录。 */
        spinlock_interrupt_about_guard g(p->threads_lock);
        rec.kill_tag = p->termination.kill_tag;
        rec.kill_why = p->termination.kill_why;
    }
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
    lock_termination_from_pending(t, p);
    user_thread_exit(t, p, st);
}
