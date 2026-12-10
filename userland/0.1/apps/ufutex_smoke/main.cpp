/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/ufutex_smoke/main.cpp — futex 0.1 原语冒烟（TCG/KVM 可跑）
 *
 * 顺序跑 7 个场景，每个场景打印 `FS_CASE <n> PASS/FAIL <reason>`：
 *   1. A 等 w=0（expected=0），B 置 1 + wake(1) → A 返回 0；
 *   2. w=1，wait expected=0 → -EAGAIN，不睡；
 *   3. wait expected=0，wake_off=20ms，无唤醒者 → -ETIMEDOUT；
 *   4. 3 个等待者同地址，wake(1) 再 wake(~0ull) → 恰好 1 + 2；
 *   5. 两个不同 uaddr 命中同一 futex 桶 → 精确匹配，wake(a) 不误伤 b；
 *   6. 一个线程无限等，主线程 exit_group(7) → 进程整体退出 7；
 *   7. clear_child_tid join：子线程退出写 0 + wake → 等待方返回 0；
 *   8. 非 8 字节对齐的 uaddr → wait/wake 均 -EINVAL；
 *   9. wake_off 溢出 → -EINVAL，不静默变无限。
 *
 * 执行顺序说明（与编号不完全同序）：
 *   场景 6 的终局动作是**进程整体退出**，之后无法再打印；因此程序先跑
 *   1/2/3/4/5/7/8/9，最后跑 6。场景 6 的 PASS 在触发 exit_group 前打印，
 *   真正的验收由宿主看「进程 exit=7 且不超时」完成。FS_PASS 也在
 *   exit_group 前打印。
 *
 * 失败码：exit(3) = mmap/spawn 失败；exit(5) = 某个场景断言失败；
 *         exit(7) = 场景 6 正常触发 exit_group（预期终态）。
 * 所有 futex 字 alignas(8) u64；共享字为静态内存（线程共享同一 AS）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_futex.h"

namespace {

using u64 = unsigned long;

/* ── 极简输出：一 write 一行，不引 libc ─────────────────────────── */
struct Out {
    char b[320];
    unsigned long n;

    void reset() { n = 0; }
    void ch(char c) { if (n < sizeof(b)) b[n++] = c; }
    void str(const char* s) { while (*s != '\0') ch(*s++); }
    void udec(u64 v)
    {
        char t[24];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v != 0) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
        while (k > 0) ch(t[--k]);
    }
    void sdec(long v)
    {
        if (v < 0) { ch('-'); udec((u64)(-(v + 1)) + 1ull); return; }
        udec((u64)v);
    }
    void end() { ch('\n'); (void)user_write(1, b, n); reset(); }
};

Out out;

void puts1(const char* s)
{
    out.reset();
    out.str(s);
    out.end();
}

void case_pass(int n)
{
    out.reset();
    out.str("FS_CASE ");
    out.udec((u64)n);
    out.str(" PASS");
    out.end();
}

[[noreturn]] void case_fail(int n, const char* reason)
{
    out.reset();
    out.str("FS_CASE ");
    out.udec((u64)n);
    out.str(" FAIL ");
    out.str(reason);
    out.end();
    puts1("FS_FAIL");
    user_exit(5);
    for (;;) { }
}

/* ── 线程脚手架（照抄 uthreads_smoke）────────────────────────────── */
long spawn(void (*entry)(), u64* clear_tid)
{
    constexpr unsigned long STACK_BYTES = 64 * 1024;

    long base = user_mmap(nullptr, STACK_BYTES,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) {
        puts1("FS_FAIL mmap");
        user_exit(3);
    }

    sparrow_thread_ctx ctx = {};
    ctx.rip             = (u64)entry;
    ctx.rsp             = (u64)base + STACK_BYTES - 16;   /* 16 字节对齐 */
    ctx.clear_child_tid = clear_tid ? (u64)clear_tid : 0;
    ctx.flags           = 0;
    ctx.reserved        = 0;

    long tid = user_thread_spawn(&ctx, 0);
    if (tid <= 0) {
        puts1("FS_FAIL spawn");
        user_exit(3);
    }
    return tid;
}

void wait_ready(u64* ready, u64 target)
{
    while (__atomic_load_n(ready, __ATOMIC_ACQUIRE) < target)
        (void)user_nanosleep(1000000ull);       /* 1 ms 轮询 */
}

/* clear_child_tid join：等 *tid 变 0；成功 true。 */
bool join(u64* tid, u64 timeout_us)
{
    for (;;) {
        u64 v = __atomic_load_n(tid, __ATOMIC_ACQUIRE);
        if (v == 0) return true;
        long r = user_futex_wait((u64)tid, v, timeout_us);
        if (r == 0 || r == -EAGAIN_V) continue;
        if (r == -ETIMEDOUT_V) {
            if (__atomic_load_n(tid, __ATOMIC_ACQUIRE) == 0) return true;
            return false;
        }
        return false;
    }
}

/* ════════════════ 场景 1：基本 wait / wake ════════════════ */
alignas(8) u64 g_c1_w;
alignas(8) u64 g_c1_ready;
alignas(8) u64 g_c1_tid[2];
long g_c1_ra;

void c1_waiter()
{
    __atomic_fetch_add(&g_c1_ready, 1ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_c1_w, 0, 500000);   /* 500 ms 兜底 */
    __atomic_store_n(&g_c1_ra, r, __ATOMIC_RELEASE);
    user_exit(0);
}

void c1_waker()
{
    wait_ready(&g_c1_ready, 1);
    (void)user_nanosleep(20000000ull);                   /* 让 A 先入队 */
    __atomic_store_n(&g_c1_w, 1ull, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)&g_c1_w, 1);
    user_exit(0);
}

void case1()
{
    __atomic_store_n(&g_c1_w, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c1_ready, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c1_ra, 0L, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c1_tid[0], 1ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c1_tid[1], 1ull, __ATOMIC_RELEASE);

    (void)spawn(c1_waiter, &g_c1_tid[0]);
    (void)spawn(c1_waker,  &g_c1_tid[1]);

    bool ok = join(&g_c1_tid[0], 1000000) && join(&g_c1_tid[1], 1000000);
    long ra = __atomic_load_n(&g_c1_ra, __ATOMIC_ACQUIRE);
    if (!ok)     case_fail(1, "join");
    if (ra != 0) case_fail(1, "waiter rc");
    case_pass(1);
}

/* ════════════════ 场景 2：值已变 → -EAGAIN ════════════════ */
alignas(8) u64 g_c2_w;

void case2()
{
    __atomic_store_n(&g_c2_w, 1ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_c2_w, 0, 0);
    if (r != -EAGAIN_V) case_fail(2, "expected -EAGAIN");
    case_pass(2);
}

/* ════════════════ 场景 3：超时 → -ETIMEDOUT ════════════════ */
alignas(8) u64 g_c3_w;

void case3()
{
    __atomic_store_n(&g_c3_w, 0ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_c3_w, 0, 20000);    /* 20 ms */
    if (r != -ETIMEDOUT_V) case_fail(3, "expected -ETIMEDOUT");
    case_pass(3);
}

/* ════════════════ 场景 4：3 等待者，wake(1) + wake(all) ════════════════ */
alignas(8) u64 g_c4_w;
alignas(8) u64 g_c4_ready;
alignas(8) u64 g_c4_tid[3];
long g_c4_r[3];

void c4_worker(int i)
{
    __atomic_fetch_add(&g_c4_ready, 1ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_c4_w, 0, 1000000);  /* 1 s 兜底 */
    __atomic_store_n(&g_c4_r[i], r, __ATOMIC_RELEASE);
    user_exit(0);
}

void c4_w0() { c4_worker(0); }
void c4_w1() { c4_worker(1); }
void c4_w2() { c4_worker(2); }

void case4()
{
    __atomic_store_n(&g_c4_w, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c4_ready, 0ull, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; ++i) {
        __atomic_store_n(&g_c4_r[i], 0L, __ATOMIC_RELEASE);
        __atomic_store_n(&g_c4_tid[i], 1ull, __ATOMIC_RELEASE);
    }

    (void)spawn(c4_w0, &g_c4_tid[0]);
    (void)spawn(c4_w1, &g_c4_tid[1]);
    (void)spawn(c4_w2, &g_c4_tid[2]);

    wait_ready(&g_c4_ready, 3);
    (void)user_nanosleep(20000000ull);                   /* 让 3 个都入队 */

    __atomic_store_n(&g_c4_w, 1ull, __ATOMIC_RELEASE);
    long n1 = user_futex_wake((u64)&g_c4_w, 1);
    long n2 = user_futex_wake((u64)&g_c4_w, ~0ull);

    bool ok = join(&g_c4_tid[0], 1000000)
           && join(&g_c4_tid[1], 1000000)
           && join(&g_c4_tid[2], 1000000);
    if (!ok)     case_fail(4, "join");
    if (n1 != 1) case_fail(4, "wake(1) count");
    if (n2 != 2) case_fail(4, "wake(all) count");
    for (int i = 0; i < 3; ++i)
        if (__atomic_load_n(&g_c4_r[i], __ATOMIC_ACQUIRE) != 0)
            case_fail(4, "waiter rc");
    case_pass(4);
}

/* ════════════════ 场景 5：同桶不同地址，精确匹配 ════════════════
 *
 * 桶哈希 = ((uaddr >> 3) ^ (uintptr_t)as) & (256 - 1)。
 * 同一 AS 下，两地址相差 2048 字节时 (uaddr >> 3) 相差 256，低 8 位相同，
 * 因此必然落进同一桶。本结构体 a 与 b 恰好相差 2048 字节，构成所选对：
 *   a = &g_pair.a，b = &g_pair.b，b - a = 2048。
 * 若内核仍是 256 桶 + 该哈希，这两个字一定同桶；wake(a) 不得叫醒 b。 */
struct BucketPair {
    alignas(8) u64 a;
    char pad[2048 - sizeof(u64)];        /* 2040 字节，使 b - a == 2048 */
    alignas(8) u64 b;
};
static BucketPair g_pair;

alignas(8) u64 g_c5_ready;
alignas(8) u64 g_c5_tid[2];
long g_c5_ra;
long g_c5_rb;

void c5_a()
{
    __atomic_fetch_add(&g_c5_ready, 1ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_pair.a, 0, 1000000);  /* 1 s 兜底 */
    __atomic_store_n(&g_c5_ra, r, __ATOMIC_RELEASE);
    user_exit(0);
}

void c5_b()
{
    __atomic_fetch_add(&g_c5_ready, 1ull, __ATOMIC_RELEASE);
    long r = user_futex_wait((u64)&g_pair.b, 0, 200000);   /* 200 ms 证明没被叫醒 */
    __atomic_store_n(&g_c5_rb, r, __ATOMIC_RELEASE);
    user_exit(0);
}

void case5()
{
    __atomic_store_n(&g_pair.a, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pair.b, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c5_ready, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c5_ra, 0L, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c5_rb, 0L, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c5_tid[0], 1ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c5_tid[1], 1ull, __ATOMIC_RELEASE);

    (void)spawn(c5_a, &g_c5_tid[0]);
    (void)spawn(c5_b, &g_c5_tid[1]);

    wait_ready(&g_c5_ready, 2);
    (void)user_nanosleep(20000000ull);                   /* 让两个都入队 */

    __atomic_store_n(&g_pair.a, 1ull, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)&g_pair.a, 1);

    bool ok = join(&g_c5_tid[0], 1000000) && join(&g_c5_tid[1], 1000000);
    long ra = __atomic_load_n(&g_c5_ra, __ATOMIC_ACQUIRE);
    long rb = __atomic_load_n(&g_c5_rb, __ATOMIC_ACQUIRE);
    if (!ok)                case_fail(5, "join");
    if (ra != 0)            case_fail(5, "wait(a) rc");
    if (rb != -ETIMEDOUT_V) case_fail(5, "wait(b) wrongly woken");
    case_pass(5);
}

/* ════════════════ 场景 7：clear_child_tid join ════════════════ */
alignas(8) u64 g_c7_join;

void c7_worker()
{
    (void)user_nanosleep(20000000ull);   /* 让主线程先进入 wait */
    user_exit(0);                        /* 内核写 *clear_child_tid=0 + wake */
}

void case7()
{
    __atomic_store_n(&g_c7_join, 1ull, __ATOMIC_RELEASE);

    (void)spawn(c7_worker, &g_c7_join);

    long r = user_futex_wait((u64)&g_c7_join, 1, 500000);   /* 500 ms 兜底 */
    u64 j = __atomic_load_n(&g_c7_join, __ATOMIC_ACQUIRE);

    if (r != 0) case_fail(7, "join wait rc");
    if (j != 0) case_fail(7, "join word not cleared");
    case_pass(7);
}

/* ════════════════ 场景 8/9：参数边界负例 ════════════════ */

alignas(8) u64 g_c8_w;
alignas(8) u64 g_c9_w;

void case8()
{
    /* 非 8 字节对齐：wait 与 wake 都必须在入队前拒绝。 */
    const long r1 = user_futex_wait((u64)&g_c8_w + 1, 0, 0);
    const long r2 = user_futex_wake((u64)&g_c8_w + 1, 1);
    if (r1 != -EINVAL_V) case_fail(8, "unaligned wait not EINVAL");
    if (r2 != -EINVAL_V) case_fail(8, "unaligned wake not EINVAL");
    case_pass(8);
}

void case9()
{
    /* now + ~0ull 溢出：拒绝，不静默降级成无限/立即超时。 */
    const long r = user_futex_wait((u64)&g_c9_w, 0, ~0ull);
    if (r != -EINVAL_V) case_fail(9, "wake_off overflow not EINVAL");
    case_pass(9);
}

/* ════════════════ 场景 6：无限等 + exit_group(7) ════════════════
 *
 * 终局动作，必须最后跑。PASS 在触发 exit_group 前打印；真正的验收是
 * 宿主看到进程 exit=7 且 uexec 不超时（挂死的等待者被组终止带走）。 */
alignas(8) u64 g_c6_w;
alignas(8) u64 g_c6_ready;

void c6_waiter()
{
    __atomic_fetch_add(&g_c6_ready, 1ull, __ATOMIC_RELEASE);
    (void)user_futex_wait((u64)&g_c6_w, 0, 0);   /* 无限阻塞 */
    user_exit(0);                                /* 只有被唤醒才会到 */
}

void case6()
{
    __atomic_store_n(&g_c6_w, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_c6_ready, 0ull, __ATOMIC_RELEASE);

    (void)spawn(c6_waiter, nullptr);
    wait_ready(&g_c6_ready, 1);
    (void)user_nanosleep(30000000ull);           /* 确认已进入等待 */

    case_pass(6);
    puts1("FS_PASS");
    user_exit_group(7);
    for (;;) { }
}

}  // namespace

void user_main()
{
    case1();
    case2();
    case3();
    case4();
    case5();
    case7();
    case8();
    case9();
    case6();       /* 永不返回：exit_group(7) */
}
