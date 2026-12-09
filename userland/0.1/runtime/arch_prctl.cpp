/*
 * userland/0.1/runtime/arch_prctl.cpp —— arch_prctl 的裸系统调用 shim（0.1）
 *
 * 与 0.0 runtime.cpp 的 syscall6 同口径：int $227，参数 SysV 六寄存器，
 * rax 进 rax 出。只暴露 (code, arg) 两个参数，class 用 FAST（0）——
 * 编码常量来自 abi/usercall_abi.h（SPARROW_RAX_ARCH_PRCTL）。
 *
 * 为什么不在 userland/0.0 里加：0.0 的 runtime 是冻结世代，0.1 的 TLS
 * 能力只属于 0.1（见 0.1/CMakeLists.txt 头注）。
 */

#include "user_tls.h"

using u64 = unsigned long;

extern "C" long user_arch_prctl(unsigned long code, unsigned long arg)
{
    register u64 r_rax asm("rax") = (u64)SPARROW_RAX_ARCH_PRCTL;
    register u64 r_rdi asm("rdi") = (u64)code;
    register u64 r_rsi asm("rsi") = (u64)arg;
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
