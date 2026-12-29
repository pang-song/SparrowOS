#pragma once
#include "abi/base_types.h"
#include "Scheduler/task.h"
#include "Scheduler/wait_queue.h"  // task_wait_queue（侵入式等待队列）

/*
 * 阻塞唤醒的「两段式」搬运原语
 * ═══════════════════════════════════════════════════════════════════════
 * 等待侧（`block_if_equal`）在 `task_wait_queue::lock` 内完成
 *   「读谓词 → set_blocked → 入队」；
 * 唤醒侧对应
 *   「锁内 `bq_pop_all` → 出锁 `bq_flush_pending`」。
 *
 * 为什么锁内只搬、不唤醒：`bq_flush_pending` 要拿 `task_lock` → `sched_lock`，
 * 还要跨核入就绪队列，属于重活；放在队列锁里会把「正确性锁」的持有段拉长，
 * 并在 IRQ 上下文里做调度相关操作。见 Docs/LockDiscipline.md §3.4。
 *
 * 历史：本文件过去还装着句柄版 `block_queue`（`qlock` / `push_tail` / `pop_timeouts` /
 * `enable_queue` …）与全局容器 `bq_alloc` / `bq_free` / 5s 超时自扫。那一整套已于
 * 2026-11-06 第 4 跳整体删除——等待谓词与队列必须同属一个结构，不许跨结构查表借锁。
 */

struct blocked_tasks_clamps_t {
    u8 batch_count;
    bool is_queue_empty;
    task* arr[64];
    blocked_tasks_clamps_t();
};

/*
 * 侵入式等待队列（task_wait_queue）的锁内弹出：
 *   调用方必须持有 q->lock，弹进栈上 clamp 后**出锁**再 bq_flush_pending
 *   （两段式：锁内只 pop，重活在锁外做）。pop 只摘链，不释放节点。
 * 实现见 src/scheduler/bq_system.cpp。
 */
void bq_pop_all(task_wait_queue* q, blocked_tasks_clamps_t* clamp);

/*
 * FIFO 点唤醒：调用方必须持 q->lock，从**队首**弹出 1 个 / 至多 n 个
 * 到栈上 clamp，出锁后再 bq_flush_pending。与 bq_pop_all 的广播相对：
 * 睡眠锁（kmutex/ksemaphore/krwlock）只醒该醒的人，不惊群。
 */
bool bq_pop_head(task_wait_queue* q, blocked_tasks_clamps_t* clamp);
u32 bq_pop_head_n(task_wait_queue* q,
                       blocked_tasks_clamps_t* clamp, u32 n);

/*
 * 批量唤醒：对 clamp 里的每个 task 做「blocked → ready」并跨核入就绪队列。
 * 必须在队列锁**外**调用；函数内部先整批做状态迁移，再整批跨核入队。
 *
 * 唤醒后仅对选择 priv 上下文的内核等待续体（choose==priv）写 priv_ctx.rax = 1
 * （= 已阻塞后唤醒）；class-2 用户任务（choose==u_ctx）的返回值在
 * uctx->xtd_ctx.rax，由阻塞侧默认值/唤醒侧在 ready 之前决定，本原语不写 uctx。
 * task.h 里曾经还有 bit1「超时唤醒」，随 5s 超时兜底一起删除；现在本原语没有
 * 超时出口，只有「被唤醒」这一条路。
 */
void bq_flush_pending(blocked_tasks_clamps_t* clamp);
