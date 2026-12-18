/* ════════════════════════════════════════════════════════════════════════
 * user/group_terminate.h — 组终止（terminate 骨架）共享接口
 *
 * 定位：`exit_group` 与 ring3 致命 `fault` 是同一套「发送 / 交付 / 结算」的
 * 两个薄壳。核心是 do_group_terminate()；exit_group 从 syscall 侧调它，
 * fault 从 priv_stack 影子落地后调它（group_terminate_main）。
 *
 * 见 Docs/SparrowOS_user_call/user_terminate_signal_draft.md §7。
 * ════════════════════════════════════════════════════════════════════════ */
#pragma once

#include <stdint.h>

#include "Scheduler/pending_signal.h"   // SIGNAL_TERMINATE（位图唯一定义）

struct task;
struct process;
struct termination_record_t;

/* 「组终止」内部伪信号号（Linux 未占用 65）；兄弟线程 per-thread 码 = 128+65。 */
constexpr uint64_t TERMINATE_CODE = 65;

/* L1 发送：置 pending；target 阻塞在 hres 睡眠 / futex 上时主动唤醒；
 * target 正 running 时另发定向 resched IPI（同 request_kill 口径）。
 * 写者在 target->task_lock 内置位；唤醒与 IPI 都在锁外做（timer_cancel_sync
 * 会跨核 IPI 等待，不得持 task_lock）。
 * 调用前提：IF=1 且运行在任务 priv_stack（priv shadow / kthread 上下文）。
 * 禁止在 int-227 直通栈（每核 TSS.rsp0）上调用。 */
bool send_pending(task* target, uint8_t kind, uint64_t status);

/* 共享核心（noreturn）：权威锁进程终止码 → 快照线程 → 向兄弟发 pending →
 * 自己 do_thread_exit。exit_group 与 fault 都调它。 */
[[noreturn]] void do_group_terminate(task* t, process* p, uint64_t status,
                                     uint8_t kind,
                                     const termination_record_t* rec,
                                     uint64_t sibling_status);

/* priv_stack 影子落地业务体（noreturn）：
 *   · 本线程若已收到 SIGTERM pending（被连坐的兄弟）→ 自裁；
 *   · 否则按 t 的 fault 现场发起组终止（fault 发起者）。 */
[[noreturn]] void group_terminate_main(task* t);

/* 把 priv_ctx 配成「落到 user_syscall_shadow_entry 跑 group_terminate_main」，
 * 并置 choose=priv。用于 fault 入口与 sched() 的 resume 重定向。 */
void user_prepare_group_terminate_redirect(task* t);

/* 普通 exit（nr=60）带 clear_child_tid 时的 priv shadow 跳板：
 * 与 group 版同形，只是落地业务体为 thread_exit_main。 */
void user_prepare_thread_exit_redirect(task* t);
[[noreturn]] void thread_exit_main(task* t);

/* 在用户线程「即将做系统调用」处交付 pending（自裁）；无 pending 时返回。 */
void user_deliver_pending(task* t);

/* 线程级退出的全局薄包装（实现为 syscall.cpp 内的 do_thread_exit）。
 * 供 group_terminate.cpp 在不引入 syscall.cpp 内部匿名符号的前提下调用。 */
[[noreturn]] void user_thread_exit(task* t, process* p, uint64_t status);
