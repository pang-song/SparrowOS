#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_thread.h — 0.1 世代线程创建用户侧 shim 声明
 *
 * 为什么单开一个头而不是改 userland/0.0/include/user_runtime.h：
 *   0.0 的 runtime/ABI 层按世代纪律「一个字节都不改」，thread_spawn（nr
 *   0x1020）只属于 0.1。
 *
 * ABI 结构 / 调用号 / class 编码 / 打开标志全部来自内核契约头
 * abi/usercall_abi.h（构建时 -I<repo>/src/include），这里不手抄数值。
 * 结构体布局与 reserved 必须按 ABI 头为准，本次内核侧并行实现。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        // 包含 0.1 自有 user_runtime.h（常量来自 abi/usercall_abi.h）

/* sparrow_thread_spawn（class 1 SHADOW，nr 0x1020）：
 *   ctx  = 指向用户态 const struct sparrow_thread_ctx（内核只读拷贝，176 B）；
 *          ctx.cpu_mask：创建期 CPU 亲和掩码（位 i = 允许 CPU i；0 = 不限制，
 *          不继承 leader 掩码；高位出 online 核 → 返回 -EINVAL）。
 *   flags= 0 / SPARROW_SPAWN_DETACHED(0x1) / SPARROW_SPAWN_IMMEDIATE(0x2)。
 * 返回：新线程 tid（>0）/ -errno（内部错误 / 参数坏）。
 * 入口 rflags 恒为 0x202；rsp/rip 必须落在已映射的用户区。 */
extern "C" long user_thread_spawn(const struct sparrow_thread_ctx* ctx,
                                   unsigned long flags);
