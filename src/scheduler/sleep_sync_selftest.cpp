/* ═══════════════════════════════════════════════════════════════════════
 * sleep_sync_selftest.cpp — TEST_SYNC（ymir.mode=4）合成回归
 *
 * 只验证原语本身：FIFO 交接 / try_lock / 读者批唤醒 / 不惊群 / 计数守恒。
 * 串口标记：##SYNC_READY## / ##SYNC_PASS## / ##SYNC_FAIL:<reason>##。
 * 正常启动零调用；不依赖 RavenFS、不依赖 kshell 前端。
 * ═══════════════════════════════════════════════════════════════════════ */

#include "abi/base_types.h"
#include "Scheduler/sleep_sync_selftest.h"

#include "Scheduler/sleep_sync.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/scheduler_types.h"
#include "arch/x86_64/mem_init.h"
#include "arch/x86_64/core_hardwares/serial_port.h"   // polling_puts：直写 COM1，绕过日志开关
#include "ktime.h"
#include "log/printk.h"
#include "util/OS_utils.h"

namespace {

constexpr u32 kMaxWorkers   = 8;
constexpr u64 kPhaseBudgetUs = 20ull * 1000 * 1000;   // 单阶段 20s 上限
constexpr u64 kPollUs        = 500;

static inline u64 now_us() { return ktime::get_microsecond_stamp(); }

// TEST_SYNC 的判据必须直写 COM1：内核日志后端在 ymir 阶段不保证还往 UART 打。
static void serial_puts(const char* s)
{
    u64 n = 0;
    while (s[n]) ++n;
    polling_puts(s, n);
}

static inline u32 worker_cpu(u32 i)
{
    const u32 cpus = logical_processor_count ? logical_processor_count : 1;
    return i % cpus;
}

static bool wait_value(u64ka& v, u64 want, u64ka& abort, u64 deadline)
{
    for (;;) {
        if (v.load(atomic_memory_order::acquire) == want) return true;
        if (abort.load(atomic_memory_order::acquire)) return false;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }
}

static u64 spawn_worker(void* (*fn)(void*), void* arg, u32 cpu)
{
    kthread_creating_package p = {};
    p.func_raw   = (u64)fn;
    p.args[0]    = (u64)arg;
    p.launch_pid = cpu;
    p.name       = "sleep_sync_worker";

    int rc = 0;
    const u64 tid = creat_kthread(&p, &rc);
    if (rc < 0 || tid == INVALID_TID) return INVALID_TID;
    return tid;
}

static bool join_worker(u64 tid, u64 deadline)
{
    if (tid == INVALID_TID) return false;

    for (;;) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(tid, &zr);
        if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND) break;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }

    for (;;) {
        const int rc = release_kthread(tid);
        if (rc == 0) return true;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }
}

static bool wait_mutex_waiters(kmutex& m, u32 want, u64ka& abort, u64 deadline)
{
    for (;;) {
        if (m.waiter_count() >= want) return true;
        if (abort.load(atomic_memory_order::acquire)) return false;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }
}

static bool wait_rw_waiters(krwlock& rw, u32 want, u64ka& abort, u64 deadline)
{
    for (;;) {
        if (rw.waiter_count() >= want) return true;
        if (abort.load(atomic_memory_order::acquire)) return false;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }
}

static bool wait_sem_waiters(ksemaphore& s, u32 want, u64ka& abort, u64 deadline)
{
    for (;;) {
        if (s.waiter_count() >= want) return true;
        if (abort.load(atomic_memory_order::acquire)) return false;
        if (now_us() > deadline) return false;
        kthread_sleep_hres(kPollUs);
    }
}

// ── 1) kmutex FIFO：主线程持锁 → 按 turn 顺序把 N 个 worker 排进队列 →
//       解锁后严格按队列顺序交接。 ─────────────────────────────────────
struct mutex_fifo_ctx {
    kmutex  m;
    u64ka   turn;
    u64ka   abort;
    u64ka   order;
    u64ka   done;
    u64ka   failed;
    u32 seen[kMaxWorkers];
};

struct mutex_fifo_arg {
    mutex_fifo_ctx* ctx;
    u32        id;
};

static void* mutex_fifo_worker(void* raw)
{
    mutex_fifo_arg* a = (mutex_fifo_arg*)raw;
    mutex_fifo_ctx* c = a->ctx;

    if (!wait_value(c->turn, a->id, c->abort, now_us() + kPhaseBudgetUs))
        return nullptr;

    c->m.lock();
    const u64 slot = c->order.add_ka(1, atomic_memory_order::relaxed);
    if (slot < kMaxWorkers) c->seen[slot] = a->id;
    else                   c->failed.store(1, atomic_memory_order::release);
    c->done.add_ka(1, atomic_memory_order::release);
    c->m.unlock();
    return nullptr;
}

static const char* test_mutex_fifo()
{
    constexpr u32 n = 5;
    mutex_fifo_ctx c;
    mutex_fifo_arg a[n];
    u64 tids[n] = {};
    u32 spawned = 0;
    const u64 deadline = now_us() + kPhaseBudgetUs;

    c.m.lock();   // 主线程先持有，worker 才能排进等待队列
    for (u32 i = 0; i < n; ++i) {
        a[i].ctx = &c;
        a[i].id  = i;
        tids[i]  = spawn_worker(mutex_fifo_worker, &a[i], worker_cpu(i));
        if (tids[i] == INVALID_TID) {
            c.abort.store(1, atomic_memory_order::release);
            c.m.unlock();
            for (u32 j = 0; j < spawned; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "mutex_fifo: spawn";
        }
        ++spawned;
    }

    for (u32 i = 0; i < n; ++i) {
        c.turn.store(i, atomic_memory_order::release);
        if (!wait_mutex_waiters(c.m, i + 1, c.abort, deadline)) {
            c.abort.store(1, atomic_memory_order::release);
            c.m.unlock();
            for (u32 j = 0; j < n; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "mutex_fifo: enqueue timeout";
        }
    }
    c.m.unlock();

    bool joined = true;
    for (u32 i = 0; i < n; ++i)
        joined = join_worker(tids[i], now_us() + kPhaseBudgetUs) && joined;
    if (!joined) return "mutex_fifo: join";
    if (c.failed.load(atomic_memory_order::acquire)) return "mutex_fifo: record overflow";
    if (c.order.load(atomic_memory_order::acquire) != n) return "mutex_fifo: lost wake";
    for (u32 i = 0; i < n; ++i)
        if (c.seen[i] != i) return "mutex_fifo: not FIFO";
    return nullptr;
}

// ── 2) kmutex try_lock：持锁时 false；释放后 true。 ───────────────────
struct mutex_try_ctx {
    kmutex m;
    u64ka  stage;
    u64ka  abort;
    u64ka  r1;
    u64ka  r2;
};

static void* mutex_try_worker(void* raw)
{
    mutex_try_ctx* c = (mutex_try_ctx*)raw;

    if (!wait_value(c->stage, 1, c->abort, now_us() + kPhaseBudgetUs))
        return nullptr;
    c->r1.store(c->m.try_lock() ? 1u : 0u, atomic_memory_order::release);
    c->stage.store(2, atomic_memory_order::release);

    if (!wait_value(c->stage, 3, c->abort, now_us() + kPhaseBudgetUs))
        return nullptr;
    const bool got = c->m.try_lock();
    c->r2.store(got ? 1u : 0u, atomic_memory_order::release);
    if (got) c->m.unlock();
    c->stage.store(4, atomic_memory_order::release);
    return nullptr;
}

static const char* test_mutex_try()
{
    mutex_try_ctx c;
    const u64 deadline = now_us() + kPhaseBudgetUs;

    c.m.lock();
    const u64 tid = spawn_worker(mutex_try_worker, &c, 0);
    if (tid == INVALID_TID) {
        c.m.unlock();
        return "mutex_try: spawn";
    }

    c.stage.store(1, atomic_memory_order::release);
    if (!wait_value(c.stage, 2, c.abort, deadline)) {
        c.abort.store(1, atomic_memory_order::release);
        c.m.unlock();
        (void)join_worker(tid, now_us() + kPhaseBudgetUs);
        return "mutex_try: first stage timeout";
    }
    if (c.r1.load(atomic_memory_order::acquire) != 0) {
        c.abort.store(1, atomic_memory_order::release);
        c.m.unlock();
        (void)join_worker(tid, now_us() + kPhaseBudgetUs);
        return "mutex_try: try_lock succeeded while held";
    }

    c.m.unlock();
    c.stage.store(3, atomic_memory_order::release);
    if (!wait_value(c.stage, 4, c.abort, deadline)) {
        c.abort.store(1, atomic_memory_order::release);
        (void)join_worker(tid, now_us() + kPhaseBudgetUs);
        return "mutex_try: second stage timeout";
    }
    if (!join_worker(tid, now_us() + kPhaseBudgetUs)) return "mutex_try: join";
    if (c.r2.load(atomic_memory_order::acquire) != 1) return "mutex_try: try_lock failed after release";
    return nullptr;
}

// ── 3) krwlock FIFO：R R W R W R 排队；连续读者批唤醒，写者单个交接。 ─
struct rw_fifo_ctx {
    krwlock  rw;
    u64ka    turn;
    u64ka    abort;
    u64ka    order;
    u64ka    done;
    u64ka    failed;
    u8  kind[kMaxWorkers];
    u32 seen[kMaxWorkers];
};

struct rw_fifo_arg {
    rw_fifo_ctx* ctx;
    u32     id;
};

static void rw_record(rw_fifo_ctx* c, u32 id)
{
    const u64 slot = c->order.add_ka(1, atomic_memory_order::relaxed);
    if (slot < kMaxWorkers) c->seen[slot] = id;
    else                   c->failed.store(1, atomic_memory_order::release);
}

static void* rw_fifo_worker(void* raw)
{
    rw_fifo_arg* a = (rw_fifo_arg*)raw;
    rw_fifo_ctx* c = a->ctx;

    if (!wait_value(c->turn, a->id, c->abort, now_us() + kPhaseBudgetUs))
        return nullptr;

    if (c->kind[a->id] == 0) {
        c->rw.lock_shared();
        rw_record(c, a->id);
        c->rw.unlock_shared();
    } else {
        c->rw.lock();
        rw_record(c, a->id);
        c->rw.unlock();
    }
    c->done.add_ka(1, atomic_memory_order::release);
    return nullptr;
}

static const char* test_rw_fifo()
{
    constexpr u32 n = 6;
    // 0..1 连续读者（应批唤醒），2 写者，3 读者，4 写者，5 读者
    const u8 kinds[n] = {0, 0, 1, 0, 1, 0};

    rw_fifo_ctx c;
    rw_fifo_arg a[n];
    u64 tids[n] = {};
    const u64 deadline = now_us() + kPhaseBudgetUs;

    for (u32 i = 0; i < n; ++i) c.kind[i] = kinds[i];

    c.rw.lock();   // 主线程持写锁
    for (u32 i = 0; i < n; ++i) {
        a[i].ctx = &c;
        a[i].id  = i;
        tids[i]  = spawn_worker(rw_fifo_worker, &a[i], worker_cpu(i));
        if (tids[i] == INVALID_TID) {
            c.abort.store(1, atomic_memory_order::release);
            c.rw.unlock();
            for (u32 j = 0; j < i; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "rw_fifo: spawn";
        }
    }

    for (u32 i = 0; i < n; ++i) {
        c.turn.store(i, atomic_memory_order::release);
        if (!wait_rw_waiters(c.rw, i + 1, c.abort, deadline)) {
            c.abort.store(1, atomic_memory_order::release);
            c.rw.unlock();
            for (u32 j = 0; j < n; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "rw_fifo: enqueue timeout";
        }
    }
    c.rw.unlock();

    bool joined = true;
    for (u32 i = 0; i < n; ++i)
        joined = join_worker(tids[i], now_us() + kPhaseBudgetUs) && joined;
    if (!joined) return "rw_fifo: join";
    if (c.failed.load(atomic_memory_order::acquire)) return "rw_fifo: record overflow";
    if (c.order.load(atomic_memory_order::acquire) != n) return "rw_fifo: lost wake";

    // 按 FIFO + 连续读者批校验：seen[] 是记录顺序（不是完成顺序）。
    u32 next = 0;
    for (u32 i = 0; i < n;) {
        if (kinds[i] == 0) {
            u32 j = i;
            while (j < n && kinds[j] == 0) ++j;
            const u32 width = j - i;
            for (u32 k = i; k < j; ++k) {
                if (c.seen[k] < next || c.seen[k] >= next + width)
                    return "rw_fifo: reader batch order";
            }
            next += width;
            i = j;
        } else {
            if (c.seen[i] != next) return "rw_fifo: writer order";
            ++next;
            ++i;
        }
    }
    return nullptr;
}

// ── 4) ksemaphore FIFO：N 个等待者先排齐，再逐个 post，必须按队首交接。 ─
struct sem_fifo_ctx {
    ksemaphore sem;
    u64ka      turn;
    u64ka      abort;
    u64ka      order;
    u64ka      done;
    u64ka      failed;
    u32   seen[kMaxWorkers];
};

struct sem_fifo_arg {
    sem_fifo_ctx* ctx;
    u32      id;
};

static void* sem_fifo_worker(void* raw)
{
    sem_fifo_arg* a = (sem_fifo_arg*)raw;
    sem_fifo_ctx* c = a->ctx;

    if (!wait_value(c->turn, a->id, c->abort, now_us() + kPhaseBudgetUs))
        return nullptr;

    c->sem.wait();   // count 初始 0，全部阻塞
    const u64 slot = c->order.add_ka(1, atomic_memory_order::relaxed);
    if (slot < kMaxWorkers) c->seen[slot] = a->id;
    else                   c->failed.store(1, atomic_memory_order::release);
    c->done.add_ka(1, atomic_memory_order::release);
    return nullptr;
}

static const char* test_sem_fifo()
{
    constexpr u32 n = 4;
    sem_fifo_ctx c;
    sem_fifo_arg a[n];
    u64 tids[n] = {};
    const u64 deadline = now_us() + kPhaseBudgetUs;

    for (u32 i = 0; i < n; ++i) {
        a[i].ctx = &c;
        a[i].id  = i;
        tids[i]  = spawn_worker(sem_fifo_worker, &a[i], worker_cpu(i));
        if (tids[i] == INVALID_TID) {
            c.abort.store(1, atomic_memory_order::release);
            for (u32 j = 0; j < i; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "sem_fifo: spawn";
        }
    }

    for (u32 i = 0; i < n; ++i) {
        c.turn.store(i, atomic_memory_order::release);
        if (!wait_sem_waiters(c.sem, i + 1, c.abort, deadline)) {
            c.abort.store(1, atomic_memory_order::release);
            for (u32 j = 0; j < n; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "sem_fifo: enqueue timeout";
        }
    }

    for (u32 k = 0; k < n; ++k) {
        c.sem.post(1);
        // 等这次交接的 worker 真正记录后再 post 下一张，保证顺序可判。
        for (;;) {
            if (c.done.load(atomic_memory_order::acquire) >= k + 1) break;
            if (c.abort.load(atomic_memory_order::acquire) ||
                now_us() > deadline) {
                c.abort.store(1, atomic_memory_order::release);
                for (u32 j = 0; j < n; ++j)
                    (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
                return "sem_fifo: wake timeout";
            }
            kthread_sleep_hres(kPollUs);
        }
    }

    bool joined = true;
    for (u32 i = 0; i < n; ++i)
        joined = join_worker(tids[i], now_us() + kPhaseBudgetUs) && joined;
    if (!joined) return "sem_fifo: join";
    if (c.failed.load(atomic_memory_order::acquire)) return "sem_fifo: record overflow";
    if (c.order.load(atomic_memory_order::acquire) != n) return "sem_fifo: lost wake";
    for (u32 i = 0; i < n; ++i)
        if (c.seen[i] != i) return "sem_fifo: not FIFO";
    return nullptr;
}

// ── 5) 压力：mutex 计数 / rw 读写不重叠 / sem 计数守恒。 ────────────
struct stress_ctx {
    kmutex     m;
    krwlock    rw;
    ksemaphore sem{1};
    u64ka      abort;
    u64ka      done;
    u64ka      failed;
    u64ka      readers_active;
    u64ka      writer_flag;
    u64   m_counter = 0;
    u64   sem_counter = 0;
    u32   n = 0;
    u32   iters = 0;
};

struct stress_arg {
    stress_ctx* ctx;
    u32    id;
};

static void* stress_worker(void* raw)
{
    stress_arg* a = (stress_arg*)raw;
    stress_ctx* c = a->ctx;

    for (u32 i = 0; i < c->iters; ++i) {
        {
            kmutex_guard g(c->m);
            c->m_counter++;
        }

        if (a->id & 1u) {
            krwlock_shared_guard g(c->rw);
            c->readers_active.add_ka(1, atomic_memory_order::acq_rel);
            if (c->writer_flag.load(atomic_memory_order::acquire))
                c->failed.store(1, atomic_memory_order::release);
            c->readers_active.sub_ka(1, atomic_memory_order::acq_rel);
        } else {
            krwlock_unique_guard g(c->rw);
            if (c->readers_active.load(atomic_memory_order::acquire) != 0)
                c->failed.store(1, atomic_memory_order::release);
            c->writer_flag.store(1, atomic_memory_order::release);
            if (c->readers_active.load(atomic_memory_order::acquire) != 0)
                c->failed.store(1, atomic_memory_order::release);
            c->writer_flag.store(0, atomic_memory_order::release);
        }

        {
            ksemaphore_guard g(c->sem);
            c->sem_counter++;
        }
    }
    c->done.add_ka(1, atomic_memory_order::release);
    return nullptr;
}

static const char* test_stress()
{
    stress_ctx c;
    const u32 cpus = logical_processor_count ? logical_processor_count : 1;
    c.n = (cpus >= 4) ? 4u : (cpus < 2 ? 2u : cpus);
    c.iters = 200;
    if (c.n > kMaxWorkers) c.n = kMaxWorkers;

    stress_arg a[kMaxWorkers];
    u64 tids[kMaxWorkers] = {};
    for (u32 i = 0; i < c.n; ++i) {
        a[i].ctx = &c;
        a[i].id  = i;
        tids[i]  = spawn_worker(stress_worker, &a[i], worker_cpu(i));
        if (tids[i] == INVALID_TID) {
            c.abort.store(1, atomic_memory_order::release);
            for (u32 j = 0; j < i; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "stress: spawn";
        }
    }

    const u64 deadline = now_us() + kPhaseBudgetUs;
    for (;;) {
        if (c.done.load(atomic_memory_order::acquire) >= c.n) break;
        if (now_us() > deadline) {
            c.abort.store(1, atomic_memory_order::release);
            for (u32 j = 0; j < c.n; ++j)
                (void)join_worker(tids[j], now_us() + kPhaseBudgetUs);
            return "stress: timeout";
        }
        kthread_sleep_hres(kPollUs);
    }

    bool joined = true;
    for (u32 i = 0; i < c.n; ++i)
        joined = join_worker(tids[i], now_us() + kPhaseBudgetUs) && joined;
    if (!joined) return "stress: join";
    if (c.failed.load(atomic_memory_order::acquire)) return "stress: rw overlap";
    if (c.readers_active.load(atomic_memory_order::acquire) != 0) return "stress: reader leak";
    if (c.m_counter   != (u64)c.n * c.iters) return "stress: mutex count";
    if (c.sem_counter != (u64)c.n * c.iters) return "stress: sem count";
    return nullptr;
}

} // namespace

void sleep_sync_selftest()
{
    serial_puts("##SYNC_READY##\r\n");

    const char* fail = test_mutex_fifo();
    if (!fail) fail = test_mutex_try();
    if (!fail) fail = test_rw_fifo();
    if (!fail) fail = test_sem_fifo();
    if (!fail) fail = test_stress();

    if (fail) {
        serial_puts("##SYNC_FAIL:");
        serial_puts(fail);
        serial_puts("##\r\n");
    } else {
        serial_puts("##SYNC_PASS##\r\n");
    }
}
