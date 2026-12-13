#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/user_mem.h — 内核态安全访问用户内存（0.1 第一版）
 *
 * 依据：Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §7。
 * 第一个用户是 arch_prctl 的 ARCH_GET_FS / ARCH_GET_GS（写一个 u64 到
 * 用户指针）；user_read_span 为后续 write 类调用预留，同一套实现。
 *
 * 边界（第一版，写死在这里，别在调用点猜）：
 *   · 只认**当前已经驻留**的用户 4 KiB 页：PTE 不存在 → -EFAULT，不在这里
 *     触发缺页/懒分配。调用方要写新页，先让用户态自己碰一下。
 *   · 不认 2 MiB / 1 GiB 叶子（当前用户映射不用大页；遇到 → -EFAULT）。
 *   · 写：要求 PTE 同时 present + user(US) + writable(RW)；
 *     读：要求 present + user。权限以**页表**为准（mprotect 已改 PTE），
 *     不再叠加 VMA 判断。
 *   · 单次 u64 写不允许跨页（offset 0xFF8 以内）；跨页拆分留给正式 copy_to_user。
 *   · 检查与拷贝之间不加锁：v0.0.x 单用户线程；多线程化时必须补 VMA/页表
 *     锁或改用原子 pin 语义。
 *
 * 返回值：KURD（module_code = USER_KERNEL_ABI，event = COPY，reason = errno）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t

struct process;

namespace user_mem {

/* 向用户 VA 写一个 8 字节值。成功 = result SUCCESS；失败 = reason EFAULT。 */
KURD_t write_u64(process* p, uint64_t user_va, uint64_t value);

/* 从用户 VA 读一个对齐 8 字节值（单次原子 load，供 futex 的 expected 比较）。
 * 成功 = result SUCCESS；失败 = reason EFAULT。 */
KURD_t read_u64(process* p, uint64_t user_va, uint64_t* kdst);

/* 从用户 VA 连续拷 n 字节到内核缓冲 kdst（逐页校验 present + user）。 */
KURD_t read_span(process* p, uint64_t user_va, void* kdst, uint64_t n);

/* 从内核缓冲 ksrc 连续写 n 字节到用户 VA（逐页校验 present + US + RW）。
 * 镜像 read_span：整块 n 一次调用，内部按 4 KiB 页拆；`n == 0` 也返回
 * EFAULT（与 read_span 同口径 —— 空长度不是「写成功」，调用方自己短路）。 */
KURD_t write_span(process* p, uint64_t user_va, const void* ksrc, uint64_t n);

}  // namespace user_mem
