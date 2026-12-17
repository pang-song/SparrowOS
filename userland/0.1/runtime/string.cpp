/*
 * userland/0.1/runtime/string.cpp —— 0.1 内存/字符串原语（GPR 版）
 *
 * W1 先从 0.0 runtime.cpp 迁入 memcpy/memset/memmove/memcmp，保证 0.1 自建
 * runtime 不再引用 0.0；W3 在同一实现单元里补齐 user_string.h 声明的 str*。
 * DF 契约：入口/出口 DF=0；memmove 反向路径 std; rep movsb; cld。
 */

#include "user_runtime.h"

using u8 = unsigned char;
using u64 = unsigned long;

/* ------------------------------------------------------------------ */
/* 1. 内存原语（GPR only）                                             */
/* ------------------------------------------------------------------ */
extern "C" void* memcpy(void* dst, const void* src, u64 n)
{
    void* ret = dst;
    /* DF 契约：用户态入口 RFLAGS.DF=0；这里显式 cld 保证不依赖上一手。 */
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

    u64 d = (u64)dst;
    u64 s = (u64)src;

    /* 不重叠 / 目标在源之前：正着拷。 */
    if (d < s || d >= s + n)
        return memcpy(dst, src, n);

    /* 重叠且目标在后：从尾往头拷，DF=1 窗口内完成后立刻 cld。 */
    u8* dp = (u8*)dst + n;
    const u8* sp = (const u8*)src + n;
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
    while (n-- != 0)
    {
        if (*p != *q)
            return (int)*p - (int)*q;
        ++p;
        ++q;
    }
    return 0;
}
