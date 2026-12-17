/*
 * userland/0.1/runtime/sync.cpp —— W6 同步原语实现（u_mutex/u_cond/u_sem/u_barrier）
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3。
 * 契约与超时语义见 include/user_sync.h 头注（内部 API，不冻结 ABI）。
 * 实现只用 user_futex_wait/wake + __atomic_*；零初始化可用；不分配；
 * 无全局构造/函数内静态。
 */

#include "user_sync.h"
#include "user_futex.h"
#include "user_errno.h"

using u64 = unsigned long;

/* ── u_mutex ─────────────────────────────────────────────────────────── */

extern "C" void u_mutex_init(u_mutex* m)
{
    if (m == nullptr) return;
    __atomic_store_n(&m->state, 0, __ATOMIC_RELEASE);
}

extern "C" void u_mutex_lock(u_mutex* m)
{
    u64 c = 0;
    if (__atomic_compare_exchange_n(&m->state, &c, 1, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    if (c != 2)
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        (void)user_futex_wait((u64)&m->state, 2, 0);
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
}

extern "C" void u_mutex_unlock(u_mutex* m)
{
    if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2)
        (void)user_futex_wake((u64)&m->state, 1);
}

/* ── u_cond ──────────────────────────────────────────────────────────── */

extern "C" void u_cond_init(u_cond* c)
{
    if (c == nullptr) return;
    __atomic_store_n(&c->seq, 0, __ATOMIC_RELEASE);
}

extern "C" void u_cond_wait(u_cond* c, u_mutex* m)
{
    const u64 seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
    u_mutex_unlock(m);
    for (;;) {
        const long r = user_futex_wait((u64)&c->seq, seq, 0);
        if (r == 0 || r == -EAGAIN) break;
        if (r == -EINTR) continue;
        break;
    }
    u_mutex_lock(m);
}

extern "C" int u_cond_timedwait(u_cond* c, u_mutex* m, unsigned long timeout_us)
{
    const u64 seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
    u_mutex_unlock(m);

    int rc = 0;
    for (;;) {
        const long r = user_futex_wait((u64)&c->seq, seq, timeout_us);
        if (r == 0) {
            rc = 0;
            break;
        }
        if (r == -EAGAIN) {
            rc = 0;             /* 序列号在睡眠前已变：视为已唤醒 */
            break;
        }
        if (r == -ETIMEDOUT) {
            /* 超时与 signal 并发：以序列号为准，已变则算唤醒。 */
            rc = (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) != seq)
                     ? 0
                     : -ETIMEDOUT;
            break;
        }
        if (r == -EINTR) continue;
        rc = (int)r;
        break;
    }
    u_mutex_lock(m);
    return rc;
}

extern "C" void u_cond_signal(u_cond* c)
{
    (void)__atomic_fetch_add(&c->seq, 1, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)&c->seq, 1);
}

extern "C" void u_cond_broadcast(u_cond* c)
{
    (void)__atomic_fetch_add(&c->seq, 1, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)&c->seq, ~0UL);
}

/* ── u_sem ───────────────────────────────────────────────────────────── */

extern "C" void u_sem_init(u_sem* s, unsigned count)
{
    if (s == nullptr) return;
    __atomic_store_n(&s->count, (u64)count, __ATOMIC_RELEASE);
}

static int sem_try_take(u_sem* s)
{
    u64 v = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
    while (v > 0) {
        if (__atomic_compare_exchange_n(&s->count, &v, v - 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return 1;
    }
    return 0;
}

extern "C" void u_sem_wait(u_sem* s)
{
    for (;;) {
        if (sem_try_take(s)) return;
        const long r = user_futex_wait((u64)&s->count, 0, 0);
        if (r == 0 || r == -EAGAIN || r == -EINTR) continue;
        /* 其他底层错误：继续重试谓词，不误报成功也不忙转（错误极少见）。 */
    }
}

extern "C" int u_sem_timedwait(u_sem* s, unsigned long timeout_us)
{
    for (;;) {
        if (sem_try_take(s)) return 0;
        const long r = user_futex_wait((u64)&s->count, 0, timeout_us);
        if (r == 0 || r == -EAGAIN) continue;
        if (r == -ETIMEDOUT) {
            if (sem_try_take(s)) return 0;
            return -ETIMEDOUT;
        }
        if (r == -EINTR) continue;
        return (int)r;
    }
}

extern "C" void u_sem_post(u_sem* s)
{
    (void)__atomic_fetch_add(&s->count, 1, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)&s->count, 1);
}

/* ── u_barrier ───────────────────────────────────────────────────────── */

extern "C" void u_barrier_init(u_barrier* b, unsigned n)
{
    if (b == nullptr) return;
    __atomic_store_n(&b->gen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&b->arrived, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&b->total, n == 0 ? 1ul : (u64)n, __ATOMIC_RELEASE);
}

extern "C" void u_barrier_wait(u_barrier* b)
{
    const u64 gen = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
    const u64 total = __atomic_load_n(&b->total, __ATOMIC_RELAXED);
    const u64 arrived =
        __atomic_add_fetch(&b->arrived, 1, __ATOMIC_ACQ_REL);

    if (arrived >= total) {
        __atomic_store_n(&b->arrived, 0, __ATOMIC_RELEASE);
        (void)__atomic_add_fetch(&b->gen, 1, __ATOMIC_RELEASE);
        (void)user_futex_wake((u64)&b->gen, ~0UL);
        return;
    }

    for (;;) {
        if (__atomic_load_n(&b->gen, __ATOMIC_ACQUIRE) != gen) return;
        const long r = user_futex_wait((u64)&b->gen, gen, 0);
        if (r == 0 || r == -EAGAIN || r == -EINTR) continue;
        /* 其他错误继续重查代数；不忙转的保证依赖 futex 正常返回。 */
    }
}
