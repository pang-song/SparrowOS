#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/syscall.h — 内核侧 int 227 dispatcher 入口（ABI 常量见 abi/usercall_abi.h）
 *
 * 依据（draft，非契约）：
 *   Docs/SparrowOS_user_call/direct_syscall_abi_draft.md
 *   Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md
 *   Docs/SparrowOS_user_call/v0.0.0_implementation_plan_draft.md §WP3
 *
 * 参数寄存器走 SysV 六参数：rdi / rsi / rdx / rcx / r8 / r9。
 * 返回写回 frame->rax：成功 = 非负；失败 = -errno。
 *
 * v0.0.0 的执行路径简化（重要，别当最终语义）：
 *   int 227 从 TSS.rsp0 进入，IF=0。本版 **不做 priv_stack 影子切换**：
 *   class 0/1 全部在 rsp0 上同步跑完（调用都有界），class 2 的 exit
 *   直接走调度器切走；nanosleep（v0.0.0.1）把用户帧留在 uctx 里
 *   blocked，醒来由 sched() 从 uctx iret 回 ring3。
 *   SHADOW 影子栈在 0.0.1 / 0.1 补。
 * ════════════════════════════════════════════════════════════════════════ */

#include "abi/usercall_abi.h"          // 唯一契约：class / nr / errno / mmap 常量
#include "arch/x86_64/abi/pt_regs.h"   // x64_standard_context_v2

/* user_abi_cpp_enter（int 227 的 C 侧）调这里。
 * 返回值同时会写回 frame->rax；exit 永不返回（调度走）。 */
extern "C" int64_t user_syscall_dispatch(x64_standard_context_v2* frame);

/* class 1 SHADOW 入口门（M3.0 只放 write）。
 * 返回 false = 不走影子，调用方继续走旧 user_syscall_dispatch；
 * 返回 true  = 已接管，永不返回（切到 priv_stack 影子上下文）。 */
extern "C" bool user_syscall_shadow_try(x64_standard_context_v2* frame);
