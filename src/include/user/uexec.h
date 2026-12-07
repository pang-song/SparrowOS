#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/uexec.h — v0.0.0 用户 ELF 加载器入口（draft，非契约）
 *
 * 依据：
 *   Docs/SparrowOS_user_call/v0.0.0_implementation_plan_draft.md  §WP4
 *   Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md
 *   Docs/SparrowOS_user_call/process_pcb_draft.md
 *   Docs/SparrowOS_user_call/user_process_exit_reap_draft.md
 *
 * 职责（单点）：
 *   initramfs 取文件 → FPA exact 解包镜像 → 严格 ELF 校验 →
 *   interval / proxy 切分 + 逐页映射 → 16 KiB 用户栈 →
 *   user_task_init/launch → 轮询 zombie_observe → release_user_process。
 *
 * 观测通道：v0.0.0 没有 read/write，全部日志写 exec_log_slice& out
 * （调用方保证其生命期覆盖本函数；本函数不持锁时打印）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t

class exec_log_slice;

/* uexec <initramfs_abs_path> <timeout_us>
 *
 * timeout_us = 观察窗口上限：每 2 ms 轮询 zombie_observe，进程提前退出就立刻
 * 收尸（因此日志里的 after_us 就是用户程序自己的运行/睡眠时长）。
 *
 * 成功（加载 + 运行到 zombie + 收尸完成）返回 result=SUCCESS 的 KURD。
 * 失败返回 result=FAIL 的 KURD；reason 取 errno（2=ENOENT / 8=ENOEXEC /
 * 12=ENOMEM / 16=EBUSY ...），out 里同时打印可读的 `-ENOEXEC` 之类文本。
 *
 * ⚠ timeout_us 到期后任务仍为 ZOMBIE_ALIVE（例如 M0 的 while(1) 自旋程序）：
 *   本函数只打 WARNING 并返回失败，不做危险 kill；资源原样保留（已知缺口，
 *   M1 的 uhello 会 exit，因此正常路径不受影响）。 */
KURD_t user_uexec_run(const char* path, uint64_t timeout_us, exec_log_slice& out);
