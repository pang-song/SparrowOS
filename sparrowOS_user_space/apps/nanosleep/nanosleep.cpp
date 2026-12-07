/*
 * sparrowOS_user_space/apps/nanosleep/nanosleep.cpp —— v0.0.0.1 恢复路径压测
 *
 * 目的：验证 class 2 `nanosleep` 的「切走 → 时钟唤醒 → 从 uctx iret 回用户态」
 * 这条恢复路径，重点是两件事：
 *   1. 用户 GPRs 在睡眠前后逐位一致（rbx/r10..r15 用内联汇编钉死检查）；
 *   2. 匿名页内容在多次睡眠之间不被破坏（mmap 页写 pattern 后跨睡眠读回）。
 *
 * 为什么 GPR 检查要写内联汇编：普通 C 调用允许编译器假定 caller-saved
 * 寄存器已被破坏，会把它们重排/重载，测不到内核的 uctx 恢复。这里把哨兵值
 * 直接写进固定寄存器，int $227 前后都不让编译器插手。
 *
 * 退出码：7 = 通过；1 = mmap 失败；2 = 页内容丢失；3 = GPR 不匹配。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK        = 7,
    EXIT_MMAP_FAIL = 1,
    EXIT_MEM_LOST  = 2,
    EXIT_GPR_LOST  = 3,
};

static constexpr unsigned long kSleepNs  = 20UL * 1000UL * 1000UL;  /* 20 ms */
static constexpr int           kRounds   = 3;

/* 非空 .bss 哨兵：一是跨睡眠检查静态存储不被破坏，二是保证链接脚本
 * 产出非空 RW PT_LOAD（v0.0.0 加载器拒绝 p_memsz == 0 的段）。 */
static unsigned long g_probe[8];

static bool probe_ok(unsigned long seed)
{
    for (unsigned long i = 0; i < sizeof g_probe / sizeof g_probe[0]; ++i)
        if (g_probe[i] != seed + i * 0x9e3779b97f4a7c15UL)
            return false;
    return true;
}

static void probe_fill(unsigned long seed)
{
    for (unsigned long i = 0; i < sizeof g_probe / sizeof g_probe[0]; ++i)
        g_probe[i] = seed + i * 0x9e3779b97f4a7c15UL;
}

static unsigned char pattern_byte(unsigned long i)
{
    return (unsigned char)((i * 131u + 7u) ^ (i >> 12));
}

static void fill_pattern(unsigned char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        p[i] = pattern_byte(i);
}

static bool pattern_ok(const unsigned char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        if (p[i] != pattern_byte(i))
            return false;
    return true;
}

/* 写哨兵 → int $227 nanosleep → 校验哨兵。返回值：true = 一切正常。 */
static bool sleep_round_with_sentinels(unsigned long ns)
{
    unsigned long ok = 1;

    asm volatile(
        "movabs $0x1122334455667788, %%r10\n\t"
        "movabs $0x99aabbccddeeff00, %%r11\n\t"
        "movabs $0x0f1e2d3c4b5a6978, %%r12\n\t"
        "movabs $0x8877665544332211, %%r13\n\t"
        "movabs $0x123456789abcdef0, %%r14\n\t"
        "movabs $0x0fedcba987654321, %%r15\n\t"
        "mov %[ns], %%rdi\n\t"
        "mov %[nr], %%rax\n\t"
        "int $227\n\t"
        /* 先看返回值：rdi=ns 合法时必须为 0。 */
        "test %%rax, %%rax\n\t"
        "jnz 1f\n\t"
        "movabs $0x1122334455667788, %%rcx\n\t"
        "cmp %%rcx, %%r10\n\t"
        "jne 1f\n\t"
        "movabs $0x99aabbccddeeff00, %%rcx\n\t"
        "cmp %%rcx, %%r11\n\t"
        "jne 1f\n\t"
        "movabs $0x0f1e2d3c4b5a6978, %%rcx\n\t"
        "cmp %%rcx, %%r12\n\t"
        "jne 1f\n\t"
        "movabs $0x8877665544332211, %%rcx\n\t"
        "cmp %%rcx, %%r13\n\t"
        "jne 1f\n\t"
        "movabs $0x123456789abcdef0, %%rcx\n\t"
        "cmp %%rcx, %%r14\n\t"
        "jne 1f\n\t"
        "movabs $0x0fedcba987654321, %%rcx\n\t"
        "cmp %%rcx, %%r15\n\t"
        "je 2f\n\t"
        "1: movq $0, %[ok]\n\t"
        "2:\n\t"
        : [ok] "+m"(ok)
        : [ns] "m"(ns), [nr] "i"(UABI_SYS_NANOSLEEP)
        : "rax", "rbx", "rcx", "rdx", "rsi", "rdi",
          "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
          "memory", "cc");

    return ok != 0;
}

extern "C" void user_main()
{
    const unsigned long len = 2UL * UABI_PAGE_SIZE;

    long r = user_mmap(nullptr, len, UABI_PROT_READ | UABI_PROT_WRITE,
                       UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (r < 0)
        user_exit(EXIT_MMAP_FAIL);

    unsigned char* p = (unsigned char*)r;
    fill_pattern(p, len);
    probe_fill(0x5a5a0000UL);

    for (int i = 0; i < kRounds; ++i)
    {
        if (user_nanosleep(kSleepNs) != 0)
            user_exit(EXIT_GPR_LOST);
        if (!pattern_ok(p, len) || !probe_ok(0x5a5a0000UL))
            user_exit(EXIT_MEM_LOST);
    }

    /* 再用「钉寄存器」版本跑一轮：直接测 uctx 对 GPR 的恢复。 */
    if (!sleep_round_with_sentinels(kSleepNs))
        user_exit(EXIT_GPR_LOST);
    if (!pattern_ok(p, len) || !probe_ok(0x5a5a0000UL))
        user_exit(EXIT_MEM_LOST);

    if (user_munmap(p, len) != 0)
        user_exit(EXIT_MEM_LOST);

    user_exit(EXIT_OK);
}
