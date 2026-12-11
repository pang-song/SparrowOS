// sweeper 状态机 + 后台线程循环（线程经 os::thread_start / os::sleep_us）。

#include "memory/kemalloc/sweeper.h"

#include "memory/kemalloc/bins.h"
#include "memory/kemalloc/cache.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace sweeper {

namespace {

constexpr uint64_t DEFAULT_PERIOD_US = 10000;  // 10 ms
constexpr uint64_t DEFAULT_COLD_IDLE_US = 50000;  // 50 ms
constexpr uint64_t DEFAULT_LOW_WATERMARK = 0;

uint64_t g_period_us = DEFAULT_PERIOD_US;
uint64_t g_cold_idle_us = DEFAULT_COLD_IDLE_US;
uint64_t g_low_watermark = DEFAULT_LOW_WATERMARK;

bool g_running = false;
bool g_stop = false;

uint64_t g_duration_total = 0;
uint64_t g_duration_max = 0;
uint64_t g_duration_last = 0;
uint64_t g_lock_wait_total = 0;
uint64_t g_reclaimed = 0;
uint64_t g_alloc_fail_after_sweep = 0;

void thread_body(void* arg) {
    (void)arg;
    for (;;) {
        uint64_t period = __atomic_load_n(&g_period_us, __ATOMIC_RELAXED);
        os::sleep_us(period);
        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        (void)sweep_step(os::now_us());
    }
    __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
}

}  // namespace

status start_background() {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        return status::ok;
    }
    __atomic_store_n(&g_stop, false, __ATOMIC_RELEASE);
    if (!os::thread_start(thread_body, nullptr, "kemalloc-sweeper")) {
        return status::unsupported;  // 内核侧 M2 接 creat_kthread
    }
    __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
    return status::ok;
}

status stop_background() {
    if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_stop, false, __ATOMIC_RELEASE);
        return status::ok;
    }
    __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
    // 宿主线程是 detached，用 running 标志等待它退出；不在持锁路径睡眠。
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        os::sleep_us(500);
    }
    __atomic_store_n(&g_stop, false, __ATOMIC_RELEASE);
    return status::ok;
}

bool background_active() { return __atomic_load_n(&g_running, __ATOMIC_ACQUIRE); }

void set_sweep_period_us(uint64_t us) {
    if (us == 0) {
        us = 1;
    }
    __atomic_store_n(&g_period_us, us, __ATOMIC_RELEASE);
}
void set_cold_idle_us(uint64_t us) {
    __atomic_store_n(&g_cold_idle_us, us, __ATOMIC_RELEASE);
}
void set_low_watermark_bytes(uint64_t bytes) {
    __atomic_store_n(&g_low_watermark, bytes, __ATOMIC_RELEASE);
}
uint64_t sweep_period_us() { return __atomic_load_n(&g_period_us, __ATOMIC_RELAXED); }
uint64_t cold_idle_us() { return __atomic_load_n(&g_cold_idle_us, __ATOMIC_RELAXED); }
uint64_t low_watermark_bytes() {
    return __atomic_load_n(&g_low_watermark, __ATOMIC_RELAXED);
}

step_result sweep_step(uint64_t now_us) {
    step_result r{0, 0, 0};
    uint64_t start = os::now_us();
    uint64_t cold = __atomic_load_n(&g_cold_idle_us, __ATOMIC_RELAXED);

    uint32_t cpus = kemalloc::max_cpus();
    for (uint32_t cpu = 0; cpu < cpus; ++cpu) {
        cache::cpu_cache_t* c = cache::get(cpu);
        if (c == nullptr) {
            continue;
        }
        uint64_t last = cache::last_use(c);
        if (now_us < last || now_us - last < cold) {
            continue;  // 还热
        }
        for (uint32_t ci = 0; ci < c->nclasses; ++ci) {
            void* batch[cache::BIN_CAP];
            for (;;) {
                uint32_t n = cache::drain_bin(c, ci, batch, cache::BIN_CAP);
                if (n == 0) {
                    break;
                }
                uint64_t w0 = os::now_us();
                bins::give_many(ci, batch, n);
                r.lock_wait_us += os::now_us() - w0;
                r.reclaimed += n;
            }
        }
        // 已清扫的 cache 刷新时间，避免每轮重复空扫。
        cache::touch(c);
    }

    uint64_t end = os::now_us();
    r.duration_us = end - start;
    __atomic_fetch_add(&g_duration_total, r.duration_us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_lock_wait_total, r.lock_wait_us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_reclaimed, r.reclaimed, __ATOMIC_RELAXED);
    __atomic_store_n(&g_duration_last, r.duration_us, __ATOMIC_RELAXED);
    uint64_t prev_max = __atomic_load_n(&g_duration_max, __ATOMIC_RELAXED);
    while (r.duration_us > prev_max &&
           !__atomic_compare_exchange_n(&g_duration_max, &prev_max, r.duration_us,
                                        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    return r;
}

stats_t stats() {
    uint64_t dur = __atomic_load_n(&g_duration_total, __ATOMIC_RELAXED);
    uint64_t wait = __atomic_load_n(&g_lock_wait_total, __ATOMIC_RELAXED);
    uint64_t ratio = (dur == 0) ? 0 : (wait * 1000000ull) / dur;
    return stats_t{
        dur,
        __atomic_load_n(&g_duration_max, __ATOMIC_RELAXED),
        __atomic_load_n(&g_duration_last, __ATOMIC_RELAXED),
        wait,
        ratio,
        __atomic_load_n(&g_alloc_fail_after_sweep, __ATOMIC_RELAXED),
        __atomic_load_n(&g_reclaimed, __ATOMIC_RELAXED),
    };
}

bool retry_after_alloc_failure() {
    if (!background_active()) {
        return false;
    }
    (void)sweep_step(os::now_us());
    return true;
}

void record_alloc_fail_after_sweep() {
    __atomic_fetch_add(&g_alloc_fail_after_sweep, 1, __ATOMIC_RELAXED);
}

}  // namespace sweeper
}  // namespace kemalloc
