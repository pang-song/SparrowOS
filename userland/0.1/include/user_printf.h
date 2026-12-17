#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_printf.h — 0.1 格式化输出轮子
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §3。
 *   · 不分配、不依赖 libc/stdarg 头：va_list 用 GCC 内建；
 *   · usnprintf/uvsnprintf 采用 C99 snprintf 语义（返回本应写入长度）；
 *   · ufprintf/uvfprintf 用栈上分块缓冲写 fd，短写由 uwrite_all 补齐；
 *   · 支持整数/字符串/指针/宽度/精度/flags 与单/双精度 %f/%e/%g
 *     （NaN/Inf、-0.0、舍入、#、+、空格、0、- 与 * 宽度/精度）；
 *   · 不做 %n、locale、宽字符、%a/%A。
 * ──────────────────────────────────────────────────────────────────────── */

typedef __builtin_va_list u_va_list;

#define u_va_start(ap, last) __builtin_va_start(ap, last)
#define u_va_end(ap)         __builtin_va_end(ap)
#define u_va_arg(ap, type)   __builtin_va_arg(ap, type)

#ifdef __cplusplus
extern "C" {
#endif

/* 循环 write 直到写完或遇真错误；返回写入总字节数，或负 errno。 */
long uwrite_all(int fd, const void* buf, unsigned long n);

/* C99 snprintf 语义：cap==0 或 buf==NULL 时只计数；cap>0 时总是 NUL 结尾。
 * 返回值是本应写入的字节数（不含 NUL，可大于 cap）。 */
int usnprintf(char* buf, unsigned long cap, const char* fmt, ...);
int uvsnprintf(char* buf, unsigned long cap, const char* fmt, u_va_list ap);

/* 格式化并写到 fd（栈上 256 B 分块 flush，不分配）。
 * 成功返回写入字节数，失败返回负 errno。 */
int ufprintf(int fd, const char* fmt, ...);
int uvfprintf(int fd, const char* fmt, u_va_list ap);
int uprintf(const char* fmt, ...);        /* fd 1 */
int ueprintf(const char* fmt, ...);       /* fd 2 */

/* 无格式短输出（不隐式加缓冲）；uputs 写 s 和 '\n' 到 fd1。 */
int uputs(const char* s);
int ufputs(int fd, const char* s);

#ifdef __cplusplus
}
#endif
