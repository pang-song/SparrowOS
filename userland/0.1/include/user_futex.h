#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_futex.h — futex 0.1（WAIT / WAKE）用户侧 shim
 *
 * 与 user_thread.h 同一世代纪律：0.0 的 runtime/ABI 层冻结，futex 只属于
 * 0.1（Docs/SparrowOS_user_call/futex_0_1_draft.md §1）。
 *
 * 调用号不在本文件手抄，来自内核契约头 abi/usercall_abi.h（rax 只传纯 nr，
 * 调用类型由 rodata 调用类型表按 nr 绑定）：
 *   futex_wait = nr 0x1002（SPARROW_NR_FUTEX_WAIT → class BLOCK）
 *   futex_wake = nr 0x1003（SPARROW_NR_FUTEX_WAKE → class SHADOW）
 *
 * 字宽契约：SparrowOS 原生 64 位 futex 字，uaddr 必须 8 字节对齐；expected
 * 按 u64 全宽比较。wake_off_us 是相对微秒偏移，0 = 无限阻塞。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        // 包含 0.1 自有 ABI 头（常量来自 abi/usercall_abi.h）

extern "C" {

/* futex_wait（class 2 BLOCK，nr 0x1002）：
 *   uaddr       = 用户 futex 字地址（u64，必须 8 字节对齐）
 *   expected    = 期望值，锁内与 *uaddr 比较
 *   wake_off_us = 相对微秒超时；0 = 无限阻塞
 * 返回：0 = 被唤醒 / -EAGAIN = 谓词不符未睡 / -ETIMEDOUT = 超时 /
 *       -EFAULT = 用户页不可读 / -EINVAL = 对齐或参数非法。 */
long user_futex_wait(unsigned long uaddr, unsigned long expected,
                     unsigned long wake_off_us);

/* futex_wake（class 1 SHADOW，nr 0x1003）：
 *   uaddr = 用户 futex 字地址（u64）
 *   n     = 最多唤醒 n 个同键等待者；~0ull = 全部
 * 返回：实际唤醒数（>= 0）。不修改用户字。 */
long user_futex_wake(unsigned long uaddr, unsigned long n);

}  /* extern "C" */
