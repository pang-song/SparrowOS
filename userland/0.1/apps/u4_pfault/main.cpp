/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/u4_pfault/main.cpp — 4 线程「#PF 组终止 + ummu 决议」验收
 *
 * 4 线程（leader + 3 worker）共享同一 AddressSpace：
 *   · worker0 / worker1：各睡一次 30 s 长 nanosleep（主动唤醒验收点）；
 *   · worker2（actor）：睡 30 ms 后
 *       ① mmap 一页懒分配 anon，首次写入触发 #PF → ummu_fault_default
 *          取页 → enable → ummu_fault_resume_user 重试（决议/resume 分支）；
 *       ② 再写 NULL（无 VMA）→ 致命 #PF（vec=14, errcode=0x6, cr2=0），
 *          errcode 的 bit2 是 U/S：ring3 触发恒为 1（P=0,W=1,U/S=1 = 0x6）。
 *          走 user_fault_kill → 组终止；
 *   · leader：循环 nanosleep（每 10 ms 醒一次）。
 *
 * 期望：
 *   · actor 的致命 #PF 令全组陪葬；
 *   · 进程 termination.kind = fault、vector = 14、exit_status = 128+14 = 142；
 *   · uexec 收尸前 [uexec] threads total=4 zombie=4；
 *   · 首触 ummu 那一步正常返回用户态并继续跑（actor-ummu-ok 必须出现）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"

namespace {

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

void sleeper(const char* tag)
{
    puts1(tag);
    /* 30 s 单次长睡：发送层必须能主动摘 deadline 节点，否则 uexec 1 s 超时。 */
    for (;;) user_nanosleep(30ull * 1000ull * 1000ull * 1000ull);
}

void w0_entry() { sleeper("w0-start\n"); }
void w1_entry() { sleeper("w1-start\n"); }

void actor_entry()
{
    puts1("actor-start\n");
    user_nanosleep(30ull * 1000ull * 1000ull);

    /* ① 懒分配首触：命中 VMA + binding，P=0 → ummu 决议补页后 resume。
     * 这一步若不能正常返回用户态，就不会有 actor-ummu-ok。 */
    constexpr unsigned long PAGE = 4096;
    long base = user_mmap(nullptr, PAGE,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) user_exit(5);

    volatile unsigned long* lazy = (volatile unsigned long*)base;
    *lazy = 0xA5A5A5A5ul;              /* 首触 #PF → ummu 补页 → 重试成功 */
    puts1("actor-ummu-ok\n");

    /* ② 无 VMA 的写：空指针 → 致命 #PF（P=0,W=1,U/S=1 → errcode=0x6）→ 组终止。 */
    puts1("actor-null-write\n");
    *(volatile unsigned long*)0 = 1;

    for (;;) {}                        /* 不可达 */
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
