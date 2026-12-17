/*
 * userland/0.1/apps/usync_selftest/main.cpp —— W6 线程/同步/guard 自检
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3。
 * 覆盖点：
 *   1. u_thread_create 默认 0/0（8 MiB/64 KiB）与显式 64 KiB stack/gs；
 *      gs_size 过小/stack_size 过小返回 -EINVAL；返回 tid>0；join 回收；
 *      多轮 create/join 无泄漏失败；
 *   2. u_thread 自动 TLS/errno 隔离 + trampoline 退出前 user_tls_run_dtors()
 *      （带构造/析构的 thread_local 计数）；
 *   3. detach：调用方丢弃/覆盖 u_thread 后无悬垂，二次 detach/join 报错，
 *      后续 create/join 触发 sweep 回收；
 *   4. u_mutex 互斥计数不变量；u_sem 计数/post-wait/timedwait 超时与唤醒；
 *      u_cond wait/signal/broadcast 不丢唤醒与 timedwait 超时/唤醒；
 *      u_barrier 多轮复用；
 *   5. 函数内 static 对象并发首次进入只构造一次、所有线程同一对象；
 *      多个不同 static；__cxa_guard_abort 复位并唤醒等待者重试。
 *
 * 判绿：串口出现 `[usync_selftest] USYNC_SELFTEST_OK` 且 uexec exit=0；
 * 失败打印 FAIL 并 raw exit_group(1)，不跑 fini。
 */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_sync.h"
#include "user_tls_runtime.h"
#include "user_errno.h"
#include "user_printf.h"
#include "user_string.h"

using u64 = unsigned long;
using i64 = long;

/* ── thread_local 探针（TLS 隔离 + 析构）──────────────────────────────── */

constexpr u64 kTlInit = 0x1122334455667788UL;

thread_local u64 g_tl_val = kTlInit;

struct TlDtor {
    int v;
    TlDtor();
    ~TlDtor();
};

thread_local TlDtor g_tl_dtor_obj;

u64 g_tl_ctor_count;
u64 g_tl_dtor_count;

TlDtor::TlDtor() : v(42)
{
    __atomic_fetch_add(&g_tl_ctor_count, 1, __ATOMIC_RELAXED);
}

TlDtor::~TlDtor()
{
    __atomic_fetch_add(&g_tl_dtor_count, 1, __ATOMIC_RELAXED);
}

/* ── 函数内 static 对象 guard 探针 ───────────────────────────────────── */

constexpr u64 kGuardMagic = 0x600d600d600d600dUL;

struct GuardObj {
    u64 magic;
    int v;
    GuardObj();
    ~GuardObj();
};

u64 g_guard_ctor_count;
u64 g_guard_dtor_count;

GuardObj::GuardObj() : magic(kGuardMagic), v(123)
{
    /* 拉长并发窗口：其余线程必须等 acquire 释放后才进入。 */
    (void)user_nanosleep(20ull * 1000ull * 1000ull);
    __atomic_fetch_add(&g_guard_ctor_count, 1, __ATOMIC_RELAXED);
}

GuardObj::~GuardObj()
{
    __atomic_fetch_add(&g_guard_dtor_count, 1, __ATOMIC_RELAXED);
}

GuardObj& get_guard_obj()
{
    static GuardObj obj;
    return obj;
}

struct GuardObjB {
    int v;
    GuardObjB();
};

u64 g_guard_b_ctor_count;

GuardObjB::GuardObjB() : v(77)
{
    (void)user_nanosleep(10ull * 1000ull * 1000ull);
    __atomic_fetch_add(&g_guard_b_ctor_count, 1, __ATOMIC_RELAXED);
}

GuardObjB& get_guard_obj_b()
{
    static GuardObjB obj;
    return obj;
}

extern "C" int __cxa_guard_acquire(long long* guard);
extern "C" void __cxa_guard_release(long long* guard);
extern "C" void __cxa_guard_abort(long long* guard);

/* ── 通用失败/检查 ────────────────────────────────────────────────────── */

namespace {

volatile int g_ok_to_print;
u64 g_expected_tl_final;

[[noreturn]] void fail_now(int code, const char* msg, u64 detail = 0)
{
    ueprintf("[usync_selftest] FAIL code=%d %s detail=%lu\n",
             code, msg, detail);
    user_exit_group(1);
}

#define CHECK(cond, code, msg) \
    do { if (!(cond)) fail_now((code), (msg)); } while (0)

#define CHECK_D(cond, code, msg, ...) \
    do { \
        if (!(cond)) { \
            u64 _detail = 0; \
            __VA_OPT__(_detail = (u64)(__VA_ARGS__);) \
            fail_now((code), (msg), _detail); \
        } \
    } while (0)

bool wait_count(volatile u64* f, u64 target, int max_ms)
{
    for (int i = 0; i < max_ms; ++i) {
        if (__atomic_load_n(f, __ATOMIC_ACQUIRE) >= target) return true;
        (void)user_nanosleep(1000000UL);
    }
    return __atomic_load_n(f, __ATOMIC_ACQUIRE) >= target;
}

bool wait_flag(volatile u64* f, int max_ms)
{
    return wait_count(f, 1, max_ms);
}

/* ── 1/2. worker 入口：TLS/errno 隔离 + thread_local 析构 ────────────── */

struct TlsProbe {
    u64 seed;
    u64 main_val_addr;
    u64 main_errno_addr;
    volatile u64 ok;
    volatile u64 val_addr;
    volatile u64 errno_addr;
};

void worker_tls_probe(void* argp)
{
    TlsProbe* p = static_cast<TlsProbe*>(argp);
    u64 ok = 1;
    if (g_tl_val != kTlInit) ok = 0;
    if ((u64)&g_tl_val == p->main_val_addr) ok = 0;
    if ((u64)__errno_location() == p->main_errno_addr) ok = 0;
    if (errno != 0) ok = 0;
    if (g_tl_dtor_obj.v != 42) ok = 0;

    p->val_addr = (u64)&g_tl_val;
    p->errno_addr = (u64)__errno_location();

    const int my_errno = (int)(1000 + p->seed);
    g_tl_val = p->seed;
    errno = my_errno;
    (void)user_nanosleep(2ull * 1000ull * 1000ull);
    if (g_tl_val != p->seed) ok = 0;
    if (errno != my_errno) ok = 0;
    if (g_tl_dtor_obj.v != 42) ok = 0;
    p->ok = ok;
}

/* ── 3. detach / join 探针 ───────────────────────────────────────────── */

struct DetachProbe {
    volatile u64 go;
    volatile u64 done;
};

void worker_detach_wait(void* argp)
{
    DetachProbe* p = static_cast<DetachProbe*>(argp);
    for (int i = 0; i < 5000; ++i) {
        if (__atomic_load_n(&p->go, __ATOMIC_ACQUIRE) != 0) break;
        (void)user_nanosleep(1000000UL);
    }
    __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
}

volatile u64 g_detach_done_count;

void worker_detach_fast(void*)
{
    __atomic_fetch_add(&g_detach_done_count, 1, __ATOMIC_ACQ_REL);
}

void worker_inc(void* argp)
{
    volatile u64* c = static_cast<volatile u64*>(argp);
    __atomic_fetch_add(c, 1, __ATOMIC_ACQ_REL);
}

/* ── 4. 同步原语探针 ─────────────────────────────────────────────────── */

struct MutexJob {
    u_mutex* m;
    volatile u64* counter;
    int iters;
};

void worker_mutex(void* argp)
{
    MutexJob* j = static_cast<MutexJob*>(argp);
    for (int i = 0; i < j->iters; ++i) {
        u_mutex_lock(j->m);
        *j->counter = *j->counter + 1;
        u_mutex_unlock(j->m);
    }
}

struct SemJob {
    u_sem* s;
    volatile u64* flag;
    volatile i64 result;
    int timed;
    unsigned long timeout_us;
};

void worker_sem(void* argp)
{
    SemJob* j = static_cast<SemJob*>(argp);
    if (j->timed != 0)
        j->result = (i64)u_sem_timedwait(j->s, j->timeout_us);
    else {
        u_sem_wait(j->s);
        j->result = 0;
    }
    __atomic_store_n(j->flag, 1, __ATOMIC_RELEASE);
}

struct CondJob {
    u_cond* c;
    u_mutex* m;
    volatile u64* predicate;
    volatile u64* done;
};

void worker_cond(void* argp)
{
    CondJob* j = static_cast<CondJob*>(argp);
    u_mutex_lock(j->m);
    while (__atomic_load_n(j->predicate, __ATOMIC_ACQUIRE) == 0)
        u_cond_wait(j->c, j->m);
    u_mutex_unlock(j->m);
    __atomic_fetch_add(j->done, 1, __ATOMIC_ACQ_REL);
}

struct CondTimedWaiter {
    u_cond* c;
    u_mutex* m;
    volatile u64* predicate;
    volatile i64 result;
    volatile u64 done;
};

void worker_cond_timed(void* argp)
{
    CondTimedWaiter* j = static_cast<CondTimedWaiter*>(argp);
    u_mutex_lock(j->m);
    while (__atomic_load_n(j->predicate, __ATOMIC_ACQUIRE) == 0) {
        const int r = u_cond_timedwait(j->c, j->m, 200000UL);
        if (r == -ETIMEDOUT) {
            j->result = -ETIMEDOUT;
            u_mutex_unlock(j->m);
            __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
            return;
        }
        if (r != 0) {
            j->result = r;
            u_mutex_unlock(j->m);
            __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
            return;
        }
    }
    j->result = 0;
    u_mutex_unlock(j->m);
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
}

struct CondSignaler {
    u_cond* c;
    u_mutex* m;
    volatile u64* predicate;
};

void worker_cond_signal_later(void* argp)
{
    CondSignaler* j = static_cast<CondSignaler*>(argp);
    (void)user_nanosleep(5ull * 1000ull * 1000ull);
    u_mutex_lock(j->m);
    __atomic_store_n(j->predicate, 1, __ATOMIC_RELEASE);
    u_cond_signal(j->c);
    u_mutex_unlock(j->m);
}

struct BarrierJob {
    u_barrier* b;
    volatile u64* round_counts;
    volatile u64* total;
    int rounds;
};

void worker_barrier(void* argp)
{
    BarrierJob* j = static_cast<BarrierJob*>(argp);
    for (int r = 0; r < j->rounds; ++r) {
        u_barrier_wait(j->b);
        __atomic_fetch_add(&j->round_counts[r], 1, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(j->total, 1, __ATOMIC_ACQ_REL);
    }
}

/* ── 5. guard 并发探针 ───────────────────────────────────────────────── */

struct GuardJob {
    u_barrier* b;
    GuardObj* obj;
    GuardObjB* obj_b;
    volatile u64 ok;
};

void worker_guard(void* argp)
{
    GuardJob* j = static_cast<GuardJob*>(argp);
    u_barrier_wait(j->b);
    GuardObj& o = get_guard_obj();
    j->obj = &o;
    j->ok = (o.magic == kGuardMagic && o.v == 123) ? 1 : 0;
}

void worker_guard_b(void* argp)
{
    GuardJob* j = static_cast<GuardJob*>(argp);
    u_barrier_wait(j->b);
    GuardObjB& o = get_guard_obj_b();
    j->obj_b = &o;
    j->ok = (o.v == 77) ? 1 : 0;
}

struct GuardAbortJob {
    long long* g;
    volatile u64 acquired;
    volatile u64 result;
};

void worker_guard_abort(void* argp)
{
    GuardAbortJob* j = static_cast<GuardAbortJob*>(argp);
    const int r = __cxa_guard_acquire(j->g);
    __atomic_store_n(&j->acquired, 1, __ATOMIC_RELEASE);
    j->result = (u64)(i64)r;
    if (r != 0) __cxa_guard_release(j->g);
}

}  // namespace

extern "C" void user_main()
{
    const u64 required = user_tls_block_required();

    /* 主线程先触一次 TLS，捕获 TLS 构造/析构基准。 */
    if (g_tl_val != kTlInit) fail_now(1, "main tl init");
    const u64 base_ctor = __atomic_load_n(&g_tl_ctor_count, __ATOMIC_ACQUIRE);
    const u64 base_dtor = __atomic_load_n(&g_tl_dtor_count, __ATOMIC_ACQUIRE);
    /* 主线程不访问 g_tl_dtor_obj，基准应为 0；每个 worker 首次访问才构造。 */
    CHECK_D(base_ctor == 0 && base_dtor == 0, 2, "main tl ctor baseline",
            base_ctor);

    const u64 main_val_addr = (u64)&g_tl_val;
    const u64 main_errno_addr = (u64)__errno_location();
    const int main_errno_saved = 0x5a;
    const u64 main_val_saved = 0xa1b2c3d4UL;
    g_tl_val = main_val_saved;
    errno = main_errno_saved;

    u64 expected_ctors = base_ctor;
    u64 expected_dtors = base_dtor;

    /* ── 1. 默认 0/0 与显式尺寸 (64KiB stack / 64KiB gs) ─────────────── */
    {
        for (int mode = 0; mode < 2; ++mode) {
            TlsProbe p{};
            p.seed = 0x1000UL + (u64)mode;
            p.main_val_addr = main_val_addr;
            p.main_errno_addr = main_errno_addr;
            u_thread th{};
            const long tid =
                (mode == 0)
                    ? u_thread_create(&th, worker_tls_probe, &p, 0, 0, 0)
                    : u_thread_create(&th, worker_tls_probe, &p,
                                      64ull * 1024ull, 64ull * 1024ull, 0);
            CHECK_D(tid > 0, 10, "thread_create default/explicit", (u64)(-tid));
            CHECK_D(th.tid == tid, 11, "u_thread tid field", (u64)tid);
            const int jr = u_thread_join(&th);
            CHECK_D(jr == 0, 12, "thread_join", (u64)(-jr));
            CHECK_D(p.ok == 1, 13, "tls probe result", (u64)mode);
            CHECK_D(p.val_addr != main_val_addr, 14, "worker tls address");
            CHECK_D(p.errno_addr != main_errno_addr, 15, "worker errno address");
            CHECK_D(g_tl_val == main_val_saved, 16, "main tls changed");
            CHECK_D(errno == main_errno_saved, 17, "main errno changed");

            expected_ctors += 1;
            expected_dtors += 1;
            CHECK_D(__atomic_load_n(&g_tl_ctor_count, __ATOMIC_ACQUIRE) ==
                        expected_ctors,
                    18, "worker tl ctor count",
                    __atomic_load_n(&g_tl_ctor_count, __ATOMIC_ACQUIRE));
            CHECK_D(__atomic_load_n(&g_tl_dtor_count, __ATOMIC_ACQUIRE) ==
                        expected_dtors,
                    19, "worker tl dtor count (trampoline)",
                    __atomic_load_n(&g_tl_dtor_count, __ATOMIC_ACQUIRE));

            /* join 后再次 join 必须报 -EINVAL。 */
            CHECK(u_thread_join(&th) == -EINVAL, 20, "double join errno");
        }

        /* 参数边界：gs 过小 / stack 过小 → -EINVAL 且不泄漏。 */
        u_thread bad{};
        CHECK_D(u_thread_create(&bad, worker_inc, nullptr, 0, 16, 0) ==
                    -EINVAL,
                21, "gs_size too small");
        CHECK_D(u_thread_create(&bad, worker_inc, nullptr, 1024, 0, 0) ==
                    -EINVAL,
                22, "stack_size too small");
        CHECK_D(required > 16, 23, "tls required sanity", required);
        volatile u64 gs_exact_count = 0;
        CHECK_D(u_thread_create(&bad, worker_inc, (void*)&gs_exact_count, 0,
                                required, 0) > 0,
                24, "gs_size exactly required");
        (void)u_thread_join(&bad);
    }

    /* ── 2. 多轮 create/join（默认 8MiB × 4 + 小栈 × 12）─────────────── */
    {
        volatile u64 simple_count = 0;
        u64 expected_simple = 0;
        for (int r = 0; r < 4; ++r) {
            u_thread th{};
            const long tid =
                u_thread_create(&th, worker_inc, (void*)&simple_count,
                                0, 0, 0);
            CHECK_D(tid > 0, 30, "round default create", (u64)(-tid));
            CHECK_D(u_thread_join(&th) == 0, 31, "round default join", (u64)r);
            ++expected_simple;
        }
        for (int r = 0; r < 12; ++r) {
            u_thread th{};
            const long tid =
                u_thread_create(&th, worker_inc, (void*)&simple_count,
                                64ull * 1024ull, 64ull * 1024ull, 0);
            CHECK_D(tid > 0, 32, "round small create", (u64)(-tid));
            CHECK_D(u_thread_join(&th) == 0, 33, "round small join", (u64)r);
            ++expected_simple;
        }
        CHECK_D(__atomic_load_n(&simple_count, __ATOMIC_ACQUIRE) ==
                    expected_simple,
                34, "round thread count",
                __atomic_load_n(&simple_count, __ATOMIC_ACQUIRE));
        /* worker_inc 入口不碰 thread_local，不增加 TLS ctor/dtor 计数。 */
    }

    /* ── 3. detach：丢弃 u_thread 安全 + 二次操作报错 + sweep 回收 ──── */
    {
        DetachProbe p{};
        u_thread th{};
        const long tid = u_thread_create(&th, worker_detach_wait, &p,
                                         64ull * 1024ull, 0, 0);
        CHECK_D(tid > 0, 40, "detach create", (u64)(-tid));
        CHECK(u_thread_detach(&th) == 0, 41, "detach rc");
        CHECK(u_thread_detach(&th) == -EINVAL, 42, "double detach");
        CHECK(u_thread_join(&th) == -EINVAL, 43, "join detached");
        /* 模拟调用方丢弃/覆盖 u_thread 对象。 */
        __builtin_memset(&th, 0xaa, sizeof th);
        __atomic_store_n(&p.go, 1, __ATOMIC_RELEASE);
        CHECK_D(wait_flag(&p.done, 5000), 44, "detach thread done");

        /* 4 个 detached 线程，调用方直接丢弃 u_thread。 */
        __atomic_store_n(&g_detach_done_count, 0, __ATOMIC_RELEASE);
        for (int i = 0; i < 4; ++i) {
            u_thread d{};
            const long dtid = u_thread_create(&d, worker_detach_fast, nullptr,
                                              64ull * 1024ull, 0, 0);
            CHECK_D(dtid > 0, 45, "detach batch create", (u64)(-dtid));
            CHECK_D(u_thread_detach(&d) == 0, 46, "detach batch rc", (u64)i);
            __builtin_memset(&d, 0x55, sizeof d);
        }
        CHECK_D(wait_count(&g_detach_done_count, 4, 5000) &&
                    __atomic_load_n(&g_detach_done_count, __ATOMIC_ACQUIRE) == 4,
                47, "detach batch done",
                __atomic_load_n(&g_detach_done_count, __ATOMIC_ACQUIRE));

        /* 再 create/join 一次触发 sweep，验证控制槽可复用。 */
        volatile u64 sweep_count = 0;
        u_thread s{};
        CHECK(u_thread_create(&s, worker_inc, (void*)&sweep_count, 0, 0, 0) > 0,
              48, "post-detach create");
        CHECK(u_thread_join(&s) == 0, 49, "post-detach join");
        CHECK_D(__atomic_load_n(&sweep_count, __ATOMIC_ACQUIRE) == 1, 50,
                "post-detach worker ran",
                __atomic_load_n(&sweep_count, __ATOMIC_ACQUIRE));
    }

    /* ── 4a. u_mutex ──────────────────────────────────────────────────── */
    {
        static u_mutex m;  /* 零初始化可用，不调 init */
        volatile u64 counter = 0;
        const int kThreads = 4;
        const int kIters = 1500;
        u_thread ths[kThreads]{};
        MutexJob jobs[kThreads]{};
        for (int i = 0; i < kThreads; ++i) {
            jobs[i].m = &m;
            jobs[i].counter = &counter;
            jobs[i].iters = kIters;
            CHECK_D(u_thread_create(&ths[i], worker_mutex, &jobs[i],
                                    64ull * 1024ull, 0, 0) > 0,
                    60, "mutex worker create", (u64)i);
        }
        for (int i = 0; i < kThreads; ++i)
            CHECK_D(u_thread_join(&ths[i]) == 0, 61, "mutex worker join",
                    (u64)i);
        CHECK_D(__atomic_load_n(&counter, __ATOMIC_ACQUIRE) ==
                    (u64)(kThreads * kIters),
                62, "mutex counter invariant",
                __atomic_load_n(&counter, __ATOMIC_ACQUIRE));

        u_mutex m2{};
        u_mutex_init(&m2);
        u_mutex_lock(&m2);
        u_mutex_unlock(&m2);
    }

    /* ── 4b. u_sem ────────────────────────────────────────────────────── */
    {
        u_sem sem{};
        u_sem_init(&sem, 2);
        u_sem_wait(&sem);
        u_sem_wait(&sem);
        CHECK(u_sem_timedwait(&sem, 15000UL) == -ETIMEDOUT, 70,
              "sem timedwait timeout");
        u_sem_post(&sem);
        CHECK(u_sem_timedwait(&sem, 15000UL) == 0, 71, "sem timedwait take");
        CHECK(u_sem_timedwait(&sem, 15000UL) == -ETIMEDOUT, 72,
              "sem timedwait timeout 2");

        /* post 唤醒等待者。 */
        u_sem sem2{};
        u_sem_init(&sem2, 0);
        SemJob job{};
        volatile u64 flag = 0;
        job.s = &sem2;
        job.flag = &flag;
        job.result = -999;
        job.timed = 0;
        u_thread th{};
        CHECK(u_thread_create(&th, worker_sem, &job, 64ull * 1024ull, 0, 0) >
                  0,
              73, "sem waiter create");
        (void)user_nanosleep(10ull * 1000ull * 1000ull);
        CHECK_D(__atomic_load_n(&flag, __ATOMIC_ACQUIRE) == 0, 74,
                "sem waiter woke early");
        u_sem_post(&sem2);
        CHECK_D(u_thread_join(&th) == 0, 75, "sem waiter join");
        CHECK_D(job.result == 0 && __atomic_load_n(&flag, __ATOMIC_ACQUIRE) == 1,
                76, "sem waiter result", (u64)job.result);

        /* timedwait 被 post 唤醒。 */
        u_sem sem3{};
        u_sem_init(&sem3, 0);
        SemJob job3{};
        volatile u64 flag3 = 0;
        job3.s = &sem3;
        job3.flag = &flag3;
        job3.result = -999;
        job3.timed = 1;
        job3.timeout_us = 1000000UL;
        u_thread th3{};
        CHECK(u_thread_create(&th3, worker_sem, &job3, 64ull * 1024ull, 0, 0) >
                  0,
              77, "sem timed waiter create");
        (void)user_nanosleep(10ull * 1000ull * 1000ull);
        u_sem_post(&sem3);
        CHECK_D(u_thread_join(&th3) == 0, 78, "sem timed waiter join");
        CHECK_D(job3.result == 0, 79, "sem timed waiter result",
                (u64)job3.result);
    }

    /* ── 4c. u_cond ───────────────────────────────────────────────────── */
    {
        u_mutex cm{};
        u_cond c{};
        u_mutex_init(&cm);
        u_cond_init(&c);
        volatile u64 pred = 0;
        volatile u64 done = 0;
        CondJob job{};
        job.c = &c;
        job.m = &cm;
        job.predicate = &pred;
        job.done = &done;
        u_thread th{};
        CHECK(u_thread_create(&th, worker_cond, &job, 64ull * 1024ull, 0, 0) >
                  0,
              80, "cond waiter create");
        (void)user_nanosleep(10ull * 1000ull * 1000ull);
        CHECK_D(__atomic_load_n(&done, __ATOMIC_ACQUIRE) == 0, 81,
                "cond waiter woke early");
        u_mutex_lock(&cm);
        __atomic_store_n(&pred, 1, __ATOMIC_RELEASE);
        u_cond_signal(&c);
        u_mutex_unlock(&cm);
        CHECK_D(u_thread_join(&th) == 0, 82, "cond waiter join");
        CHECK_D(__atomic_load_n(&done, __ATOMIC_ACQUIRE) == 1, 83,
                "cond waiter done");

        /* broadcast 唤醒全部 3 个等待者。 */
        volatile u64 bpred = 0;
        volatile u64 bdone = 0;
        u_thread bths[3]{};
        CondJob bjobs[3]{};
        for (int i = 0; i < 3; ++i) {
            bjobs[i].c = &c;
            bjobs[i].m = &cm;
            bjobs[i].predicate = &bpred;
            bjobs[i].done = &bdone;
            CHECK_D(u_thread_create(&bths[i], worker_cond, &bjobs[i],
                                    64ull * 1024ull, 0, 0) > 0,
                    84, "cond broadcast waiter create", (u64)i);
        }
        (void)user_nanosleep(10ull * 1000ull * 1000ull);
        CHECK_D(__atomic_load_n(&bdone, __ATOMIC_ACQUIRE) == 0, 85,
                "cond broadcast woke early");
        u_mutex_lock(&cm);
        __atomic_store_n(&bpred, 1, __ATOMIC_RELEASE);
        u_cond_broadcast(&c);
        u_mutex_unlock(&cm);
        for (int i = 0; i < 3; ++i)
            CHECK_D(u_thread_join(&bths[i]) == 0, 86, "cond broadcast join",
                    (u64)i);
        CHECK_D(__atomic_load_n(&bdone, __ATOMIC_ACQUIRE) == 3, 87,
                "cond broadcast done count",
                __atomic_load_n(&bdone, __ATOMIC_ACQUIRE));

        /* timedwait 超时：仍持有 mutex。 */
        u_mutex_lock(&cm);
        const int tr = u_cond_timedwait(&c, &cm, 15000UL);
        CHECK_D(tr == -ETIMEDOUT, 88, "cond timedwait timeout", (u64)(i64)tr);
        u_mutex_unlock(&cm);

        /* timedwait 被 signal 唤醒。 */
        volatile u64 tpred = 0;
        CondSignaler sig{};
        sig.c = &c;
        sig.m = &cm;
        sig.predicate = &tpred;
        u_thread signer{};
        CHECK(u_thread_create(&signer, worker_cond_signal_later, &sig,
                              64ull * 1024ull, 0, 0) > 0,
              89, "cond signaler create");
        u_mutex_lock(&cm);
        int wr = 0;
        while (__atomic_load_n(&tpred, __ATOMIC_ACQUIRE) == 0) {
            wr = u_cond_timedwait(&c, &cm, 1000000UL);
            if (wr != 0) break;
        }
        u_mutex_unlock(&cm);
        CHECK_D(wr == 0, 90, "cond timedwait woken", (u64)(i64)wr);
        CHECK_D(u_thread_join(&signer) == 0, 91, "cond signaler join");

        /* cond waiter with own short timeout path returns -ETIMEDOUT. */
        volatile u64 t2pred = 0;
        CondTimedWaiter tw{};
        tw.c = &c;
        tw.m = &cm;
        tw.predicate = &t2pred;
        tw.result = 0;
        u_thread twth{};
        CHECK(u_thread_create(&twth, worker_cond_timed, &tw,
                              64ull * 1024ull, 0, 0) > 0,
              92, "cond timed waiter create");
        CHECK_D(u_thread_join(&twth) == 0, 93, "cond timed waiter join");
        CHECK_D(tw.result == -ETIMEDOUT, 94, "cond timed waiter timeout",
                (u64)(i64)tw.result);
    }

    /* ── 4d. u_barrier 多轮复用 ───────────────────────────────────────── */
    {
        constexpr int kRounds = 3;
        constexpr int kWorkers = 4;
        u_barrier b{};
        u_barrier_init(&b, (unsigned)kWorkers);
        volatile u64 round_counts[kRounds] = {0, 0, 0};
        volatile u64 total = 0;
        BarrierJob job{};
        job.b = &b;
        job.round_counts = round_counts;
        job.total = &total;
        job.rounds = kRounds;
        u_thread ths[kWorkers]{};
        for (int i = 0; i < kWorkers; ++i)
            CHECK_D(u_thread_create(&ths[i], worker_barrier, &job,
                                    64ull * 1024ull, 0, 0) > 0,
                    100, "barrier worker create", (u64)i);
        for (int i = 0; i < kWorkers; ++i)
            CHECK_D(u_thread_join(&ths[i]) == 0, 101, "barrier worker join",
                    (u64)i);
        for (int r = 0; r < kRounds; ++r)
            CHECK_D(__atomic_load_n(&round_counts[r], __ATOMIC_ACQUIRE) ==
                        (u64)kWorkers,
                    102, "barrier round count", (u64)r);
        CHECK_D(__atomic_load_n(&total, __ATOMIC_ACQUIRE) ==
                    (u64)(kRounds * kWorkers),
                103, "barrier total", __atomic_load_n(&total, __ATOMIC_ACQUIRE));
    }

    /* ── 5a. 函数内 static 并发首次进入只构造一次 ────────────────────── */
    {
        constexpr int kWorkers = 4; /* + 主线程 = 5 */
        u_barrier b{};
        u_barrier_init(&b, (unsigned)(kWorkers + 1));
        GuardJob jobs[kWorkers]{};
        u_thread ths[kWorkers]{};
        for (int i = 0; i < kWorkers; ++i) {
            jobs[i].b = &b;
            CHECK_D(u_thread_create(&ths[i], worker_guard, &jobs[i],
                                    64ull * 1024ull, 0, 0) > 0,
                    110, "guard worker create", (u64)i);
        }
        u_barrier_wait(&b);
        GuardObj& mine = get_guard_obj();
        CHECK_D(mine.magic == kGuardMagic && mine.v == 123, 111,
                "guard main view");
        for (int i = 0; i < kWorkers; ++i) {
            CHECK_D(u_thread_join(&ths[i]) == 0, 112, "guard worker join",
                    (u64)i);
            CHECK_D(jobs[i].ok == 1 && jobs[i].obj == &mine, 113,
                    "guard worker same obj", (u64)i);
        }
        CHECK_D(__atomic_load_n(&g_guard_ctor_count, __ATOMIC_ACQUIRE) == 1,
                114, "static obj ctor count",
                __atomic_load_n(&g_guard_ctor_count, __ATOMIC_ACQUIRE));

        /* 第二个不同的 static 对象也并发初始化一次。 */
        u_barrier b2{};
        u_barrier_init(&b2, 3);
        GuardJob jobs2[2]{};
        u_thread ths2[2]{};
        for (int i = 0; i < 2; ++i) {
            jobs2[i].b = &b2;
            CHECK_D(u_thread_create(&ths2[i], worker_guard_b, &jobs2[i],
                                    64ull * 1024ull, 0, 0) > 0,
                    115, "guard b worker create", (u64)i);
        }
        u_barrier_wait(&b2);
        GuardObjB& mine_b = get_guard_obj_b();
        CHECK_D(mine_b.v == 77, 116, "guard b main view");
        for (int i = 0; i < 2; ++i) {
            CHECK_D(u_thread_join(&ths2[i]) == 0, 117, "guard b worker join",
                    (u64)i);
            CHECK_D(jobs2[i].ok == 1 && jobs2[i].obj_b == &mine_b, 118,
                    "guard b worker same obj", (u64)i);
        }
        CHECK_D(__atomic_load_n(&g_guard_b_ctor_count, __ATOMIC_ACQUIRE) == 1,
                119, "static b ctor count",
                __atomic_load_n(&g_guard_b_ctor_count, __ATOMIC_ACQUIRE));
    }

    /* ── 5b. __cxa_guard_abort 复位并唤醒等待者重试 ──────────────────── */
    {
        alignas(8) static long long manual_guard = 0;
        CHECK_D((((u64)&manual_guard) & 7UL) == 0, 120,
                "manual guard alignment");
        CHECK(__cxa_guard_acquire(&manual_guard) == 1, 121,
              "manual guard acquire owner");

        GuardAbortJob job{};
        job.g = &manual_guard;
        job.acquired = 0;
        job.result = 0xffff;
        u_thread th{};
        CHECK(u_thread_create(&th, worker_guard_abort, &job,
                              64ull * 1024ull, 0, 0) > 0,
              122, "guard abort waiter create");
        (void)user_nanosleep(10ull * 1000ull * 1000ull);
        CHECK_D(__atomic_load_n(&job.acquired, __ATOMIC_ACQUIRE) == 0, 123,
                "guard waiter entered while held");

        __cxa_guard_abort(&manual_guard);
        CHECK_D(u_thread_join(&th) == 0, 124, "guard abort waiter join");
        CHECK_D(job.result == 1, 125, "guard abort waiter retried acquire",
                job.result);
        /* worker 已 release → done；新 acquire 返回 0。 */
        CHECK_D(__cxa_guard_acquire(&manual_guard) == 0, 126,
                "guard done after release");
    }

    /* 主线程自己的 g_tl_* 未被任何 worker 污染。 */
    CHECK_D(g_tl_val == main_val_saved && errno == main_errno_saved, 130,
            "main tls/errno final");

    g_expected_tl_final = expected_ctors;
    __atomic_store_n(&g_ok_to_print, 1, __ATOMIC_RELEASE);
}

__attribute__((destructor)) void usync_selftest_fini()
{
    if (__atomic_load_n(&g_ok_to_print, __ATOMIC_ACQUIRE) == 0) {
        ueprintf("[usync_selftest] FAIL code=140 fini without success\n");
        user_exit(1);
    }
    const u64 ctor = __atomic_load_n(&g_tl_ctor_count, __ATOMIC_ACQUIRE);
    const u64 dtor = __atomic_load_n(&g_tl_dtor_count, __ATOMIC_ACQUIRE);
    if (ctor != g_expected_tl_final || dtor != g_expected_tl_final) {
        ueprintf("[usync_selftest] FAIL code=141 tl ctor=%lu dtor=%lu exp=%lu\n",
                 ctor, dtor, g_expected_tl_final);
        user_exit(1);
    }
    uprintf("[usync_selftest] USYNC_SELFTEST_OK tl_ctor=%lu tl_dtor=%lu "
            "guard_ctor=%lu barrier_rounds=3\n",
            ctor, dtor,
            __atomic_load_n(&g_guard_ctor_count, __ATOMIC_ACQUIRE));
}
