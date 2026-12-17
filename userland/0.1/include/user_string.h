#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_string.h — 0.1 字符串/内存原语轮子
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.1。
 * 语义贴 Linux/POSIX；freestanding 自实现，不依赖 libc。
 * mem* 与 str* 均以 extern "C" 导出（编译器内建调用也落到这里）。
 * ──────────────────────────────────────────────────────────────────────── */

#ifdef __cplusplus
extern "C" {
#endif

/* 内存原语（GPR 版；DF 契约：入口/出口 DF=0）。 */
void* memcpy(void* dst, const void* src, unsigned long n);
void* memmove(void* dst, const void* src, unsigned long n);
void* memset(void* dst, int c, unsigned long n);
int   memcmp(const void* a, const void* b, unsigned long n);
void* memchr(const void* s, int c, unsigned long n);

/* 字符串原语。 */
unsigned long strlen(const char* s);
unsigned long strnlen(const char* s, unsigned long max);
int   strcmp(const char* a, const char* b);
int   strncmp(const char* a, const char* b, unsigned long n);
char* strcpy(char* dst, const char* src);
char* strncpy(char* dst, const char* src, unsigned long n);
char* strcat(char* dst, const char* src);
char* strncat(char* dst, const char* src, unsigned long n);
char* strchr(const char* s, int c);
char* strrchr(const char* s, int c);
char* strstr(const char* haystack, const char* needle);
unsigned long strspn(const char* s, const char* accept);
unsigned long strcspn(const char* s, const char* reject);

/* 数值转换（base=0 自动识别 0x/0x 十六进制与 0 前缀八进制）；
 * base 非法/无数字时返回 0 并令 endptr=nptr。溢出夹到 LONG/ULONG 边界
 * （W5 起同时置线程私有 errno=ERANGE）。 */
long strtol(const char* nptr, char** endptr, int base);
unsigned long strtoul(const char* nptr, char** endptr, int base);
unsigned long long strtoull(const char* nptr, char** endptr, int base);
int atoi(const char* nptr);

/* 排序/二分查找（不分配；qsort 用原地堆排序，最坏 O(n log n)）。 */
void qsort(void* base, unsigned long nmemb, unsigned long size,
           int (*compar)(const void*, const void*));
void* bsearch(const void* key, const void* base, unsigned long nmemb,
              unsigned long size, int (*compar)(const void*, const void*));

#ifdef __cplusplus
}
#endif
