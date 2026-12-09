#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_tls.h — 0.1 世代 TLS 相关用户侧 shim 声明
 *
 * 为什么单开一个头而不是改 userland/0.0/include/user_runtime.h：
 *   0.0 的 runtime/ABI 层按世代纪律「一个字节都不改」（roadmap §3 末段），
 *   0.1 新增的 arch_prctl shim 只属于 0.1。
 *
 * ABI 常量仍来自内核契约头 abi/usercall_abi.h（构建时 -I<repo>/src/include），
 * 不在这里手抄数值。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        // 复用 user_exit / user_nanosleep 声明

/* arch_prctl：rdi=code，rsi=arg；返回 0 / -errno。 */
extern "C" long user_arch_prctl(unsigned long code, unsigned long arg);

inline constexpr unsigned long USER_ARCH_SET_GS = SPARROW_ARCH_SET_GS;
inline constexpr unsigned long USER_ARCH_SET_FS = SPARROW_ARCH_SET_FS;
inline constexpr unsigned long USER_ARCH_GET_FS = SPARROW_ARCH_GET_FS;
inline constexpr unsigned long USER_ARCH_GET_GS = SPARROW_ARCH_GET_GS;
