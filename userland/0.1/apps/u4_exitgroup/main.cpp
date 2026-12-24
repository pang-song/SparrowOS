/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/u4_exitgroup/main.cpp — 4 线程「礼貌 exit_group」验收
 *
 * 4 线程（leader + 3 worker）共享同一 AddressSpace：
 *   · worker0 / worker1：各睡一次 30 s 长 nanosleep（主动唤醒的验收点）；
 *   · worker2（actor）：睡 30 ms 后调用 user_exit_group(7)；
 *   · leader：循环 nanosleep（每 10 ms 醒一次）。
 *
 * 期望（内核组终止语义）：
 *   · actor 调 exit_group 后，同组其余 3 条线程被连带终止；
 *   · 进程 termination.kind = exited、exit_status = 7；
 *   · uexec 收尸前 [uexec] threads total=4 zombie=4。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"

namespace {

volatile unsigned long g_bss[32];   /* 非空 .bss：check_elf.sh 要求 */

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

void sleeper(const char* tag)
{
    puts1(tag);
    /* 30 s 单次长睡：若发送层不能主动摘 deadline 节点，组终止要等它到点，
     * uexec 1 s 上限会直接判超时。这条等待就是主动唤醒的验收点。 */
    for (;;) user_nanosleep(30ull * 1000ull * 1000ull * 1000ull);
}

void w0_entry() { sleeper("w0-start\n"); }
void w1_entry() { sleeper("w1-start\n"); }

void actor_entry()
{
    puts1("actor-start\n");
    user_nanosleep(30ull * 1000ull * 1000ull);
    puts1("actor-exitgroup\n");
    user_exit_group(7);            /* [[noreturn]]：退全组 */
}

unsigned long spawn(void (*entry)())
{
    constexpr unsigned long STACK_BYTES = 64 * 1024;
    long base = user_mmap(nullptr, STACK_BYTES,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) user_exit(4);

    sparrow_thread_ctx ctx = {};
    ctx.rip      = (unsigned long)entry;
    ctx.rsp      = (unsigned long)base + STACK_BYTES - 16;
    ctx.flags    = 0;
    ctx.reserved = 0;

    long tid = user_thread_spawn(&ctx, 0);
    if (tid <= 0) user_exit(3);
    return (unsigned long)tid;
}

}  // namespace

int main(int, char**)
{
    g_bss[0] = 1;
    puts1("main-start\n");

    (void)spawn(w0_entry);
    (void)spawn(w1_entry);
    (void)spawn(actor_entry);

    for (;;) user_nanosleep(10ull * 1000ull * 1000ull);
}
