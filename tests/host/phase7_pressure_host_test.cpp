// phase7_pressure_host_test.cpp — 0.2.3 阶段 7 R4：水位计算/压力等待/唤醒不丢
//
// 覆盖：
//   · vm_watermark_compute：10/20 缺省、小容量保底（low>=1, high>=low+1）、
//     非法 pct / low>=high 拒绝；
//   · vm_pressure_init：从 FPA total_pages 计算 low/high（boot.cfg 缺失回退）；
//   · vm_pressure_notify_if_low：free>low 不 bump/不唤醒；free<=low 才 bump
//     seq 并 pop/flush；
//   · 真实阻塞版 block_if_equal（host 桩 cv）：等待者睡下后被 notify 唤醒、
//     无丢唤醒（先 notify 后 wait 也能立刻看到低水位/seq 变化）。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "memory/vm_pressure.h"

extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_block_if_equal_timeouts;
extern uint64_t g_host_block_if_equal_sleep_entries;
extern bool g_host_block_if_equal_blocking;
extern void host_fake_as_reset();

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* what)
{
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL: %s\n", what);
    }
}

void test_watermark_compute()
{
    uint64_t lo = 0, hi = 0;
    check(vm_watermark_compute(10000, 10, 20, &lo, &hi) == 0 &&
              lo == 1000 && hi == 2000,
          "10%/20% of 10000 pages");
    check(vm_watermark_compute(5, 10, 20, &lo, &hi) == 0 &&
              lo == 1 && hi == 2,
          "small total keeps low>=1, high>=low+1");
    lo = 123; hi = 456;
    check(vm_watermark_compute(1000, 20, 10, &lo, &hi) < 0 &&
              lo == 123 && hi == 456,
          "low_pct>=high_pct rejected without touching out");
    check(vm_watermark_compute(1000, 0, 20, &lo, &hi) < 0,
          "low_pct=0 rejected");
    check(vm_watermark_compute(1000, 10, 100, &lo, &hi) < 0,
          "high_pct=100 rejected");
    check(vm_watermark_compute(1000, 10, 20, nullptr, &hi) < 0,
          "null out rejected");
}

void test_init_and_notify()
{
    g_host_fpa_total_pages = 10000;
    g_host_fpa_free_pages = 5000;
    vm_pressure_test_reset();
    vm_pressure_init();
    check(vm_pressure_ready(), "vm_pressure_init publishes state");
    vm_watermark_config wm{};
    vm_pressure_get(&wm);
    check(wm.total_pages == 10000 && wm.low_pages == 1000 &&
              wm.high_pages == 2000 && wm.low_pct == 10 && wm.high_pct == 20,
          "default 10/20 watermarks computed from FPA total pages");
    check(vm_pressure_low_pages() == 1000 &&
              vm_pressure_high_pages() == 2000,
          "low/high accessors match config");

    const uint64_t seq0 = vm_pressure_seq_snapshot();
    const uint64_t pop0 = __atomic_load_n(&g_host_bq_pop_all_calls,
                                           __ATOMIC_RELAXED);
    g_host_fpa_free_pages = 5000; /* 高于 low */
    vm_pressure_notify_if_low();
    check(vm_pressure_seq_snapshot() == seq0,
          "notify above low does not bump seq");
    check(__atomic_load_n(&g_host_bq_pop_all_calls, __ATOMIC_RELAXED) == pop0,
          "notify above low does not pop queue");

    g_host_fpa_free_pages = 1000; /* == low 触发 */
    vm_pressure_notify_if_low();
    check(vm_pressure_seq_snapshot() == seq0 + 1,
          "notify at low bumps seq once");
    check(__atomic_load_n(&g_host_bq_pop_all_calls, __ATOMIC_RELAXED) > pop0,
          "notify at low pops wait queue");
}

void test_wait_wakeup_no_lost()
{
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 10000;
    g_host_fpa_free_pages = 5000;
    vm_pressure_init();
    g_host_block_if_equal_blocking = true;
    __atomic_store_n(&g_host_block_if_equal_timeouts, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_block_if_equal_sleep_entries, 0,
                     __ATOMIC_RELAXED);

    /* 1) 等待者睡在 wait_low；alloc 通知（free<=low）必须唤醒且无超时。 */
    g_host_fpa_free_pages = 1500; /* > low=1000 */
    std::atomic<bool> done{false};
    std::thread waiter([&]() {
        vm_pressure_wait_low();
        done.store(true);
    });
    for (int i = 0; i < 1000; ++i) {
        if (__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                            __ATOMIC_RELAXED) > 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                          __ATOMIC_RELAXED) > 0,
          "waiter blocked in block_if_equal");
    g_host_fpa_free_pages = 900; /* <= low */
    vm_pressure_notify_if_low();
    waiter.join();
    check(done.load(), "waiter woke after low-water notify");
    check(__atomic_load_n(&g_host_block_if_equal_timeouts,
                          __ATOMIC_RELAXED) == 0,
          "no block_if_equal timeout (wakeup not lost)");

    /* 2) 先 notify 后进入 wait：free 已低，wait_low 直接返回不睡死。 */
    g_host_fpa_free_pages = 500;
    vm_pressure_notify_if_low();
    const uint64_t sleep_before =
        __atomic_load_n(&g_host_block_if_equal_sleep_entries,
                        __ATOMIC_RELAXED);
    vm_pressure_wait_low();
    check(__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                          __ATOMIC_RELAXED) == sleep_before,
          "wait_low sees free<=low immediately (no lost wake window)");

    g_host_block_if_equal_blocking = false;
}

} // namespace

int main()
{
    host_fake_as_reset();
    test_watermark_compute();
    test_init_and_notify();
    test_wait_wakeup_no_lost();
    std::printf("##PHASE7_PRESSURE_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
