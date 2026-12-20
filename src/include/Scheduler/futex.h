#pragma once
/*
 * Scheduler/futex.h — futex 0.1（WAIT/WAKE）内核侧接口
 *
 * 协议 / 判据见 Docs/SparrowOS_user_call/futex_0_1_draft.md。
 * 等待队列复用 task_wait_queue：节点 = task::wait_node（零分配），
 * 键/状态 = task 本体的 futex_*（见 task.h）。
 *
 * 锁序：futex_bucket::q.lock > task_lock > sched_lock
 */

#include <stdint.h>

#include "Scheduler/wait_queue.h"   // task_wait_queue（含 task.h / ListIntrusive）
#include "arch/x86_64/abi/pt_regs.h" // x64_standard_context_v2

struct process;

/* futex claim 状态（task::futex_claim）。全部在 bucket.q.lock 内迁移。 */
enum futex_claim_t : uint8_t {
    FUTEX_CLAIM_NONE    = 0,
    FUTEX_CLAIM_QUEUED  = 1,
    FUTEX_CLAIM_WAKE    = 2,   // futex_wake 认领
    FUTEX_CLAIM_TIMEOUT = 3,   // 时钟 ISR 认领
    FUTEX_CLAIM_KILL    = 4,   // 组终止 / killer 认领
};

/* 一个哈希桶 = 一条侵入式等待队列 + 锁。表是全局固定数组（256），
 * 键里带 AddressSpace*，所以不需要把表挂到 AS 上。 */
struct futex_bucket {
    task_wait_queue q;
};

/* futex_wait（class 2）返回契约：
 *   · 快路径（校验失败，如参数非法 / -EFAULT / 期望值不等 -EAGAIN）：返回负 errno；
 *     wrapper 把它写回 frame->rax 后直接返回，同 class 0。
 *   · 慢路径（期望值匹配、成功阻塞）：永不返回。默认返回 0 在 task_lock 内先写进
 *     rsp0 帧 frame->rax，再随 kthread_common_save(frame, true, t) 原子保存到
 *     t->uctx->xtd_ctx；正常 wake 不写 uctx，沿用已暂存的 0；超时由时钟 ISR
 *     在 ready 之前覆盖 uctx->xtd_ctx.rax = -ETIMEDOUT；kill/terminate 走终止路径。 */
int64_t do_futex_wait(task* t, x64_standard_context_v2* frame,
                      uint64_t uaddr, uint64_t expected, uint64_t wake_off_us);

/* futex_wake（class 1 SHADOW）：返回实际唤醒数。 */
int64_t do_futex_wake(task* t, process* p, uint64_t uaddr, uint64_t n);

/* 内核内部唤醒（clear_child_tid 的 exit wake 等）。
 * 要求调用点 IF=1（timer_cancel_sync 跨核 IPI 的前提）；IF=0 时跳过取消，
 * 只做摘链+唤醒，避免与时钟 ISR 互等。 */
int64_t futex_wake_internal(process* p, uint64_t uaddr, uint64_t n);

/* 组终止 / killer 路径：若 target 正挂在 futex 桶里，认领并唤醒。
 * 返回 true = 已处理（摘链/唤醒或已被别的路径认领）。 */
bool futex_wake_killed(task* target);
