/* ═══════════════════════════════════════════════════════════════════════
 * 阻塞唤醒的「两段式」搬运原语
 *
 * 本文件现在只剩两个函数：
 *   bq_pop_all       —— 队列锁内，把 task_wait_queue 弹进栈上 clamp
 *   bq_flush_pending —— 队列锁外，批量 blocked → ready + 跨核入就绪队列
 *
 * 历史（2026-11-06 第 4 跳删除，别再加回来）：
 *   句柄版 block_queue（qlock / push_tail / pop_all / pop_timeouts /
 *   enable_queue / disable_queue / is_queue_ready / pop_head / get_queue_event）、
 *   全局容器 container + container_lock + bq_alloc / bq_free / next_will_alloc_qid、
 *   以及 bq_timeout_sweeper（5s 兜底自扫）。删除理由与顺序见
 *   Docs/LockDiscipline.md §七.7/§七.8 与 Docs/Sched/block_if_equal_pointer_draft.md。
 *
 * 锁纪律：task_wait_queue::lock > task_lock > sched_lock（见 Docs/LockDiscipline.md §三）
 * ═══════════════════════════════════════════════════════════════════════ */

#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/sched_handoff.h"   // [FIX-F4] 跨核 handoff 登记（唤醒前查「是否仍在跑」）
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h" // send_resched_ipi
#include "arch/x86_64/cpuid_intel.h"   // fast_get_processor_id
#include "panic.h"
#include "boot/panic_v2.h"

// ── 指针版队列的锁内弹出 ────────────────────────────────────────────────
// 调用方必须持 q->lock；弹进栈上 clamp 后出锁，再由调用方 bq_flush_pending
// 批量 set_ready（两段式：锁内只 pop，重活在锁外做）。
void bq_pop_all(task_wait_queue* q, blocked_tasks_clamps_t* batch)
{
    if (!q || !batch) return;
    batch->batch_count = 0;          // 入口复位：clamp 可跨轮复用
    while (!q->inner.empty()) {
        if (batch->batch_count >= 64) break;   // 写前判，杜绝 arr[64] 越界
        task* t = q->inner.pop_front();
        batch->arr[batch->batch_count++] = t;
    }
    batch->is_queue_empty = q->inner.empty();
}

// FIFO 点唤醒：只动队首。与 bq_pop_all 同一两段式纪律（锁内只搬，锁外 flush）。
bool bq_pop_head(task_wait_queue* q, blocked_tasks_clamps_t* batch)
{
    if (!q || !batch) return false;
    batch->batch_count = 0;
    if (!q->inner.empty()) {
        batch->arr[0] = q->inner.pop_front();
        batch->batch_count = 1;
    }
    batch->is_queue_empty = q->inner.empty();
    return batch->batch_count != 0;
}

uint32_t bq_pop_head_n(task_wait_queue* q,
                       blocked_tasks_clamps_t* batch, uint32_t n)
{
    if (!q || !batch || n == 0) return 0;
    batch->batch_count = 0;
    while (n-- && !q->inner.empty()) {
        if (batch->batch_count >= 64) break;   // 与 bq_pop_all 同一 clamp 上限
        batch->arr[batch->batch_count++] = q->inner.pop_front();
    }
    batch->is_queue_empty = q->inner.empty();
    return batch->batch_count;
}

void bq_flush_pending(blocked_tasks_clamps_t *clamp){
    if (!clamp || clamp->batch_count == 0) return;

    // 唤醒返回码：1 = 已阻塞后被唤醒。bit1（= 超时唤醒）已随 5s 兜底删除。
    // 只服务内核等待原语续体（choose==priv 的 block_if_equal 等）：class-2 用户
    // 任务 choose==u_ctx，返回值在 uctx->xtd_ctx.rax，由阻塞侧默认值/唤醒侧在
    // ready 之前处理，本函数绝不覆盖它。
    constexpr uint8_t rax_enc = 0b01;

    for (uint32_t i = 0; i < clamp->batch_count; ++i) {
        task* t = clamp->arr[i];
        if (!t) continue;
        spinlock_interrupt_about_guard gt(t->task_lock);
        const task_state_t st = t->get_state();
        if (st != task_state_t::blocked) {
            // 已 ready/running/zombie/init：无需（也不可）唤醒，避免重复入队 [MS-7/MS-8]。
            t->wait_kind = (uint8_t)sync_wait_kind_t::wait_none;
            clamp->arr[i] = nullptr;
            continue;
        }
        if (sched_owner_cpu(t) >= 0) {
            // [FIX-F4 / MS-1] 该任务仍登记在某个核的 running 登记上（=还没真正切离本栈）：
            // 绝此刻 set_ready/异核入队；改为 wake_pending，交由其拥有核在 sched() 交接点补投。
            t->wake_pending = true;
            if (t->choose == task::ctx_choose::priv)
                t->wake_pending_rax = rax_enc;
            t->wait_kind = (uint8_t)sync_wait_kind_t::wait_none;
            clamp->arr[i] = nullptr;   // 本项不参与第二轮入队
            continue;
        }
        if (t->choose == task::ctx_choose::priv)
            t->priv_ctx.rax = rax_enc;
        t->set_ready();
        t->on_blockers_queue_bit = false;
        t->wait_kind = (uint8_t)sync_wait_kind_t::wait_none;
        t->task_event_shift(task::event_type_t::offline);
    }

    for (uint32_t i = 0; i < clamp->batch_count; ++i) {
        task* t = clamp->arr[i];
        if (!t) continue;
        // [affinity] 唤醒落点按掩码选：0（随波逐流）→ 上次核（软亲和）；
        // 非 0 → 优先上次核（若在掩码内），否则最低置位核。
        const uint32_t target_cpu = task_pick_cpu(t, t->belonged_processor_id,
                                                  fast_get_processor_id());
        per_processor_scheduler* target = get_other_scheduler(target_cpu);
        {
            spinlock_interrupt_about_guard gs(target->sched_lock);
            int ins_rc = target->insert_ready_task(t, false);
            if (ins_rc < 0) {
                panic_v2(nullptr,
                    "bq_system: insert_ready_task failed on target cpu rc=%d",
                    ins_rc);
            }
        }
        // 跨核唤醒：目标核可能在 common_idle 的 hlt 里，或正跑别的长任务。
        // ready 队列入队本身不会踢它；补一发定向 resched IPI，把唤醒延迟
        // 从「下一个定时器心跳」压到微秒级。同核唤醒不投（中断返回路径的
        // TOKEN_FLAG 已负责调度）。
        if (target_cpu != fast_get_processor_id())
            send_resched_ipi(target_cpu);
    }
}

blocked_tasks_clamps_t::blocked_tasks_clamps_t()
{
    __builtin_memset(this, 0, sizeof(blocked_tasks_clamps_t));
}
