#include "ummu/kswapd.h"

#include <cerrno>

#include "memory/FreePagesAllocator.h"
#include "memory/vm_pressure.h"
#include "memory/vm_stat.h"
#include "ummu/ummu.h"
#include "Scheduler/kthread_abi.h"
#include "util/lock.h"

#ifdef KERNEL_MODE
#include "log/printk.h"
#endif

namespace {

/* 全局轮转游标：kswapd 单线程唯一使用者；测试 reset 复位。 */
ummu_tree_cursor g_tree_cursor;

/* 进度观测：全部原子，允许 kshell/宿主测试并发只读。 */
struct kswapd_counters {
    uint64_t running;
    uint64_t wakeups;
    uint64_t rounds;
    uint64_t batches;
    uint64_t host_calls;
    uint64_t reclaimed_pages;
    uint64_t empty_skips;
};

kswapd_counters g_kstat = {};
uint8_t g_started = 0;

/* 实现层可调常量（执行计划 §2.2：固定批次大小属实现细节）。 */
constexpr uint32_t kHostBatch = 8;            /* 每次树注册表快照宿主上限 */
constexpr uint32_t kBatchPages = 32;          /* 单次 mem_wiring 全局缺口上限 */
constexpr uint32_t kSkipCap = 16;             /* 本轮跳过树记录表上限 */
constexpr uint32_t kMaxBatchesPerRotation = 128;
constexpr uint32_t kMaxRotationsPerCycle = 4;
constexpr uint32_t kEmptyScanChunks = 8;      /* scanned_chunks >= 此值且回收 0 = 空转树 */

inline void stat_add(uint64_t* p, uint64_t n)
{
    if (n != 0) __atomic_add_fetch(p, n, __ATOMIC_RELAXED);
}

inline uint64_t stat_get(const uint64_t* p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

bool in_skip_list(content_host_t* h, content_host_t* const* skipped,
                  uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        if (skipped[i] == h) return true;
    }
    return false;
}

void push_skip(content_host_t* h, content_host_t** skipped, uint32_t* n)
{
    if (*n >= kSkipCap) return;
    skipped[(*n)++] = h;
}

} // namespace

int kswapd_shrink_cycle()
{
    if (!vm_pressure_ready()) return -EINVAL;

    stat_add(&g_kstat.rounds, 1);

    /* 每次收缩周期从当前桶头开始一轮完整扫描（保留 bucket 轮转起点）：
     * 上一周期可能因达到 high / 预算提前返回而停在桶中途；若沿用该
     * mid-bucket after 游标，新发布到已扫描桶的宿主（尤其唯一可回收树）
     * 会在本周期被漏掉，收缩无产出后回等待，低水位持续却无第二次唤醒。 */
    g_tree_cursor.after = nullptr;
    const uint32_t shards = ummu_tree_registry_shards();
    if (shards != 0) g_tree_cursor.buckets_left = shards;

    for (uint32_t rotation = 0; rotation < kMaxRotationsPerCycle; ++rotation) {
        const uint64_t high = vm_pressure_high_pages();
        if (FreePagesAllocator::get_free_pages() >= high) return 0;

        bool progress = false;
        /* 本旋转是否真的扫到了候选 chunk：CLOCK 二次机会会把刚写过的页
         * 的 Accessed 清掉而本轮 reclaim 0（scanned>0）。这类轮次必须让
         * 下一旋转接着收割，不能当成"没有可回收目标"直接收摊——否则
         * 真实压力停止分配后 kswapd 睡死、已 aged 的页永远换不出去。
         * 只有整轮 scanned=0（无可回收页/全 busy）才提前结束。 */
        bool scanned_any = false;
        content_host_t* skipped[kSkipCap] = {};
        uint32_t skipped_n = 0;
        bool rotation_done = false;
        uint32_t batches = 0;

        while (!rotation_done) {
            if (++batches > kMaxBatchesPerRotation) break;

            uint64_t free = FreePagesAllocator::get_free_pages();
            const uint64_t high_now = vm_pressure_high_pages();
            if (free >= high_now) return 0;

            content_host_t* hosts[kHostBatch] = {};
            uint32_t n = 0;
            bool done = false;
            const int src = ummu_tree_registry_scan(
                &g_tree_cursor, hosts, kHostBatch, &n, &done);
            if (src < 0) break;
            if (done) rotation_done = true;
            if (n == 0) {
                if (done) break;
                continue;
            }
            stat_add(&g_kstat.batches, 1);

            bool stop = false;
            for (uint32_t i = 0; i < n; ++i) {
                content_host_t* h = hosts[i];
                if (stop) {
                    (void)ummu_host_put(h);
                    continue;
                }
                if (in_skip_list(h, skipped, skipped_n)) {
                    (void)ummu_host_put(h);
                    continue;
                }

                free = FreePagesAllocator::get_free_pages();
                const uint64_t high_h = vm_pressure_high_pages();
                if (free >= high_h) {
                    stop = true;
                    (void)ummu_host_put(h);
                    continue;
                }

                /* target = max(0, high - free)；budget = min(target, batch)
                 * 是全局缺口上限，不是每树固定配额；下一棵前重采水位。 */
                const uint64_t remaining = high_h - free;
                const uint32_t budget = static_cast<uint32_t>(
                    remaining < kBatchPages ? remaining : kBatchPages);

                content_mem_wiring_result res{};
                int rc = 0;
                if (h->ops != nullptr && h->ops->mem_wiring != nullptr) {
                    rc = h->ops->mem_wiring(h, budget, &res);
                }
                stat_add(&g_kstat.host_calls, 1);
                /* swapoff 冻结期：mem_wiring 只选 !chunk_is_busy 的 RESIDENT
                 * 页，不会碰被 swapoff latch 的 SWAPPED chunk；若其后引擎同步
                 * 桥因 swapoff_in_progress 返回 -EBUSY，mem_wiring 已清 latch
                 * 并唤醒 page_wait（Chunk 保持 RESIDENT、未占新槽），kswapd
                 * 视本轮无回收继续，不当作硬错误/不停止线程。 */
                (void)rc;

                if (res.reclaimed_pages > 0) {
                    progress = true;
                    stat_add(&g_kstat.reclaimed_pages, res.reclaimed_pages);
                }
                if (res.scanned_chunks > 0) scanned_any = true;
                if (res.scanned_chunks >= kEmptyScanChunks &&
                    res.reclaimed_pages == 0) {
                    push_skip(h, skipped, &skipped_n);
                    stat_add(&g_kstat.empty_skips, 1);
                }

                (void)ummu_host_put(h);
                /* 让出调度点：避免长轮次独占 CPU；不做超时轮询。 */
                kthread_yield();
            }
            if (stop) {
                if (FreePagesAllocator::get_free_pages() >=
                    vm_pressure_high_pages()) {
                    return 0;
                }
            }
        }

        if (FreePagesAllocator::get_free_pages() >=
            vm_pressure_high_pages()) {
            return 0;
        }
        if (!progress && !scanned_any) break;  /* 一整轮无可扫目标 */
    }
    return 0;
}

namespace {

void* kswapd_thread_main(void*)
{
    __atomic_store_n(&g_kstat.running, 1ull, __ATOMIC_RELEASE);
#ifdef KERNEL_MODE
    pr_info("[kswapd] online\n");
#endif
    for (;;) {
        vm_pressure_wait_low();
        stat_add(&g_kstat.wakeups, 1);

        /* 收缩期间若又发生 alloc 低水位事件，seq 会前进；无产出且仍低水位
         * 时等下一次事件（seen 已变则立即重试一次，不丢唤醒）。 */
        const uint64_t seen = vm_pressure_seq_snapshot();
        (void)kswapd_shrink_cycle();

        const uint64_t low = vm_pressure_low_pages();
        if (FreePagesAllocator::get_free_pages() <= low) {
            vm_pressure_wait_seq_change(seen);
        }
    }
    return nullptr;
}

} // namespace

int kswapd_start()
{
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_started, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;   /* 已启动/启动中幂等 */
    }
    if (!vm_pressure_ready()) vm_pressure_init();

    kthread_creating_package kp{};
    kp.func_raw = reinterpret_cast<uint64_t>(kswapd_thread_main);
    kp.args[0] = 0;
    kp.launch_pid = 0;
    kp.name = "kswapd";
    int rc = 0;
    const uint64_t tid = creat_kthread(&kp, &rc);
    (void)tid;
    if (rc < 0) {
        __atomic_store_n(&g_started, 0u, __ATOMIC_RELEASE);
        return rc;
    }
#ifdef KERNEL_MODE
    pr_info("[kswapd] spawned tid=%llu low=%llu high=%llu\n",
            (unsigned long long)tid,
            (unsigned long long)vm_pressure_low_pages(),
            (unsigned long long)vm_pressure_high_pages());
#endif
    return 0;
}

bool kswapd_running()
{
    return __atomic_load_n(&g_kstat.running, __ATOMIC_ACQUIRE) != 0;
}

void kswapd_stats_read(struct kswapd_stats* out)
{
    if (out == nullptr) return;
    out->running = kswapd_running();
    out->wakeups = stat_get(&g_kstat.wakeups);
    out->rounds = stat_get(&g_kstat.rounds);
    out->batches = stat_get(&g_kstat.batches);
    out->host_calls = stat_get(&g_kstat.host_calls);
    out->reclaimed_pages = stat_get(&g_kstat.reclaimed_pages);
    out->empty_skips = stat_get(&g_kstat.empty_skips);
}

void kswapd_test_reset()
{
    ummu_tree_cursor_reset(&g_tree_cursor);
    __atomic_store_n(&g_kstat.running, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.wakeups, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.rounds, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.batches, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.host_calls, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.reclaimed_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kstat.empty_skips, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_started, 0u, __ATOMIC_RELEASE);
}
