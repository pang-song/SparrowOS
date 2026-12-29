/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/kill_waiter.h — 「杀了等它死」的单等待者（terminate 草案 §7.4）
 *
 * victim 的 task::kill_waiter 由 victim->task_lock 保护，单等待者：
 *   · 等待方先 register(target, self)：target 已 zombie/dead → already_dead；
 *     已有等待者 → busy；否则登记成功，再由调用方阻塞自己。
 *   · victim 在 set_zombie() 之后调 kill_waiter_on_death(victim)：
 *     持 task_lock 取走 waiter，出锁后唤醒（对齐 bq 两段式）。
 *   · 等待方死亡时也必须调同一个 on_death：撤销 waiting_on 反指，避免
 *     victim 之后向已释放的 task* 发唤醒。
 *
 * 锁序：victim->task_lock 与 waiter->task_lock **不嵌套**（先释放 victim
 * 锁，再取 waiter 锁）。见 Docs/LockDiscipline.md。
 *
 * 唤醒语义是「目标已 zombie」：进程级 thread_count 可能还没归零，调用方
 * 若要等进程整体死亡，需另有谓词（v1 仅供 task 级等待）。
 * ════════════════════════════════════════════════════════════════════════ */
#pragma once

#include "abi/base_types.h"

struct task;

enum class kill_wait_reg : u8 {
    registered   = 0,   // 已登记；调用方随后阻塞自己
    already_dead = 1,   // 目标已 zombie/dead，无需等待
    busy         = 2,   // 已有等待者（v1 单等待者）
};

/* 调用前提：target / waiter 非空且 target != waiter。 */
kill_wait_reg kill_waiter_register(task* target, task* waiter);

/* 任务死亡统一出口（set_zombie 之后调用，不得持任何锁）：
 *   ① 若 self 有 kill_waiter：取走并唤醒它（两段式，锁外唤醒）；
 *   ② 若 self 是某个 target 的等待者：撤销 target->kill_waiter 反指。 */
void kill_waiter_on_death(task* self);
