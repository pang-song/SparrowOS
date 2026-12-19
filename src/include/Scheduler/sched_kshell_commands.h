#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/sched_kshell_commands.h — 调度器 kshell 命令的跨文件契约
 * ════════════════════════════════════════════════════════════════════════ */

struct line_t;
class exec_log_slice;

/* 调度器 kshell 命令的通用内部失败。
 * 返回：-EIO（命令已先往 exec_log_slice 打印具体原因）。
 * 失败副作用：命令自身无回滚保证；调用方按 shell handler 失败统计。 */
int sched_cmd_fail();
