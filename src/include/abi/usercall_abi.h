#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * abi/usercall_abi.h — SparrowOS usercall ABI 契约（v0.0.0）
 *
 * 这是**内核与用户空间之间唯一的 ABI 头**：
 *   · 内核侧：src/user/syscall.cpp / src/include/user/syscall.h 只从本文件取常量；
 *   · 用户侧：sparrowOS_user_space/ 的 runtime 只从本文件取常量；
 *   · 本文件必须保持 freestanding-safe：只依赖 <stdint.h>，不引任何内核头。
 *
 * 任何调用号 / class / errno / mmap 常量 / 结构体布局的变化，都先改本文件，
 * 再同步两端；版本语义见 Docs/SparrowOS_user_call/uabi_versioning_draft.md。
 *
 * rax 编码（int 227 入口）：
 *     bits[63:62] = class
 *     bits[61:0]  = nr
 * 参数：SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9；返回：rax（非负 / -errno）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

/* ── rax 编码 ── */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_SHIFT = 62;
inline constexpr uint64_t SPARROW_SYSCALL_NR_MASK     = (1ull << 62) - 1;

inline constexpr uint64_t sparrow_syscall_class(uint64_t rax)
{
    return rax >> SPARROW_SYSCALL_CLASS_SHIFT;
}
inline constexpr uint64_t sparrow_syscall_nr(uint64_t rax)
{
    return rax & SPARROW_SYSCALL_NR_MASK;
}
inline constexpr uint64_t sparrow_syscall_enc(uint64_t cls, uint64_t nr)
{
    return (cls << SPARROW_SYSCALL_CLASS_SHIFT) | (nr & SPARROW_SYSCALL_NR_MASK);
}

/* ── class 取值（direct_syscall_abi_draft.md §1.1）── */
inline constexpr uint64_t SPARROW_SC_FAST   = 0;   // 特权上下文有界快路径
inline constexpr uint64_t SPARROW_SC_SHADOW = 1;   // 特权影子上下文（v0.0.0 暂不切）
inline constexpr uint64_t SPARROW_SC_BLOCK  = 2;   // 直接调度器操作（exit / yield / sleep）
inline constexpr uint64_t SPARROW_SC_RSVD   = 3;   // 保留 → -ENOSYS

/* ── v0.0.0 调用号（已实现；编号沿用 Linux x86_64）── */
inline constexpr uint64_t SPARROW_NR_MMAP   = 9;    // class 1 SHADOW
inline constexpr uint64_t SPARROW_NR_MUNMAP = 11;   // class 1 SHADOW
inline constexpr uint64_t SPARROW_NR_EXIT   = 60;   // class 2 BLOCK

/* ── errno（照抄 asm-generic/errno-base.h + errno.h）── */
inline constexpr int64_t EINVAL_V      = 22;
inline constexpr int64_t ENOMEM_V      = 12;
inline constexpr int64_t EOPNOTSUPP_V  = 95;
inline constexpr int64_t ENOSYS_V      = 38;

/* ── mmap 用户态常量（Linux 值）── */
inline constexpr uint64_t USER_PROT_NONE  = 0x0;
inline constexpr uint64_t USER_PROT_READ  = 0x1;
inline constexpr uint64_t USER_PROT_WRITE = 0x2;
inline constexpr uint64_t USER_PROT_EXEC  = 0x4;

inline constexpr uint64_t USER_MAP_SHARED    = 0x01;
inline constexpr uint64_t USER_MAP_PRIVATE   = 0x02;
inline constexpr uint64_t USER_MAP_FIXED     = 0x10;
inline constexpr uint64_t USER_MAP_ANONYMOUS = 0x20;

/* ── 基本页大小（v0.0.0 只用 4K）── */
inline constexpr uint64_t SPARROW_PAGE_SIZE = 4096ULL;
inline constexpr uint64_t SPARROW_PAGE_MASK = SPARROW_PAGE_SIZE - 1;

/* ── 编码后的入口 rax（用户 shim 直接用）── */
inline constexpr uint64_t SPARROW_RAX_MMAP =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_MMAP);
inline constexpr uint64_t SPARROW_RAX_MUNMAP =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_MUNMAP);
inline constexpr uint64_t SPARROW_RAX_EXIT =
    sparrow_syscall_enc(SPARROW_SC_BLOCK, SPARROW_NR_EXIT);
