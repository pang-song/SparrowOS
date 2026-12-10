/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uthreads_smoke/main.cpp — M-7T 线程地基冒烟（TCG/KVM 可跑）
 *
 * 目的：用最小、无 AVX-512 的程序验证内核侧 1 process : N task 的闭环：
 *   · leader + 2 worker 共享同一个 AddressSpace；
 *   · leader 先 exit(0)，worker 仍在跑 → 进程不得变 zombie；
 *   · 最后一个 worker 退出后 process 才 zombie，uexec 才能收尸；
 *   · 每个线程各有独立内核栈 / uctx；write 交错但 out_ring 自旋锁可序列化。
 *
 * 判绿锚点（scripts/kshell/uthreads_smoke.txt 的注释同步）：
 *   · 串口出现 main-start / worker0-start / worker1-start /
 *     main-exit / worker0-exit / worker1-exit；
 *   · 之后才出现 `[uexec] tid=... state=zombie exit=0` 与 `reaped ... exit=0`；
 *   · ##SCRIPT_DONE## status=OK failed=0，且全程无 PANIC / USER-FAULT。
 *
 * 失败面：mmap 用户栈失败 → exit(4)；thread_spawn 失败 → exit(3)。
 *   （uexec 侧会看到 exit=3/4，脚本判红时可直接区分是内核还是测试自身问题。）
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"

namespace {

const char MSG_MAIN[]       = "main-start\n";
const char MSG_MAIN_EXIT[]  = "main-exit\n";
const char MSG_W0[]         = "worker0-start\n";
const char MSG_W0_EXIT[]    = "worker0-exit\n";
const char MSG_W1[]         = "worker1-start\n";
const char MSG_W1_EXIT[]    = "worker1-exit\n";

/* 非空 .bss：既有 check_elf.sh 拒绝 memsz==0 的 PT_LOAD。 */
volatile unsigned long g_bss[32];

unsigned long slen(const char* s)
{
    unsigned long n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

void puts1(const char* s)
{
    (void)user_write(1, s, slen(s));
}

void worker0_entry()
{
    puts1(MSG_W0);
    (void)user_nanosleep(60ull * 1000ull * 1000ull);   /* 60 ms */
    puts1(MSG_W0_EXIT);
    user_exit(0);
}

void worker1_entry()
{
    puts1(MSG_W1);
    (void)user_nanosleep(80ull * 1000ull * 1000ull);   /* 80 ms */
    puts1(MSG_W1_EXIT);
    user_exit(0);
}

/* 每个 worker 一段独立用户栈（懒分配；本测试只触碰栈顶页）。
 * flags 用 SPAWN_IMMEDIATE 传进**结构内** flags 字段（rsi 传 0）——
 * 顺带验收"结构内 flags 也被内核承认"这条口径。 */
unsigned long spawn(void (*entry)(), uint32_t flags)
{
    constexpr unsigned long STACK_BYTES = 64 * 1024;

    long base = user_mmap(nullptr, STACK_BYTES,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) {
        user_exit(4);                   /* mmap 失败 */
    }

    sparrow_thread_ctx ctx = {};
    ctx.rip     = (unsigned long)entry;
    ctx.rsp     = (unsigned long)base + STACK_BYTES - 16;  /* 16 字节对齐 */
    ctx.flags   = flags;
    ctx.reserved = 0;

    long tid = user_thread_spawn(&ctx, 0);
    if (tid <= 0) {
        user_exit(3);                   /* spawn 失败 */
    }
    return (unsigned long)tid;
}

}  // namespace

void user_main()
{
    g_bss[0] = 1;
    puts1(MSG_MAIN);

    const unsigned long t0 = spawn(worker0_entry, 0);
    const unsigned long t1 = spawn(worker1_entry, SPARROW_SPAWN_IMMEDIATE);
    (void)t0;
    (void)t1;

    /* leader 先退出：此刻 worker0/1 仍活着，进程必须保持存活。 */
    (void)user_nanosleep(10ull * 1000ull * 1000ull);   /* 10 ms */
    puts1(MSG_MAIN_EXIT);
    user_exit(0);
}
