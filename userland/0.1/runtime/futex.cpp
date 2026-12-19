/*
 * userland/0.1/runtime/futex.cpp —— futex WAIT / WAKE 的裸系统调用 shim（0.1）
 *
 * 与 thread_spawn.cpp / 0.0 runtime.cpp 的 syscall6 同口径：int $227，
 * 参数走 SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9，rax 进 rax 出。
 * 调用号来自 abi/usercall_abi.h（rax 为纯 nr，类型由 rodata 调用类型表绑定）：
 *   SPARROW_NR_FUTEX_WAIT（nr 0x1002 → class BLOCK）
 *   SPARROW_NR_FUTEX_WAKE（nr 0x1003 → class SHADOW）
 *
 * 本文件只做寄存器搬运，不做对齐校验 / errno 解释——那些是内核与调用方的
 * 责任（futex_0_1_draft.md §1）。
 */

#include "user_futex.h"

using u64 = unsigned long;

extern "C" long user_futex_wait(unsigned long uaddr, unsigned long expected,
                                unsigned long wake_off_us)
{
    register u64 r_rax asm("rax") = (u64)SPARROW_NR_FUTEX_WAIT;
    register u64 r_rdi asm("rdi") = (u64)uaddr;
    register u64 r_rsi asm("rsi") = (u64)expected;
    register u64 r_rdx asm("rdx") = (u64)wake_off_us;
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

extern "C" long user_futex_wake(unsigned long uaddr, unsigned long n)
{
    register u64 r_rax asm("rax") = (u64)SPARROW_NR_FUTEX_WAKE;
    register u64 r_rdi asm("rdi") = (u64)uaddr;
    register u64 r_rsi asm("rsi") = (u64)n;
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
