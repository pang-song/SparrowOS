/*
 * userland/0.1/apps/ufpu_nm/ufpu_nm.cpp —— 0.1.0 FPU 解禁主验收程序
 *
 * 目的（Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §3）：
 *   1. 首次 SSE/AVX2 指令触发一次 #NM（CR0.TS=1 → 内核懒分配 xstate 区 +
 *      XRSTOR + 清 TS），之后同任务不应再分配；
 *   2. 初始状态来自 boot 模板：MXCSR 默认 0x1F80、x87 CW 默认 0x037F；
 *   3. 跨 nanosleep 切出/切入（可能换核）后，held-in-ymm0 的累加器逐位不变
 *      —— 这条是 WP3「切出保存、切入恢复」的用户态判据。
 *
 * 为什么用内联汇编把值钉在 %ymm0 里：普通 C 变量会在函数调用前后被
 * 编译器重载到内存，测不到内核的 xstate 保存/恢复；只有让一个向量寄存器
 * 在整个「int $227」前后保持 live，才是真正测 XSAVES/XRSTOR。
 *
 * 纪律：freestanding、无 libc/STL/TLS/printf；只用 runtime 的 user_exit /
 * user_nanosleep / int 227 shim（UABI_SYS_NANOSLEEP，class 2 BLOCK）。
 *
 * 退出码：
 *   7 = 全部通过
 *   1 = 初始 MXCSR != 0x1F80
 *   2 = 初始 x87 CW != 0x037F
 *   3 = SSE 双精度点积结果错误
 *   4 = AVX2 单精度点积结果错误
 *   5 = nanosleep 返回非 0
 *   6 = %ymm0 累加器跨睡眠被破坏（xstate 未恢复 / 只恢复 xmm 未恢复 ymm）
 */

#include "user_runtime.h"

namespace {

/* AVX2 的 256 位向量类型：不引 <immintrin.h>，用 GCC vector extension，
 * -mavx2 下 vmulps/vaddps 会直接落成 ymm 指令（-O0 也不例外）。 */
using v8f = float  __attribute__((vector_size(32), aligned(32)));
using v4d = double __attribute__((vector_size(32), aligned(32)));

enum : int
{
    EXIT_OK      = 7,
    EXIT_MXCSR   = 1,
    EXIT_X87CW   = 2,
    EXIT_SSE     = 3,
    EXIT_AVX2    = 4,
    EXIT_SLEEP   = 5,
    EXIT_PERSIST = 6,
};

constexpr int           kRounds  = 4;
constexpr unsigned long kSleepNs = 5UL * 1000UL * 1000UL;   /* 5 ms */

/* 输入用**非 const** 静态数组：constexpr 会被编译器在 -O0 就折成常量，
 * vmulps 直接消失，测不到真实的 256 位浮点乘法。值刻意取可精确表示的
 * 小整数，点积结果可以逐位比较。 */
v8f g_a = { 1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f };
v8f g_b = { 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f };
constexpr float kAvx2Dot = 36.f;                     /* 1+2+...+8 */

constexpr double kDA[4] = { 0.5, 1.5, 2.5, 3.5 };
constexpr double kDB[4] = { 2.0, 2.0, 2.0, 2.0 };
constexpr double kSseDot = 16.0;                     /* (0.5+1.5+2.5+3.5)*2 */

/* 跨睡眠要保住的向量累加器（32 字节对齐，供 vmovaps 直接读写）。 */
v8f g_keep = { 1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f };

/* 非空 .bss：严格 ABI 自检拒绝 p_memsz == 0 的 RW PT_LOAD。 */
volatile unsigned long g_bss_probe[2];

}  /* namespace */

/* syscall 返回后从 %ymm0 落地的副本。
 * 必须是 extern "C" 的全局符号：asm 里按 RIP 相对地址直接写它，
 * 不用内存输出操作数——内存输出会让 GCC 选一个「它以为 asm 不会碰」的
 * 寄存器来存地址，而 %rdi 恰好被 int $227 的参数占用（实测踩过：
 * GCC 选 %rdi 存 out 地址，asm 又把 syscall nr 写进 %rdi，
 * 落地时 vmovaps 写到 0x8000000000000023，必死）。
 * 也不要用 [ret] 之外的非 early-clobber 输出：写 %rax 前输入可能已被分配到 %rax。 */
extern "C" {
v8f g_keep_seen;
}

namespace {

unsigned int read_mxcsr()
{
    unsigned int v;
    asm volatile("stmxcsr %0" : "=m"(v));
    return v;
}

unsigned int read_x87cw()
{
    unsigned short cw;
    asm volatile("fnstcw %0" : "=m"(cw));
    return cw;
}

/* 双精度点积：4 个 lane 逐元素乘 → 横向求和（-mavx2 下是 vmulpd ymm +
 * vaddsd xmm；这就是「SSE/AVX 浮点」的实证，不靠编译器自动向量化）。 */
double sse_dot()
{
    v4d a = { kDA[0], kDA[1], kDA[2], kDA[3] };
    v4d b = { kDB[0], kDB[1], kDB[2], kDB[3] };
    v4d p = a * b;
    return (p[0] + p[1]) + (p[2] + p[3]);
}

/* AVX2 单精度点积：vmulps → 8 lane 横向求和。 */
float avx2_dot()
{
    v8f p = g_a * g_b;
    return ((p[0] + p[1]) + (p[2] + p[3])) +
           ((p[4] + p[5]) + (p[6] + p[7]));
}

bool lanes_match(const v8f& v)
{
    for (int i = 0; i < 8; ++i)
        if (v[i] != g_a[i])
            return false;
    return true;
}

/* 把 g_keep 装进 %ymm0 → int $227 nanosleep → 把 %ymm0 写到 g_keep_seen。
 * 返回 0 = syscall 成功；其他 = 内核返回值（由调用方判）。
 * 取回的向量由调用方核对，避免把比较塞进汇编。 */
long ymm_persist_round(unsigned long ns)
{
    long ret;
    asm volatile(
        "vmovaps %[vec], %%ymm0\n\t"
        "mov %[nr], %%rax\n\t"
        "mov %[ns], %%rdi\n\t"
        "xor %%rsi, %%rsi\n\t"
        "xor %%rdx, %%rdx\n\t"
        "xor %%rcx, %%rcx\n\t"
        "xor %%r8, %%r8\n\t"
        "xor %%r9, %%r9\n\t"
        "int $227\n\t"
        "vmovaps %%ymm0, g_keep_seen(%%rip)\n\t"
        : "=&a"(ret)
        : [vec] "m"(g_keep), [nr] "i"(UABI_SYS_NANOSLEEP), [ns] "r"(ns)
        : "rdi", "rsi", "rdx", "rcx", "r8", "r9", "r10", "r11",
          "ymm0", "memory", "cc");
    return ret;
}

}  /* namespace */

extern "C" void user_main()
{
    /* 第一次 FPU 指令就是这条 stmxcsr —— 内核应在此处 #NM 懒分配。 */
    if (read_mxcsr() != 0x1F80u)
        user_exit(EXIT_MXCSR);

    /* 紧接着读 x87 控制字：模板必须是 fninit 后的 0x037F。 */
    if (read_x87cw() != 0x037Fu)
        user_exit(EXIT_X87CW);

    /* SSE / AVX2 真算一遍，同时让向量寄存器脏起来。 */
    if (sse_dot() != kSseDot)
        user_exit(EXIT_SSE);
    if (avx2_dot() != kAvx2Dot)
        user_exit(EXIT_AVX2);

    g_bss_probe[0] = 1;

    for (int round = 0; round < kRounds; ++round)
    {
        long ret = ymm_persist_round(kSleepNs);
        if (ret != 0)
            user_exit(EXIT_SLEEP);

        /* 切出保存、切入恢复：%ymm0 八个 lane 必须逐位不变（含 ymm 高 128）。 */
        if (!lanes_match(g_keep_seen))
            user_exit(EXIT_PERSIST);

        /* 睡眠期间也没有丢失「算力」：重新计算仍得同一结果。 */
        if (avx2_dot() != kAvx2Dot)
            user_exit(EXIT_AVX2);
        if (sse_dot() != kSseDot)
            user_exit(EXIT_SSE);
    }

    if (g_bss_probe[0] != 1)
        user_exit(EXIT_PERSIST);

    user_exit(EXIT_OK);
}
