/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/upc_futex/main.cpp — futex 0.1 生产者/消费者验收
 *
 * 形态（Docs/SparrowOS_user_call/futex_pc_acceptance_draft.md §2）：
 *   · 1 进程 : 2 线程（user_thread_spawn，共享同一 AddressSpace）；
 *   · 共享状态放进程级静态内存（线程同 AS，天然共享）；
 *   · mutex / empty / full 三个信号量用 futex 在用户态自建；
 *   · 产品号 = 单调递增序号，消费者严格校验 id == next_expected；
 *   · 每 worker 64 KiB 用户栈（user_mmap）；
 *   · 主线程到点置 stop，用 clear_child_tid join 等两个 worker 收尾，
 *     打印 PC_SUMMARY 并校验不变量，通过 PC_PASS + exit_group(0)。
 *
 * 日志（全 ASCII，一 write 一行）：
 *   PC_START / PC_P / PC_C / PC_FULL_WAIT / PC_EMPTY_WAIT /
 *   PC_WORKER_DONE / PC_SUMMARY / PC_PASS / PC_FAIL
 *
 * 时间档位（-DPC_PROFILE_MS）：默认 100/150/3000/P100ms；
 *   定义后 10/15/1000/P20ms（实机 ms 档）。所有常量集中在下方一处。
 *
 * 失败码：exit_group(5) = 不变量/序号失败（先打印 PC_FAIL）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_futex.h"

namespace {

using u64 = unsigned long;
using u32 = unsigned int;

/* ── 时间档位（唯一常量处）─────────────────────────────────────── */
#ifdef PC_PROFILE_MS
constexpr unsigned long PROD_MS      = 10;
constexpr unsigned long CONS_MS      = 15;
constexpr unsigned long RUN_MS       = 1000;
constexpr unsigned long P_TIMEOUT_US = 20000;    /* 20 ms */
#else
constexpr unsigned long PROD_MS      = 100;
constexpr unsigned long CONS_MS      = 150;
constexpr unsigned long RUN_MS       = 3000;
constexpr unsigned long P_TIMEOUT_US = 100000;   /* 100 ms */
#endif
constexpr unsigned long NS_PER_MS = 1000000ull;

constexpr int BUF_SIZE = 5;

/* ── 极简输出：一 write 一行，不引 libc ─────────────────────────── */
struct Out {
    char b[320];
    unsigned long n = 0;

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
    void end() { ch('\n'); (void)user_write(1, b, n); reset(); }
};

void wline(const char* s)
{
    Out o;
    o.str(s);
    o.end();
}

/* ── 共享状态（全部 alignas(8)；futex 字必须是 8 字节对齐 u64）──── */
struct shared_area {
    alignas(8) u64 mutex;          /* 1 = 可用 */
    alignas(8) u64 empty;          /* 初值 BUF_SIZE */
    alignas(8) u64 full;           /* 初值 0 */
    alignas(8) u64 child_tid[2];   /* clear_child_tid join，初值 1 */
    int  buf[BUF_SIZE];
    u32  in, out, count;
    u64  produced, consumed;
    u32  full_waits, empty_waits;
    volatile int stop;
};

static shared_area g;

/* 按 out 起的环形顺序打印 count 个有效项。 */
void append_buf(Out& o)
{
    o.ch('[');
    const u32 start = g.out;
    const u32 cnt   = g.count;
    for (u32 i = 0; i < cnt; ++i) {
        if (i != 0) o.ch(' ');
        o.udec((u64)(unsigned)g.buf[(start + i) % (u32)BUF_SIZE]);
    }
    o.ch(']');
}

void print_p(u64 id)
{
    Out o;
    o.str("PC_P id=");
    o.udec(id);
    o.str(" count=");
    o.udec((u64)g.count);
    o.ch('/');
    o.udec((u64)BUF_SIZE);
    o.str(" buf=");
    append_buf(o);
    o.end();
}

void print_c(u64 id)
{
    Out o;
    o.str("PC_C seq=");
    o.udec(id);
    o.str(" id=");
    o.udec(id);
    o.str(" count=");
    o.udec((u64)g.count);
    o.ch('/');
    o.udec((u64)BUF_SIZE);
    o.str(" buf=");
    append_buf(o);
    o.end();
}

[[noreturn]] void pc_fail(const char* reason)
{
    Out o;
    o.str("PC_FAIL ");
    o.str(reason);
    o.end();
    user_exit_group(5);
    for (;;) { }
}

/* ── 用户态 futex 信号量（futex_0_1_draft.md / PC 草案 §2.2）──────
 * 返回：0 = 取到；1 = 超时（调用方自行看 stop）；负 = -errno。 */
int sem_p(u64* c, u64 timeout_us)
{
    for (;;) {
        u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        while (v > 0) {
            if (__atomic_compare_exchange_n(c, &v, v - 1, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return 0;
            /* CAS 失败：v 已被刷成当前值，重试 */
        }
        long r = user_futex_wait((u64)c, 0, timeout_us);   /* expected = 0 */
        if (r == 0) continue;                              /* 正常唤醒，重抢 */
        if (r == -EAGAIN_V) continue;                      /* 值已翻，重抢 */
        if (r == -ETIMEDOUT_V) {
            /* 超时与返回之间可能恰被 post，必须再读一次 */
            if (__atomic_load_n(c, __ATOMIC_ACQUIRE) != 0) continue;
            return 1;
        }
        return (int)r;
    }
}

void sem_v(u64* c)
{
    __atomic_fetch_add(c, 1ull, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)c, 1);
}

/* ── 线程脚手架（照抄 uthreads_smoke）────────────────────────────── */
long spawn(void (*entry)(), u64* clear_tid)
{
    constexpr unsigned long STACK_BYTES = 64 * 1024;

    long base = user_mmap(nullptr, STACK_BYTES,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) {
        Out o;
        o.str("PC_FAIL mmap");
        o.end();
        user_exit_group(3);
    }

    sparrow_thread_ctx ctx = {};
    ctx.rip             = (u64)entry;
    ctx.rsp             = (u64)base + STACK_BYTES - 16;   /* 16 字节对齐 */
    ctx.clear_child_tid = clear_tid ? (u64)clear_tid : 0;
    ctx.flags           = 0;
    ctx.reserved        = 0;

    long tid = user_thread_spawn(&ctx, 0);
    if (tid <= 0) {
        Out o;
        o.str("PC_FAIL spawn");
        o.end();
        user_exit_group(3);
    }
    return tid;
}

/* clear_child_tid join：等 *c 变 0。成功 true。 */
bool join_child(u64* c)
{
    for (int tries = 0; tries < 50; ++tries) {          /* 最多 ~5 s */
        u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        if (v == 0) return true;
        long r = user_futex_wait((u64)c, v, 100000);    /* 100 ms/轮 */
        if (r == 0 || r == -EAGAIN_V) continue;
        if (r == -ETIMEDOUT_V) {
            if (__atomic_load_n(c, __ATOMIC_ACQUIRE) == 0) return true;
            continue;
        }
        return false;
    }
    return false;
}

/* ── 生产者 ──────────────────────────────────────────────────────── */
void producer_entry()
{
    bool blocked = false;      /* 一段阻塞只记一次 empty_wait */

    while (__atomic_load_n(&g.stop, __ATOMIC_ACQUIRE) == 0) {
        u64 ev = __atomic_load_n(&g.empty, __ATOMIC_ACQUIRE);
        if (ev == 0) {
            if (!blocked) {
                blocked = true;
                g.empty_waits++;
                Out o;
                o.str("PC_EMPTY_WAIT count=");
                o.udec((u64)g.count);
                o.ch('/');
                o.udec((u64)BUF_SIZE);
                o.end();
            }
        } else {
            blocked = false;
        }

        int r = sem_p(&g.empty, P_TIMEOUT_US);
        if (r == 1) continue;                       /* 超时：回循环头看 stop */
        if (r < 0) pc_fail("producer sem_p empty");
        blocked = false;

        r = sem_p(&g.mutex, P_TIMEOUT_US);
        if (r == 1) { sem_v(&g.empty); continue; }  /* 没进临界区，归还名额 */
        if (r < 0) pc_fail("producer sem_p mutex");

        /* 临界区：产品号 = 单调递增序号（写入前取 produced） */
        u64 id = g.produced;
        g.buf[g.in] = (int)id;
        g.in = (g.in + 1u) % (u32)BUF_SIZE;
        g.count++;
        g.produced++;
        print_p(id);                                /* 日志顺序 = 缓冲区状态顺序 */

        sem_v(&g.mutex);
        sem_v(&g.full);

        (void)user_nanosleep(PROD_MS * NS_PER_MS);
    }

    {
        Out o;
        o.str("PC_WORKER_DONE role=producer produced=");
        o.udec(g.produced);
        o.end();
    }
    user_exit(0);
}

/* ── 消费者 ──────────────────────────────────────────────────────── */
void consumer_entry()
{
    bool blocked = false;      /* 一段阻塞只记一次 full_wait */
    u64 next_expected = 0;

    while (__atomic_load_n(&g.stop, __ATOMIC_ACQUIRE) == 0) {
        u64 fv = __atomic_load_n(&g.full, __ATOMIC_ACQUIRE);
        if (fv == 0) {
            if (!blocked) {
                blocked = true;
                g.full_waits++;
                Out o;
                o.str("PC_FULL_WAIT count=");
                o.udec((u64)g.count);
                o.ch('/');
                o.udec((u64)BUF_SIZE);
                o.end();
            }
        } else {
            blocked = false;
        }

        int r = sem_p(&g.full, P_TIMEOUT_US);
        if (r == 1) continue;
        if (r < 0) pc_fail("consumer sem_p full");
        blocked = false;

        r = sem_p(&g.mutex, P_TIMEOUT_US);
        if (r == 1) { sem_v(&g.full); continue; }
        if (r < 0) pc_fail("consumer sem_p mutex");

        u64 id = (u64)(unsigned)g.buf[g.out];
        if (id != next_expected) pc_fail("seq mismatch");
        next_expected++;
        g.out = (g.out + 1u) % (u32)BUF_SIZE;
        g.count--;
        g.consumed++;
        print_c(id);

        sem_v(&g.mutex);
        sem_v(&g.empty);

        (void)user_nanosleep(CONS_MS * NS_PER_MS);
    }

    {
        Out o;
        o.str("PC_WORKER_DONE role=consumer consumed=");
        o.udec(g.consumed);
        o.end();
    }
    user_exit(0);
}

}  // namespace

int main(int, char**)
{
    /* 共享状态复位（静态区零初值，这里显式写有语义的初值） */
    __atomic_store_n(&g.mutex, 1ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g.empty, (u64)BUF_SIZE, __ATOMIC_RELEASE);
    __atomic_store_n(&g.full, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g.child_tid[0], 1ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g.child_tid[1], 1ull, __ATOMIC_RELEASE);
    g.in = g.out = g.count = 0;
    g.produced = g.consumed = 0;
    g.full_waits = g.empty_waits = 0;
    __atomic_store_n(&g.stop, 0, __ATOMIC_RELEASE);

    {
        Out o;
        o.str("PC_START buf=");
        o.udec((u64)BUF_SIZE);
        o.str(" prod_ms=");
        o.udec((u64)PROD_MS);
        o.str(" cons_ms=");
        o.udec((u64)CONS_MS);
        o.str(" run_ms=");
        o.udec((u64)RUN_MS);
        o.end();
    }

    /* 先让消费者跑到 sem_p(full) 上阻塞，再启动生产者：
     * 这样 full_wait 与 empty_wait 两条同步路径都能被实际走到
     * （否则生产者先跑，full 一直 >0，消费者永不进入 full_wait）。 */
    (void)spawn(consumer_entry, &g.child_tid[1]);
    (void)user_nanosleep(20ull * NS_PER_MS);
    (void)spawn(producer_entry, &g.child_tid[0]);

    (void)user_nanosleep(RUN_MS * NS_PER_MS);
    __atomic_store_n(&g.stop, 1, __ATOMIC_RELEASE);

    /* clear_child_tid join：等两个 worker 各自写 0 + wake */
    bool joined = join_child(&g.child_tid[0]);
    joined = join_child(&g.child_tid[1]) && joined;

    const u64 produced   = __atomic_load_n(&g.produced, __ATOMIC_ACQUIRE);
    const u64 consumed   = __atomic_load_n(&g.consumed, __ATOMIC_ACQUIRE);
    const u64 remaining  = produced - consumed;
    const u32 full_waits  = __atomic_load_n(&g.full_waits, __ATOMIC_ACQUIRE);
    const u32 empty_waits = __atomic_load_n(&g.empty_waits, __ATOMIC_ACQUIRE);
    const u32 count       = __atomic_load_n(&g.count, __ATOMIC_ACQUIRE);

    {
        Out o;
        o.str("PC_SUMMARY produced=");
        o.udec(produced);
        o.str(" consumed=");
        o.udec(consumed);
        o.str(" remaining=");
        o.udec(remaining);
        o.str(" full_waits=");
        o.udec((u64)full_waits);
        o.str(" empty_waits=");
        o.udec((u64)empty_waits);
        o.end();
    }

    if (!joined)                      pc_fail("join timeout");
    if (produced < consumed)          pc_fail("consumed > produced");
    if (remaining > (u64)BUF_SIZE)    pc_fail("remaining > buf");
    if ((u64)count != remaining)      pc_fail("count != remaining");
    if (full_waits < 1)               pc_fail("full path not exercised");
    if (empty_waits < 1)              pc_fail("empty path not exercised");

    wline("PC_PASS");
    user_exit_group(0);
}
