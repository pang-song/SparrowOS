/*
 * userland/0.1/runtime/assert.cpp —— 0.1 断言/abort 诊断
 *
 * 设计方 2026-12-17 拍板：u_abort 先写 fd2 诊断，再执行 ud2 留 #UD 现场；
 * 不直接 u_exit(134)。u_assert_fail 打印断言表达式/文件/行号后同路径。
 */

#include "user_assert.h"
#include "user_runtime.h"

extern "C" [[noreturn]] void u_abort(void)
{
    (void)uwrite_all(2, "u_abort\n", 8);
    asm volatile("ud2" ::: "memory");
    __builtin_unreachable();
}

extern "C" [[noreturn]] void u_assert_fail(const char* expr, const char* file,
                                           int line)
{
    ueprintf("uassert failed: %s (%s:%d)\n", expr, file, line);
    asm volatile("ud2" ::: "memory");
    __builtin_unreachable();
}
