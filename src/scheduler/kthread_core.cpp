/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/kthread_core.cpp — kthread ABI 表内调用的架构无关业务层
 *
 * 职责：任务状态机、锁、谓词判定、入队/挂 timer、自愿点 SIGNAL_KILL、
 * kill_waiter_on_death、就绪编排。架构 wrapper（src/arch/x86_64/Interrupts/
 * kthread_abi_x64.cpp）负责解帧、写返回槽与提供 kthread_ctx_ops 实现。
 *
 * 锁与保存纪律：
 *   · 谓词判定 → save_current（含默认返回码）→ set_blocked/入队必须落在同一个
 *     锁临界区内；save 必须早于任务可被唤醒者看见。
 *   · 业务层直接 panic_v2(nullptr, ...)：panic 采样调用瞬间的调用栈即可。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/kthread_core.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/wait_queue.h"
#include "Scheduler/kill_waiter.h"
#include "ktime.h"
#include "boot/panic_v2.h"

namespace {
[[noreturn]] inline void panic_state_failed(const char* what)
{
    panic_v2(nullptr, "%s: set_state failed", what);
}
} // namespace

// ── 调用号 0：exit ───────────────────────────────────────────────────────
[[noreturn]] void kthread_exit_core(kthread_ctx_ops& ctx)
{
    task* exit_task = kthread_current_task();
    {
        spinlock_interrupt_about_guard g(exit_task->task_lock);
        ctx.save_current(kthread_call_num::exit);
        if (!exit_task->set_zombie())
            panic_state_failed("exit");
    }
    /* 死亡统一出口：唤醒「杀了等它死」的等待者（出锁后做）。 */
    kill_waiter_on_death(exit_task);
    ctx.switch_out();
    panic_v2(nullptr, "scheduler returned after exit (zombie task)");
}

// ── 调用号 2：yield ──────────────────────────────────────────────────────
// 同任务就地落地（prev == to_run）时 switch_out() 会正常返回，由 ivec 继续
// iretq；因此本函数不能标 [[noreturn]]。
void kthread_yield_core(kthread_ctx_ops& ctx)
{
    per_processor_scheduler& scheduler = *get_self_scheduler();
    task* yield_task = kthread_current_task();
    {
        spinlock_interrupt_about_guard g(yield_task->task_lock);
        ctx.save_current(kthread_call_num::yield);
        if (!yield_task->set_ready())
            panic_state_failed("yield");
    }
    if (!scheduler.is_the_idle_task(yield_task)) {
        spinlock_interrupt_about_guard g(scheduler.sched_lock);
        scheduler.insert_ready_task(yield_task);
    }
    ctx.switch_out();
}

// ── 调用号 4：block ──────────────────────────────────────────────────────
[[noreturn]] void kthread_block_core(kthread_ctx_ops& ctx)
{
    task* blocked_task = kthread_current_task();
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(blocked_task->task_lock);
        ctx.save_current(kthread_call_num::block);
        // 自愿点：已被请求斩杀 → 不进入 blocked，直接自裁（kthread_kill_draft §5.1）。
        // 必须先 save 再判：保存要求 running 态，且自裁后 zombie_observe 要读 priv_ctx。
        if (blocked_task->has_pending(SIGNAL_KILL)) {
            if (!blocked_task->set_zombie())
                panic_state_failed("block (kill)");
            killed = true;
        } else if (!blocked_task->set_blocked()) {
            panic_state_failed("block");
        }
    }
    if (killed) kill_waiter_on_death(blocked_task);
    ctx.switch_out();
    panic_v2(nullptr, "scheduler returned after block (blocked task)");
}

// ── 调用号 7 / 8：指针版 block_if_equal ─────────────────────────────────
// 契约：
//   1. 第 4 参 = task::event_type_t wait_type，记进任务的事件桶；
//   2. 无超时兜底：判谓词 + 入队与唤醒侧严格互斥；
//   3. 返回值 0 = 谓词已翻、没等；1 = 阻塞后被唤醒（唤醒者按既有约定覆盖）。
void block_if_equal_core(task_wait_queue* q,
                         uint64_t* check_address,
                         uint64_t block_token,
                         task::event_type_t wait_type,
                         uint8_t wait_kind,
                         kthread_ctx_ops& ctx)
{
    task* blocked_task = kthread_current_task();

    if (q == nullptr) {
        // 队列指针由调用方给出：null = 调用方编程错误（队列必须先于等待者
        // 存在）。继续跑会把错误吞成「谓词命中、没等」的假成功。
        panic_v2(nullptr, "block_if_equal: null wait queue");
    }

    bool should_block = false;
    bool killed = false;
    {
        // 判谓词与入队必须在同一个 q->lock 临界区内（见 Scheduler/wait_queue.h 头注）：
        // 唤醒侧「锁内 bq_pop_all → 出锁 bq_flush_pending」与本段互斥，
        // 因此不存在「读到旧 token 且没被 pop 到」的丢唤醒窗口。
        spinlock_interrupt_about_guard g(q->lock);
        if (*check_address == block_token) {
            spinlock_interrupt_about_guard h(blocked_task->task_lock);
            ctx.save_current(1);   // 返回值：1 = 已阻塞（醒来时由唤醒者覆写为 1）
            // 自愿点：已被请求斩杀 → 不入队，直接自裁（kthread_kill_draft §5.1）。
            // 命中时绝不能 push 进 q：唤醒侧会 flush 到 zombie → set_ready panic。
            if (blocked_task->has_pending(SIGNAL_KILL)) {
                if (!blocked_task->set_zombie())
                    panic_state_failed("block_if_equal (kill)");
                killed = true;
            } else {
                if (!blocked_task->set_blocked())
                    panic_state_failed("block_if_equal");
                blocked_task->task_event_shift(wait_type);
                blocked_task->on_blockers_queue_bit = true;
                blocked_task->wait_kind = wait_kind;
                // 阻塞在等待队列上的任务不挂 deadline 队列，也不需要任何时间戳字段：
                // 它们只由唤醒者 pop + flush 叫醒（本原语无超时兜底）。
                if (!q->inner.push_back(*blocked_task)) {
                    // 侵入式节点已在某条等待链上 = 双重阻塞/复用节点，属编程违约：
                    // 本原语无超时兜底，静默返回就是永久挂起，必须就地炸。
                    panic_v2(nullptr, "block_if_equal: waiter already linked");
                }
                should_block = true;
            }
        } else {
            // 谓词已翻（要等的东西已经到了）→ 不阻塞，整字清零返回。
            // 不能做位掩码：rax 进本函数时是调用号 7（0b111），清 bit0 会把
            // 「没等」返回成 3（历史现场见 block_if_equal_pointer_draft）。
            ctx.return_now(0);
        }
    }
    if (killed) {
        // 两把锁都已释放，出锁再切走。
        kill_waiter_on_death(blocked_task);
        ctx.switch_out();
        panic_v2(nullptr, "scheduler returned after kill (zombie task)");
    }
    if (should_block) {
        ctx.switch_out();
    }
}

// ── 调用号 9：单槽版 block_if_equal ──────────────────────────────────────
// lk 必须就是唤醒侧翻谓词、取槽时持有的那把锁；落槽前槽位非空 = 第二个
// 等待者（槽位复用/记账错误）→ 就地 panic。返回值 0/1 同 7 号。
void block_if_equal_slot_core(spinlock_cpp_t* lk,
                              task** slot,
                              uint64_t* check_address,
                              uint64_t block_token,
                              task::event_type_t wait_type,
                              kthread_ctx_ops& ctx)
{
    task* blocked_task = kthread_current_task();

    if (lk == nullptr || slot == nullptr || check_address == nullptr)
        panic_v2(nullptr, "block_if_equal_slot: null lock/slot/predicate");

    bool should_block = false;
    bool killed = false;
    {
        // 「读谓词 → set_blocked → 落槽」同一临界区（与 7 号同一纪律）：
        // 唤醒侧「锁内取槽 → 出锁 bq_flush_pending」与之互斥，
        // 因此不存在「读到旧哨兵且没被唤醒者看见」的丢唤醒窗口。
        spinlock_interrupt_about_guard g(*lk);
        if (*check_address == block_token) {
            if (*slot != nullptr)
                panic_v2(nullptr, "block_if_equal_slot: waiter slot already occupied");
            {
                spinlock_interrupt_about_guard h(blocked_task->task_lock);
                ctx.save_current(1);   // 返回值：醒来时由唤醒者覆写为 1
                // 自愿点：已被请求斩杀 → 不落槽、不进入 blocked，直接自裁
                // （kthread_kill_draft §5.1）。命中时绝不能把 zombie 写进槽：
                // 唤醒侧 flush zombie → set_ready panic。
                if (blocked_task->has_pending(SIGNAL_KILL)) {
                    if (!blocked_task->set_zombie())
                        panic_state_failed("block_if_equal_slot (kill)");
                    killed = true;
                } else {
                    if (!blocked_task->set_blocked())
                        panic_state_failed("block_if_equal_slot");
                    blocked_task->task_event_shift(wait_type);
                    blocked_task->on_blockers_queue_bit = true;
                    blocked_task->wait_kind = (uint8_t)sync_wait_kind_t::wait_generic;
                }
            }
            if (!killed) {
                *slot = blocked_task;
                should_block = true;
            }
        } else {
            // 谓词已翻：整字清零返回（同 7 号，不做位掩码）
            ctx.return_now(0);
        }
    }
    if (killed) {
        // 已出 lk 与 task_lock，出锁再切走。
        kill_waiter_on_death(blocked_task);
        ctx.switch_out();
        panic_v2(nullptr, "scheduler returned after kill (zombie task)");
    }
    if (should_block) {
        ctx.switch_out();
    }
}

// ── 调用号 10：高精度睡眠 ────────────────────────────────────────────────
// 把任务按微秒 deadline 睡下去；default_ret 由调用方（架构入口）给出并随
// save_current 整字保存。保存与挂 timer/置 blocked 在同一 task_lock 临界区内，
// 保证任务被唤醒者认领前现场已完整。
[[noreturn]] void sleep_hres_core(task* sleeper_task,
                                   uint64_t us,
                                   uint64_t default_ret,
                                   kthread_ctx_ops& ctx)
{
    ktime::per_cpu_timer_base& base = ktime::timer_base();
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(sleeper_task->task_lock);
        ctx.save_current(default_ret);
        // 自愿点：已被请求斩杀 → 不挂定时器、不进入 blocked，直接自裁
        // （kthread_kill_draft §5.1）。命中时下面一串「入队/挂表/事件记账」
        // 全部跳过，否则 zombie 会带着 on_blockers_queue_bit / timer_node
        // 的脏状态被回收。
        if (sleeper_task->has_pending(SIGNAL_KILL)) {
            if (!sleeper_task->set_zombie())
                panic_state_failed("hres sleep (kill)");
            killed = true;
        } else {
            ktime::timer_node& n = sleeper_task->timer_node;
            n.ddline_us = ktime::get_microsecond_stamp() + us;
            n.seq       = base.next_seq();
            n.func      = &sched_timer_wake_task;
            n.ctx       = sleeper_task;
            n.kind      = ktime::node_kind::wake_task;
            // 属主核：本任务节点是直接 insert 的，不经过 timer_register，
            // 必须在这里自己盖戳。timer_cancel_sync 靠它判断「同核直摘 / 跨核
            // returnable IPI」；漏写会退化成「都以为是 cpu0」。
            n.owner_cpu = (uint8_t)kthread_current_cpu();
            n.next_due  = nullptr;
            if (!sleeper_task->set_blocked())
                panic_state_failed("hres sleep");
            sleeper_task->on_blockers_queue_bit = true;
            sleeper_task->task_event_shift(task::event_type_t::sleep);
            /* 先置 blocked 再入队：否则 ISR 可能先摘走节点、而任务还没进入 blocked。 */
            if (!base.insert(n))
                panic_v2(nullptr, "hres sleep: duplicate timer node (task already queued)");
        }
    }
    /* 队首可能因这次插入变早 —— 立刻判一次是否需要重武装。
     * 命中斩杀时根本没插节点，重武装没有意义，跳过。 */
    if (!killed)
        base.arm_if_needed(ktime::get_microsecond_stamp());
    else
        kill_waiter_on_death(sleeper_task);

    ctx.switch_out();
    panic_v2(nullptr, "scheduler returned after hres sleep (blocked task)");
}

// ── 调用号 11：wait_task_dead ────────────────────────────────────────────
// 返回：0 = 登记后阻塞、被死亡唤醒；1 = 已死；2 = busy（已有等待者）。
void wait_task_dead_core(task* target, kthread_ctx_ops& ctx)
{
    task* self = kthread_current_task();

    if (target == nullptr)
        panic_v2(nullptr, "wait_task_dead: null target");
    if (target == self)
        panic_v2(nullptr, "wait_task_dead: self target tid=%llu",
                 (unsigned long long)self->get_tid());

    /* 先立反指再登记：victim 的 notify 只会在登记成功后看到本指针，
     * 因此两个写者（本地 / victim 清空）在时间上串行。登记失败要撤回。 */
    self->waiting_on = target;
    const kill_wait_reg r = kill_waiter_register(target, self);
    if (r == kill_wait_reg::already_dead) {
        self->waiting_on = nullptr;
        ctx.return_now(1);
        return;
    }
    if (r == kill_wait_reg::busy) {
        self->waiting_on = nullptr;
        ctx.return_now(2);
        return;
    }

    bool killed = false;
    {
        spinlock_interrupt_about_guard g(self->task_lock);
        ctx.save_current(0);   // 醒来后的返回值 = 0（已等到）
        // 自愿点：已被请求斩杀 → 不入 blocked，直接自裁（同其它阻塞原语）。
        if (self->has_pending(SIGNAL_KILL)) {
            if (!self->set_zombie())
                panic_state_failed("wait_task_dead (kill)");
            killed = true;
        } else {
            if (!self->set_blocked())
                panic_state_failed("wait_task_dead");
            self->task_event_shift(task::event_type_t::wait_other);
        }
    }
    if (killed) kill_waiter_on_death(self);

    ctx.switch_out();
    panic_v2(nullptr, "scheduler returned after wait_task_dead (blocked task)");
}
