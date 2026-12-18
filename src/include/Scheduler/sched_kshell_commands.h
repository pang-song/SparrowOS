#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/sched_kshell_commands.h — 调度器 kshell 命令的跨文件契约
 * ════════════════════════════════════════════════════════════════════════ */

#include "abi/os_error_definitions.h"   // KURD_t

struct line_t;
class exec_log_slice;

/* 调度器 kshell 命令的通用失败 KURD（SCHEDULER/SCHEDULER，ERROR）。 */
KURD_t sched_cmd_fail();
