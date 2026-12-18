// wheels_bench_variants.cpp — wheels_host_test 的 C 原语对照组
//
// 同一个 TU 编译三次，用 VBENCH_SUFFIX 生成不同符号：
//   -O0 -fno-builtin  → *_o0    纯逐字节循环（原语基准）
//   -O2 -fno-builtin  → *_o2    允许优化但禁止折叠成库函数
//   -O2               → *_o2b   允许 GCC 把循环识别成 memcpy/memmove/memset
//
// 注意：*_o2b 折叠后调用的 mem* 符号在本测试 binary 里由 wheels.asm 提供
// （可执行文件符号优先），不是 glibc；glibc 的坐标由主测试 dlsym 单独给出。

#include <stddef.h>
#include <stdint.h>

#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define FN(name) CAT(name, VBENCH_SUFFIX)

extern "C" void* FN(bench_memcpy)(void* d, const void* s, size_t n)
{
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    for (size_t i = 0; i < n; ++i) dp[i] = sp[i];
    return d;
}

extern "C" void* FN(bench_memmove)(void* d, const void* s, size_t n)
{
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    if (dp <= sp) {
        for (size_t i = 0; i < n; ++i) dp[i] = sp[i];
    } else {
        for (size_t i = n; i > 0; --i) dp[i - 1] = sp[i - 1];
    }
    return d;
}

extern "C" void* FN(bench_memset)(void* p, int c, size_t n)
{
    unsigned char* dp = (unsigned char*)p;
    for (size_t i = 0; i < n; ++i) dp[i] = (unsigned char)c;
    return p;
}

extern "C" int FN(bench_memcmp)(const void* a, const void* b, size_t n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
