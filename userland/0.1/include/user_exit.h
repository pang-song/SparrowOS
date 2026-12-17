#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_exit.h — 0.1 退出双轨与析构注册 API
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §4
 * （2026-12-17 设计方拍板，§8-2）。
 *   · 裸 user_exit/user_exit_group（user_runtime.h）语义不变：直接 syscall，
 *     不跑任何析构/atexit，对齐 Linux _exit；
 *   · u_exit/u_exit_group 是正经退出：先 __cxa_finalize(NULL)（atexit 与
 *     C++ 全局对象析构，LIFO），再 .fini_array 逆序，最后裸 syscall；
 *   · __cxa_atexit/atexit 注册进固定容量静态 BSS 表（不依赖全局构造/堆）；
 *     表满返回非 0；atexit 返回 0 成功、非 0 失败；
 *   · __cxa_finalize(dso) 按 (dso==NULL || entry.dso==dso) 从新到旧执行，
 *     执行前先标记失效，保证重复调用不重复跑已执行项。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        /* 裸 user_exit / user_exit_group 声明 */

#ifdef __cplusplus
extern "C" {
#endif

/* 正经析构退出：__cxa_finalize(NULL) -> .fini_array 逆序 -> user_exit。
 * 析构只在主线程正常返回 / 主线程调用 u_exit 时跑一次；永不返回。 */
[[noreturn]] void u_exit(int status);

/* 同上，但最终调 user_exit_group（组终止）。 */
[[noreturn]] void u_exit_group(int status);

/* 固定容量静态 BSS 注册表：成功返回 0，表满/参数非法返回非 0。 */
int __cxa_atexit(void (*fn)(void*), void* arg, void* dso);
int atexit(void (*fn)(void));

/* dso==NULL 跑全部；非 NULL 只跑匹配 dso 的项。LIFO，已执行项不重复。 */
void __cxa_finalize(void* dso);

#ifdef __cplusplus
}
#endif
