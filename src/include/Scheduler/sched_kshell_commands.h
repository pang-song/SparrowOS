#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/sched_kshell_commands.h — 调度器 kshell 命令的跨文件契约
 *
 * 2026-12-08：affinity_stress 从 sched_kshell_commands.cpp 拆出后，
 * 它需要的共享失败构造器（其它调度命令也在用）在这里声明。
 * ════════════════════════════════════════════════════════════════════════ */

#include "abi/os_error_definitions.h"   // KURD_t

struct line_t;
class exec_log_slice;

/* 调度器 kshell 命令的通用失败 KURD（SCHEDULER/SCHEDULER，ERROR）。 */
KURD_t sched_cmd_fail();

/* affinity_stress 命令（实现见 scheduler/affinity_stress.cpp）。 */
KURD_t cmd_affinity_stress(const line_t* line, exec_log_slice& out);
