/*
 * userland/0.1/runtime/thread_spawn.cpp —— thread_spawn 的裸系统调用 shim（0.1）
 *
 * 与 userland/0.0/runtime/runtime.cpp 的 syscall6 同口径：int $227，
 * 参数走 SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9，rax 进 rax 出。
 * 只暴露 (ctx, flags) 两个实参；调用号 / class 编码来自
 * abi/usercall_abi.h 的 SPARROW_RAX_THREAD_SPAWN（class 1 SHADOW，nr 0x1020）。
 *
 * 为什么不在 userland/0.0 里加：0.0 的 runtime 是冻结世代，本调用属于 0.1
 * 的能力代（Docs/SparrowOS_user_call/spawn_thread_process_draft.md §2/§8.3）。
 *
 * 函数签名不变；sparrow_thread_ctx 随 ABI 头在末尾追加 cpu_mask（176 B），
 * 调用方用 `sparrow_thread_ctx ctx{};` 零初始化即自动覆盖新字段。
 */

#include "user_thread.h"

using u64 = unsigned long;

extern "C" long user_thread_spawn(const struct sparrow_thread_ctx* ctx,
                                   unsigned long flags)
{
    register u64 r_rax asm("rax") = (u64)SPARROW_RAX_THREAD_SPAWN;
    register u64 r_rdi asm("rdi") = (u64)ctx;
    register u64 r_rsi asm("rsi") = (u64)flags;
    register u64 r_rdx asm("rdx") = 0;
    register u64 r_rcx asm("rcx") = 0;
    register u64 r_r8  asm("r8")  = 0;
    register u64 r_r9  asm("r9")  = 0;

    asm volatile("int $227"
                 : "+r"(r_rax)
                 : "r"(r_rdi), "r"(r_rsi), "r"(r_rdx),
                   "r"(r_rcx), "r"(r_r8),  "r"(r_r9)
                 : "memory", "cc");
    return (long)r_rax;
}
