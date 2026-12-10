/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/u4_ummukill/main.cpp — #PF「ummu 决议失败」组终止验收
 *
 * 覆盖 ummu_fault_kill_current → user_fault_kill_from_uctx 这条终止出口
 * （u4_pfault 覆盖的是 ummu 决议成功 / resume 分支）。
 *
 * 4 线程（leader + 3 worker）共享同一 AddressSpace：
 *   · worker0 / worker1：各睡一次 30 s 长 nanosleep；
 *   · worker2（actor）：睡 30 ms 后
 *       ① mmap 两页懒分配 anon，写第 0 页 → ummu 正常补页并 resume
 *          （输出 actor-page0-ok）；
 *       ② 写第 1 页 → 由 kshell `ummu_inject 1` 注入的补页失败命中 →
 *          ummu_fault_kill_current → from_uctx → 组终止；
 *   · leader：循环 nanosleep（每 10 ms 醒一次）。
 *
 * 为什么页序号 1 不会误伤 ELF / 栈：mmap 从用户窗口低地址分配（实测映射
 * 0x40000，第 1 页 0x41000），ELF 文本在 0x401000 以上；各线程栈从顶部向下
 * 使用，浅调用只碰首页。若将来本程序文本显著变大，需要换注入页序号。
 *
 * 期望：
 *   · actor 的 #PF（vec=14）让全组陪葬，threads total=4 zombie=4；
 *   · termination kind=fault vec=14(PF)，status = 128+14 = 142；
 *   · 终止地址 = 映射基址 + 4096（非 0，证明是注入页而非空指针）。
 *
 * 前置：脚本必须先 `ummu_inject 1`，跑完再 `ummu_inject off`。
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
    for (;;) user_nanosleep(30ull * 1000ull * 1000ull * 1000ull);
}

void w0_entry() { sleeper("w0-start\n"); }
void w1_entry() { sleeper("w1-start\n"); }

void actor_entry()
{
    puts1("actor-start\n");
    user_nanosleep(30ull * 1000ull * 1000ull);

    constexpr unsigned long TWO_PAGES = 2 * 4096;
    long base = user_mmap(nullptr, TWO_PAGES,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) user_exit(5);

    volatile unsigned long* p = (volatile unsigned long*)base;
    *p = 0x11;                       /* 第 0 页：ummu 补页 → resume → 成功 */
    puts1("actor-page0-ok\n");

    puts1("actor-page1-touch\n");
    p[4096 / sizeof(unsigned long)] = 0x22;   /* 第 1 页：注入失败 → ummu kill */

    for (;;) {}                      /* 不可达 */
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

void user_main()
{
    g_bss[0] = 1;
    puts1("main-start\n");

    (void)spawn(w0_entry);
    (void)spawn(w1_entry);
    (void)spawn(actor_entry);

    for (;;) user_nanosleep(10ull * 1000ull * 1000ull);
}
