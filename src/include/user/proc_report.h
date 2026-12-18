#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/proc_report.h — 用户进程收尸证据 / stdio dump 公共打印 helper
 *
 * 拆分来源：user/uexec.cpp 的静态 helper。跳 3 起 `wait`（新命令）与旧
 * `uexec` 共用同一套证据打印与 /stdout.<tid>.txt / /stderr.<tid>.txt dump；
 * 行为与原 uexec 逐字一致，只是前缀标签由调用方给出（"uexec" / "wait" /
 * "logs"）。
 *
 * 纪律：
 *   · 只在调用方未持锁时写 exec_log_slice& out（kshell 会话线程）；
 *   · print_termination / print_obs / print_task_time_bank / print_threads
 *     都必须在 release_user_process 之前调用（之后 task/PCB 已释放）；
 *   · dump_std_file 可以在收尸之后调用（tmpfs 文件按 tid 持久保留）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct process;
struct vfs_view_t;
class exec_log_slice;

/* 按记录（完整行）重放一个 view 内文件到 out；空文件不打印头。 */
void proc_report_dump_std_file(exec_log_slice& out, const char* tag,
                               vfs_view_t* view, const char* label,
                               const char* path);

/* 终止原因（exited / fault 现场）。必须在 release 之前调用。 */
void proc_report_termination(exec_log_slice& out, const char* tag,
                             uint64_t tid, const process* p);

/* 观测账本（syscall / rdtsc / pf / nr 位图 / anon 页）。release 之前调用。 */
void proc_report_obs(exec_log_slice& out, const char* tag, uint64_t tid,
                     const process* p);

/* task 时间桶累计。release 之前调用。 */
void proc_report_task_time_bank(exec_log_slice& out, const char* tag,
                                uint64_t tid);

/* 逐线程状态快照（process::threads 链）。release 之前调用。 */
void proc_report_threads(exec_log_slice& out, const char* tag, process* p);
