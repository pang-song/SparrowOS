#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_assert.h — 0.1 断言/失败诊断
 *
 * u_abort() 先向 fd2 写诊断再由 ud2 留下 #UD 现场（设计方 2026-12-17 拍板，
 * 不直接 u_exit(134)）；u_assert_fail 打印 expr/file/line 后同样 ud2。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_printf.h"

#ifdef __cplusplus
extern "C" {
#endif

[[noreturn]] void u_abort(void);
[[noreturn]] void u_assert_fail(const char* expr, const char* file, int line);

/* 兼容设计方原文缩写（uassert / uabort）。 */
[[noreturn]] static inline void uabort(void) { u_abort(); }

#ifdef __cplusplus
}
#endif

#define uassert(cond)                                                       \
    ((cond) ? (void)0 : u_assert_fail(#cond, __FILE__, __LINE__))

#define u_assert(cond) uassert(cond)

/* 失败诊断并裸退出（对齐既有 app 的 FAIL_STAGE 形态）。 */
#define UFAIL(code, fmt, ...)                                               \
    do {                                                                    \
        ueprintf(fmt "\n", ##__VA_ARGS__);                                  \
        user_exit(code);                                                    \
    } while (0)
