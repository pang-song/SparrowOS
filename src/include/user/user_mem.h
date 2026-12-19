#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/user_mem.h — 内核态安全访问用户内存（0.1 第一版）
 *
 * 依据：Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §7。
 * 第一个用户是 arch_prctl 的 ARCH_GET_FS / ARCH_GET_GS（写一个 u64 到
 * 用户指针）；user_read_span 为后续 write 类调用预留，同一套实现。
 *
 * 边界（2026-12-14 设计方拍板 P1 起）：
 *   · read_span / write_span 在 PTE 缺失时**同步补页**（ummu_ensure_page，
 *     复用 #PF 的 chunk_load_or_found → ummu_chunk_map），补成后重试一次
 *     walk；真·未映射 VA / 不可缺页 VMA / 写只读页 / 分配失败 → -EFAULT。
 *   · read_u64 / write_u64 保持 **strict**：只碰已驻留页，不补页。它们服务
 *     于 futex 读取、clear_child_tid 退出写等不可分配上下文。
 *   · 不认 2 MiB / 1 GiB 叶子（当前用户映射不用大页；遇到 → -EFAULT）。
 *   · 写：要求 PTE 同时 present + user(US) + writable(RW)；
 *     读：要求 present + user。权限以**页表**为准（mprotect 已改 PTE），
 *     缺页时另看 VMA prot（写只读 VMA 不补页）。
 *   · 并发：补页用 vm 读锁内快照 + host pin + 回锁校验（见 ummu/ensure.h）；
 *     不在此处另加锁，也不持有调用方锁。
 *
 * 返回值：0 成功；-EFAULT 失败（参数空/非法 VA/越界/权限/补页失败/用户内存
 * 不可访问，统一归并 -EFAULT，诊断细节由调用点日志记录）。
 * 失败副作用：只读方向不修改用户内存；读写 span 在逐页处理中途失败时，
 * 之前已完成的页可能已写出/已补页（调用方须按部分完成处理）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct process;

namespace user_mem {

/* 向用户 VA 写一个 8 字节值（strict，不补页）。
 * 返回：0 成功；-EFAULT 失败（参数空/地址越界/未对齐或跨页/PTE 非
 * present+user+writable）。失败无副作用（不写目标）。 */
int write_u64(process* p, uint64_t user_va, uint64_t value);

/* 从用户 VA 读一个对齐 8 字节值（单次原子 load，供 futex 的 expected 比较）。
 * 返回：0 成功并写 *kdst；-EFAULT 失败（参数空/地址越界/未对齐或跨页/
 * PTE 非 present+user）。失败无副作用。 */
int read_u64(process* p, uint64_t user_va, uint64_t* kdst);

/* 从用户 VA 连续拷 n 字节到内核缓冲 kdst（逐页；PTE 缺失时同步补页一次）。
 * 返回：0 成功；-EFAULT 失败（参数/范围非法、不可读、补页失败）。
 * 失败副作用：kdst 中已完成的部分页可能已被写入；不修改用户内存。 */
int read_span(process* p, uint64_t user_va, void* kdst, uint64_t n);

/* 从内核缓冲 ksrc 连续写 n 字节到用户 VA（逐页；PTE 缺失时同步补页一次，
 * 写只读 VMA 不补）。镜像 read_span：整块 n 一次调用，内部按 4 KiB 页拆；
 * `n == 0` 也返回 -EFAULT（与 read_span 同口径 —— 空长度不是「写成功」，
 * 调用方自己短路）。
 * 返回：0 成功；-EFAULT 失败（参数/范围非法、不可写、补页失败）。
 * 失败副作用：已完成的部分页可能已写入用户内存（含补页副作用）。 */
int write_span(process* p, uint64_t user_va, const void* ksrc, uint64_t n);

}  // namespace user_mem
