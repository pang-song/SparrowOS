/*
 * userland/0.1/runtime/string.cpp —— 0.1 内存/字符串原语（GPR 版）
 *
 * W1 迁入 memcpy/memset/memmove/memcmp；W3 补齐 user_string.h 声明的
 * memchr、全部 str*、strtol/qsort/bsearch。语义贴 Linux/POSIX，不依赖 libc。
 * DF 契约：入口/出口 DF=0；memmove 反向路径 std; rep movsb; cld。
 */

#include "user_string.h"
#include "user_runtime.h"
#include "user_errno.h"

using u8 = unsigned char;
using u64 = unsigned long;
using i64 = long;
using u128 = __uint128_t;

/* 防止 -O2 把逐字节循环识别成对自身的调用。 */
#define NO_LOOP_DIST __attribute__((optimize("no-tree-loop-distribute-patterns")))

/* ------------------------------------------------------------------ */
/* 内存原语                                                           */
/* ------------------------------------------------------------------ */
extern "C" void* memcpy(void* dst, const void* src, u64 n)
{
    void* ret = dst;
    asm volatile("cld; rep movsb"
                 : "+D"(dst), "+S"(src), "+c"(n)
                 :
                 : "memory");
    return ret;
}

extern "C" void* memset(void* dst, int c, u64 n)
{
    void* ret = dst;
    asm volatile("cld; rep stosb"
                 : "+D"(dst), "+c"(n)
                 : "a"(c)
                 : "memory");
    return ret;
}

extern "C" void* memmove(void* dst, const void* src, u64 n)
{
    if (dst == src || n == 0)
        return dst;

    const u64 d = (u64)dst;
    const u64 s = (u64)src;

    if (d < s || d >= s + n)
        return memcpy(dst, src, n);

    /* DF=1 的 rep movsb 先搬 [rsi] 到 [rdi] 再递减，故从末字节起。 */
    u8* dp = (u8*)dst + n - 1;
    const u8* sp = (const u8*)src + n - 1;
    asm volatile("std; rep movsb; cld"
                 : "+D"(dp), "+S"(sp), "+c"(n)
                 :
                 : "memory");
    return dst;
}

extern "C" int memcmp(const void* a, const void* b, u64 n)
{
    const u8* p = (const u8*)a;
    const u8* q = (const u8*)b;
    for (u64 i = 0; i < n; ++i) {
        if (p[i] != q[i])
            return (int)p[i] - (int)q[i];
    }
    return 0;
}

extern "C" void* memchr(const void* s, int c, u64 n)
{
    const u8* p = (const u8*)s;
    const u8 cc = (u8)c;
    for (u64 i = 0; i < n; ++i) {
        if (p[i] == cc)
            return (void*)(p + i);
    }
    return nullptr;
}

/* ------------------------------------------------------------------ */
/* 字符串原语                                                         */
/* ------------------------------------------------------------------ */
extern "C" NO_LOOP_DIST u64 strlen(const char* s)
{
    u64 n = 0;
    while (s[n] != '\0')
        ++n;
    return n;
}

extern "C" NO_LOOP_DIST u64 strnlen(const char* s, u64 max)
{
    u64 n = 0;
    while (n < max && s[n] != '\0')
        ++n;
    return n;
}

extern "C" int strcmp(const char* a, const char* b)
{
    const u8* p = (const u8*)a;
    const u8* q = (const u8*)b;
    for (;;) {
        if (*p != *q)
            return (int)*p - (int)*q;
        if (*p == 0)
            return 0;
        ++p;
        ++q;
    }
}

extern "C" int strncmp(const char* a, const char* b, u64 n)
{
    const u8* p = (const u8*)a;
    const u8* q = (const u8*)b;
    for (u64 i = 0; i < n; ++i) {
        if (p[i] != q[i])
            return (int)p[i] - (int)q[i];
        if (p[i] == 0)
            return 0;
    }
    return 0;
}

extern "C" char* strcpy(char* dst, const char* src)
{
    char* ret = dst;
    while ((*dst++ = *src++) != '\0')
        ;
    return ret;
}

extern "C" char* strncpy(char* dst, const char* src, u64 n)
{
    u64 i = 0;
    for (; i < n && src[i] != '\0'; ++i)
        dst[i] = src[i];
    for (; i < n; ++i)
        dst[i] = '\0';
    return dst;
}

extern "C" char* strcat(char* dst, const char* src)
{
    char* ret = dst;
    while (*dst != '\0')
        ++dst;
    while ((*dst++ = *src++) != '\0')
        ;
    return ret;
}

extern "C" char* strncat(char* dst, const char* src, u64 n)
{
    char* ret = dst;
    while (*dst != '\0')
        ++dst;
    u64 i = 0;
    for (; i < n && src[i] != '\0'; ++i)
        dst[i] = src[i];
    dst[i] = '\0';
    return ret;
}

extern "C" char* strchr(const char* s, int c)
{
    const char cc = (char)c;
    for (;;) {
        if (*s == cc)
            return (char*)s;
        if (*s == '\0')
            return nullptr;
        ++s;
    }
}

extern "C" char* strrchr(const char* s, int c)
{
    const char cc = (char)c;
    const char* last = nullptr;
    for (;;) {
        if (*s == cc)
            last = s;
        if (*s == '\0')
            return (char*)last;
        ++s;
    }
}

extern "C" char* strstr(const char* haystack, const char* needle)
{
    if (*needle == '\0')
        return (char*)haystack;
    for (; *haystack != '\0'; ++haystack) {
        const char* h = haystack;
        const char* n = needle;
        while (*h != '\0' && *n != '\0' && *h == *n) {
            ++h;
            ++n;
        }
        if (*n == '\0')
            return (char*)haystack;
    }
    return nullptr;
}

extern "C" u64 strspn(const char* s, const char* accept)
{
    u64 n = 0;
    while (s[n] != '\0') {
        bool found = false;
        for (const char* a = accept; *a != '\0'; ++a) {
            if (*a == s[n]) {
                found = true;
                break;
            }
        }
        if (!found)
            break;
        ++n;
    }
    return n;
}

extern "C" u64 strcspn(const char* s, const char* reject)
{
    u64 n = 0;
    while (s[n] != '\0') {
        for (const char* r = reject; *r != '\0'; ++r) {
            if (*r == s[n])
                return n;
        }
        ++n;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* 数值转换                                                           */
/* ------------------------------------------------------------------ */
namespace {

bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' ||
           c == '\r';
}

int digit_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 10;
    return 99;
}

/* 返回 0/1(=down)/2(=up) 溢出状态；限制到 u128 便于检测。 */
constexpr u128 kLlMax = (u128)0x7fffffffffffffffULL;
constexpr u128 kUllMax = (u128)0xffffffffffffffffULL;

u128 parse_unsigned(const char* p, char** endptr, int base, bool* neg_out,
                    int* overflow_out, bool* any_out)
{
    *neg_out = false;
    *overflow_out = 0;
    *any_out = false;

    while (is_space(*p))
        ++p;
    if (*p == '+') {
        ++p;
    } else if (*p == '-') {
        *neg_out = true;
        ++p;
    }

    if (base < 0 || base == 1 || base > 36) {
        if (endptr != nullptr)
            *endptr = (char*)p;
        return 0;
    }
    if (base == 0) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && digit_val(p[2]) < 16) {
            base = 16;
            p += 2;
        } else if (p[0] == '0') {
            base = 8;
        } else {
            base = 10;
        }
    } else if (base == 16 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
               digit_val(p[2]) < 16) {
        p += 2;
    }

    u128 acc = 0;
    const u128 limit = kLlMax; /* 统一按 signed long 上限判 strtol；调用方按需 */
    while (true) {
        const int d = digit_val(*p);
        if (d >= base)
            break;
        *any_out = true;
        if (acc > (kUllMax - (u128)d) / (u128)base) {
            *overflow_out = 1;
        } else {
            acc = acc * (u128)base + (u128)d;
            if (acc > limit && *overflow_out == 0)
                *overflow_out = 0; /* signed 判定留给调用方 */
        }
        ++p;
    }
    if (endptr != nullptr)
        *endptr = (char*)p;
    return acc;
}

}  // namespace

extern "C" long strtol(const char* nptr, char** endptr, int base)
{
    bool neg = false, any = false;
    int ov = 0;
    const u128 acc = parse_unsigned(nptr, endptr, base, &neg, &ov, &any);
    if (endptr != nullptr && !any)
        *endptr = (char*)nptr;
    if (!any)
        return 0;
    /* 正数上限 LONG_MAX，负数上限 |LONG_MIN| = LONG_MAX + 1。 */
    const u128 limit = neg ? (kLlMax + 1) : kLlMax;
    if (ov || acc > limit) {
        /* W5：溢出按 POSIX 置线程私有 errno=ERANGE，返回值保持夹边界。 */
        errno = ERANGE;
        return neg ? (-0x7fffffffffffffffL - 1) : 0x7fffffffffffffffL;
    }
    if (neg) {
        if (acc == kLlMax + 1)
            return -0x7fffffffffffffffL - 1;
        return -(long)acc;
    }
    return (long)acc;
}

extern "C" unsigned long strtoul(const char* nptr, char** endptr, int base)
{
    bool neg = false, any = false;
    int ov = 0;
    const u128 acc = parse_unsigned(nptr, endptr, base, &neg, &ov, &any);
    if (endptr != nullptr && !any)
        *endptr = (char*)nptr;
    if (!any)
        return 0;
    if (ov || acc > kUllMax) {
        errno = ERANGE;
        return ~0UL;
    }
    unsigned long v = (unsigned long)(unsigned long long)acc;
    if (neg)
        v = (unsigned long)(-(unsigned long long)v);
    return v;
}

extern "C" unsigned long long strtoull(const char* nptr, char** endptr,
                                       int base)
{
    bool neg = false, any = false;
    int ov = 0;
    const u128 acc = parse_unsigned(nptr, endptr, base, &neg, &ov, &any);
    if (endptr != nullptr && !any)
        *endptr = (char*)nptr;
    if (!any)
        return 0;
    if (ov || acc > kUllMax) {
        errno = ERANGE;
        return ~0ULL;
    }
    unsigned long long v = (unsigned long long)acc;
    if (neg)
        v = (unsigned long long)(-v);
    return v;
}

extern "C" int atoi(const char* nptr)
{
    return (int)strtol(nptr, nullptr, 10);
}

/* ------------------------------------------------------------------ */
/* qsort / bsearch                                                    */
/* ------------------------------------------------------------------ */
namespace {

void swap_bytes(u8* a, u8* b, u64 size)
{
    for (u64 i = 0; i < size; ++i) {
        const u8 t = a[i];
        a[i] = b[i];
        b[i] = t;
    }
}

void sift_down(u8* base, u64 start, u64 end, u64 size,
               int (*compar)(const void*, const void*))
{
    u64 root = start;
    while (2 * root + 1 <= end) {
        u64 child = 2 * root + 1;
        if (child + 1 <= end &&
            compar(base + child * size, base + (child + 1) * size) < 0)
            ++child;
        if (compar(base + root * size, base + child * size) < 0) {
            swap_bytes(base + root * size, base + child * size, size);
            root = child;
        } else {
            return;
        }
    }
}

}  // namespace

extern "C" void qsort(void* base, u64 nmemb, u64 size,
                      int (*compar)(const void*, const void*))
{
    if (nmemb < 2 || size == 0)
        return;
    u8* b = (u8*)base;
    /* 堆排序：原地、最坏 O(n log n)、无递归栈风险。 */
    if (nmemb > 2) {
        for (u64 start = nmemb / 2; start > 0; --start)
            sift_down(b, start - 1, nmemb - 1, size, compar);
    }
    for (u64 end = nmemb - 1; end > 0; --end) {
        swap_bytes(b, b + end * size, size);
        if (end > 1)
            sift_down(b, 0, end - 1, size, compar);
    }
}

extern "C" void* bsearch(const void* key, const void* base, u64 nmemb,
                         u64 size, int (*compar)(const void*, const void*))
{
    const u8* b = (const u8*)base;
    u64 lo = 0;
    u64 hi = nmemb;
    while (lo < hi) {
        const u64 mid = lo + (hi - lo) / 2;
        const int c = compar(key, b + mid * size);
        if (c == 0)
            return (void*)(b + mid * size);
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return nullptr;
}
