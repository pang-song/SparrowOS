/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/pending_signal.h — task::pending_signals 位图定义
 *
 * 唯一位图、唯一存储（terminate 草案 §3.1/§3.3 方案 A）。发送侧在
 * target->task_lock 内置位；victim 在自己上下文读取并自裁/交付。
 *
 *   SIGNAL_TERMINATE —— 组终止（exit_group / ring3 致命 fault 的连坐）
 *   SIGNAL_KILL      —— kthread 内部斩杀请求（request_kill；只允许
 *                       kernel 杀 kernel，见 Docs/Sched/kthread_kill_draft.md）
 *
 * 2026-12-10：原 task::kill_pending 并入本字段（c1）；kthread 视
 * SIGNAL_KILL 为其特化。两种位不混用：user 目标只收 TERMINATE，
 * kernel 目标只收 KILL。
 * ════════════════════════════════════════════════════════════════════════ */
#pragma once

#include "abi/base_types.h"

enum : u32 {
    SIGNAL_TERMINATE = 1u << 0,
    SIGNAL_KILL      = 1u << 1,
};
