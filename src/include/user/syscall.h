#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/syscall.h — 内核侧 int 227 直接系统调用入口（ABI 常量见 abi/usercall_abi.h）
 *
 * 依据（draft，非契约）：
 *   Docs/SparrowOS_user_call/direct_syscall_abi_draft.md
 *   Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md
 *   Docs/SparrowOS_user_call/v0.0.0_implementation_plan_draft.md §WP3
 *
 * 参数寄存器走 SysV 六参数：rdi / rsi / rdx / rcx / r8 / r9。
 * 返回写回 frame->rax：成功 = 非负；失败 = -errno。
 *
 * int 227 从 TSS.rsp0 进入，IF=0。统一入口 user_abi_cpp_enter_v2 按私有
 * rodata 调用类型表分流：
 *   · class 0 FAST   → 传 rsp0 帧，当前特权上下文直通返回；
 *   · class 1 SHADOW → 保存 uctx 后切 priv_stack（IF=1）跑影子业务体（wrapper 传 nullptr）；
 *   · class 2 BLOCK  → 同 FAST 传 rsp0 帧；快路径直返，慢路径由 wrapper 保存现场并切走。
 * ════════════════════════════════════════════════════════════════════════ */

#include "abi/usercall_abi.h"          // 唯一契约：class / nr / errno / mmap 常量
#include "arch/x86_64/abi/pt_regs.h"   // x64_standard_context_v2

/* int 227 的唯一 C 侧入口：asm 软中断桩把用户标准帧交给它。 */
extern "C" void user_abi_cpp_enter_v2(x64_standard_context_v2 *frame);
