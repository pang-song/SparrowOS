// kemalloc 宿主移植层：posix_memalign 页后端 + pthread_mutex + clock。
//
// 地址 -> slab/extent 的映射由核心 pagemap 维护，这里不再保留页块登记表。
// 宿主侧 irq_save/restore 为 no-op：测试环境约定不发送 kill/信号（wbs §1.2）。
//
// cpu_id：每个线程在首次调用时分配一个终生固定的 slot（0..N-1），
// 由测试程序通过 kemalloc::set_max_cpus() 约束上限；不用 sched_getcpu()
// （线程迁移会破坏 per-CPU cache 独占假设）。

#include "memory/kemalloc/port.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cstdio>

namespace kemalloc {
namespace os {

namespace {

pthread_mutex_t* mutex_of(lock_t& lock) {
    return *reinterpret_cast<pthread_mutex_t**>(lock.storage);
}

uint32_t g_next_cpu_slot = 0;
thread_local int32_t t_cpu_slot = -1;

}  // namespace

void lock_init(lock_t& lock) {
    auto* m = static_cast<pthread_mutex_t*>(::malloc(sizeof(pthread_mutex_t)));
    if (m == nullptr) {
        fatal("kemalloc host: mutex alloc failed");
    }
    if (pthread_mutex_init(m, nullptr) != 0) {
        fatal("kemalloc host: pthread_mutex_init failed");
    }
    *reinterpret_cast<pthread_mutex_t**>(lock.storage) = m;
}

void lock_acquire(lock_t& lock) { pthread_mutex_lock(mutex_of(lock)); }
void lock_release(lock_t& lock) { pthread_mutex_unlock(mutex_of(lock)); }
bool lock_try_acquire(lock_t& lock) {
    return pthread_mutex_trylock(mutex_of(lock)) == 0;
}

void* alloc_pages(size_t bytes, uint8_t align_log2) {
    size_t align = size_t{1} << align_log2;
    if (align < 4096) {
        align = 4096;
    }
    void* p = nullptr;
    if (posix_memalign(&p, align, bytes) != 0 || p == nullptr) {
        return nullptr;
    }
    return p;
}

void free_pages(void* base, size_t bytes) {
    (void)bytes;
    ::free(base);
}

uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ull +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ull;
}

namespace {
struct thread_boot {
    thread_fn fn;
    void* arg;
};

void* thread_trampoline(void* raw) {
    auto* boot = static_cast<thread_boot*>(raw);
    thread_fn fn = boot->fn;
    void* arg = boot->arg;
    ::free(boot);
    fn(arg);
    return nullptr;
}
}  // namespace

bool thread_start(thread_fn fn, void* arg, const char* name) {
    (void)name;
    if (fn == nullptr) {
        return false;
    }
    auto* boot = static_cast<thread_boot*>(::malloc(sizeof(thread_boot)));
    if (boot == nullptr) {
        return false;
    }
    boot->fn = fn;
    boot->arg = arg;
    pthread_t tid;
    if (pthread_create(&tid, nullptr, thread_trampoline, boot) != 0) {
        ::free(boot);
        return false;
    }
    pthread_detach(tid);
    return true;
}

void sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = static_cast<time_t>(us / 1000000ull);
    ts.tv_nsec = static_cast<long>((us % 1000000ull) * 1000ull);
    nanosleep(&ts, nullptr);
}

uint32_t cpu_id() {
    if (t_cpu_slot < 0) {
        t_cpu_slot = static_cast<int32_t>(__atomic_fetch_add(&g_next_cpu_slot, 1, __ATOMIC_RELAXED));
    }
    return static_cast<uint32_t>(t_cpu_slot);
}

// 假 IF：仅用于观测 guard 嵌套/失败回滚语义；不做信号屏蔽。
thread_local bool t_irq_disabled = false;

uint64_t irq_save() {
    bool prev = t_irq_disabled;
    t_irq_disabled = true;
    return prev ? 1 : 0;
}

void irq_restore(uint64_t token) { t_irq_disabled = (token != 0); }

bool irq_disabled() { return t_irq_disabled; }

void fatal(const char* msg) {
    fprintf(stderr, "[kemalloc fatal] %s\n", msg ? msg : "(null)");
    abort();
}

void log(const char* msg) {
    if (msg != nullptr) {
        fprintf(stderr, "[kemalloc] %s\n", msg);
    }
}

}  // namespace os
}  // namespace kemalloc
