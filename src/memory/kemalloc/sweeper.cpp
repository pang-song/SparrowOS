// sweeper 状态机 + 后台线程循环（定案 A：事件阻塞，无周期、无超时）。

#include "abi/base_types.h"
#include "memory/kemalloc/sweeper.h"

#include "memory/kemalloc/bins.h"
#include "memory/kemalloc/cache.h"
#include "memory/kemalloc/extent.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace sweeper {

namespace {

constexpr u64 DEFAULT_PERIOD_US = 0;         // 定案 A：无周期
constexpr u64 DEFAULT_COLD_IDLE_US = 50000;   // 50 ms
constexpr u64 DEFAULT_EXTENT_IDLE_US = 1000000;  // 1 s
constexpr u64 DEFAULT_LOW_WATERMARK = 0;

u64 g_period_us = DEFAULT_PERIOD_US;
u64 g_cold_idle_us = DEFAULT_COLD_IDLE_US;
u64 g_extent_idle_us = DEFAULT_EXTENT_IDLE_US;
u64 g_low_watermark = DEFAULT_LOW_WATERMARK;

bool g_running = false;
bool g_stop = false;
bool g_pending = false;
bool g_event_ready = false;
os::event_t g_event;
os::thread_handle g_handle = nullptr;
u64 g_last_notify_us = 0;

u64 g_duration_total = 0;
u64 g_duration_max = 0;
u64 g_duration_last = 0;
u64 g_lock_wait_total = 0;
u64 g_reclaimed = 0;
u64 g_extent_reclaimed = 0;
u64 g_alloc_fail_after_sweep = 0;

void thread_body(void* arg) {
    (void)arg;
    for (;;) {
        // 先取 seq 再查 stop：若 stop+wake 发生在取 seq 之前，这里能直接看到；
        // 若发生在之后，seq 已变，event_wait 立即返回。两者都不会漏唤醒。
        u64 seen = os::event_seq(g_event);
        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        bool had_pending = __atomic_exchange_n(&g_pending, false, __ATOMIC_ACQ_REL);
        if (!had_pending) {
            os::event_wait(g_event, seen);
        }
        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        __atomic_store_n(&g_pending, false, __ATOMIC_RELEASE);
        (void)sweep_step(os::now_us());
    }
    __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
}

}  // namespace

status start_background() {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        return status::ok;
    }
    if (!g_event_ready) {
        os::event_init(g_event);
        g_event_ready = true;
    }
    __atomic_store_n(&g_stop, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pending, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_last_notify_us, os::now_us(), __ATOMIC_RELEASE);
    g_handle = nullptr;
    if (!os::thread_start(thread_body, nullptr, "kemalloc-sweeper", &g_handle)) {
        return status::unsupported;
    }
    __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
    return status::ok;
}

status stop_background() {
    if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        return status::ok;
    }
    __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
    os::event_wake(g_event);
    if (g_handle != nullptr) {
        os::thread_join(g_handle);  // 宿主：真 join
        g_handle = nullptr;
        __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
    }
    // 内核侧不可 join（常驻线程）：stop 只确保下一次被唤醒后退出。
    return status::ok;
}

bool background_active() { return __atomic_load_n(&g_running, __ATOMIC_ACQUIRE); }

void set_sweep_period_us(u64 us) { __atomic_store_n(&g_period_us, us, __ATOMIC_RELEASE); }
void set_cold_idle_us(u64 us) { __atomic_store_n(&g_cold_idle_us, us, __ATOMIC_RELEASE); }
void set_low_watermark_bytes(u64 bytes) {
    __atomic_store_n(&g_low_watermark, bytes, __ATOMIC_RELEASE);
}
void set_extent_idle_us(u64 us) { __atomic_store_n(&g_extent_idle_us, us, __ATOMIC_RELEASE); }
u64 sweep_period_us() { return __atomic_load_n(&g_period_us, __ATOMIC_RELAXED); }
u64 cold_idle_us() { return __atomic_load_n(&g_cold_idle_us, __ATOMIC_RELAXED); }
u64 low_watermark_bytes() {
    return __atomic_load_n(&g_low_watermark, __ATOMIC_RELAXED);
}
u64 extent_idle_us() { return __atomic_load_n(&g_extent_idle_us, __ATOMIC_RELAXED); }

void notify_pressure() {
    bool was = __atomic_exchange_n(&g_pending, true, __ATOMIC_ACQ_REL);
    if (!was) {
        os::event_wake(g_event);
    }
}

void maybe_notify_slow_path() {
    if (!background_active() || !extent::has_free()) {
        return;
    }
    u64 now = os::now_us();
    u64 last = __atomic_load_n(&g_last_notify_us, __ATOMIC_RELAXED);
    u64 idle = extent_idle_us();
    if (now >= last && now - last < idle) {
        return;
    }
    __atomic_store_n(&g_last_notify_us, now, __ATOMIC_RELEASE);
    notify_pressure();
}

step_result sweep_step(u64 now_us) {
    step_result r{0, 0, 0, 0, 0};
    u64 start = os::now_us();
    u64 cold = __atomic_load_n(&g_cold_idle_us, __ATOMIC_RELAXED);

    u32 cpus = kemalloc::max_cpus();
    for (u32 cpu = 0; cpu < cpus; ++cpu) {
        cache::cpu_cache_t* c = cache::get(cpu);
        if (c == nullptr) {
            continue;
        }
        u64 last = cache::last_use(c);
        if (now_us < last || now_us - last < cold) {
            continue;  // 还热
        }
        for (u32 ci = 0; ci < c->nclasses; ++ci) {
            void* batch[cache::BIN_CAP];
            for (;;) {
                u32 n = cache::drain_bin(c, ci, batch, cache::BIN_CAP);
                if (n == 0) {
                    break;
                }
                u64 w0 = os::now_us();
                bins::give_many(ci, batch, n);
                r.lock_wait_us += os::now_us() - w0;
                r.reclaimed += n;
            }
        }
        cache::touch(c);
    }

    // extent 空闲老化归还（阈值独立；默认比 cache 冷判长）。
    u64 idle = __atomic_load_n(&g_extent_idle_us, __ATOMIC_RELAXED);
    extent::sweep_result er{};
    u64 w0 = os::now_us();
    extent::sweep_idle(now_us, idle, er);
    r.lock_wait_us += os::now_us() - w0;
    r.extent_spans = er.spans;
    r.extent_pages = er.pages;

    u64 end = os::now_us();
    r.duration_us = end - start;
    __atomic_fetch_add(&g_duration_total, r.duration_us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_lock_wait_total, r.lock_wait_us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_reclaimed, r.reclaimed, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_extent_reclaimed, er.spans, __ATOMIC_RELAXED);
    __atomic_store_n(&g_duration_last, r.duration_us, __ATOMIC_RELAXED);
    u64 prev_max = __atomic_load_n(&g_duration_max, __ATOMIC_RELAXED);
    while (r.duration_us > prev_max &&
           !__atomic_compare_exchange_n(&g_duration_max, &prev_max, r.duration_us,
                                        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    return r;
}

stats_t stats() {
    u64 dur = __atomic_load_n(&g_duration_total, __ATOMIC_RELAXED);
    u64 wait = __atomic_load_n(&g_lock_wait_total, __ATOMIC_RELAXED);
    u64 ratio = (dur == 0) ? 0 : (wait * 1000000ull) / dur;
    return stats_t{
        dur,
        __atomic_load_n(&g_duration_max, __ATOMIC_RELAXED),
        __atomic_load_n(&g_duration_last, __ATOMIC_RELAXED),
        wait,
        ratio,
        __atomic_load_n(&g_alloc_fail_after_sweep, __ATOMIC_RELAXED),
        __atomic_load_n(&g_reclaimed, __ATOMIC_RELAXED),
        __atomic_load_n(&g_extent_reclaimed, __ATOMIC_RELAXED),
    };
}

bool retry_after_alloc_failure() {
    if (!background_active()) {
        return false;
    }
    notify_pressure();  // 让后台也接手
    (void)sweep_step(os::now_us());
    return true;
}

void record_alloc_fail_after_sweep() {
    __atomic_fetch_add(&g_alloc_fail_after_sweep, 1, __ATOMIC_RELAXED);
}

}  // namespace sweeper
}  // namespace kemalloc
