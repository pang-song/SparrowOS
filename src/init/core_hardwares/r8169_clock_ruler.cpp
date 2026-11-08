/**
 * r8169_clock_ruler.cpp — 时基尺子实验的实现（W-T1 + W-T4）
 *
 * 契约与免责见 r8169_clock_ruler.h。实现上只做三件事：
 *   1. W-T1：对每一档 N，用「TSC 窗口」包住 `delay_us(N)`，再用 `now_us()`
 *      在更外层量同一个等待，比较两者；
 *   2. W-T4：用与 `controller::send_frame` 同构的循环体（读描述符 opts1 +
 *      读 IntrStatus）量"一圈多少 ns"，并给出两个参照变体；
 *   3. 每档只落一行汇总（min/median/max + 偏差），不逐样本刷日志（§1.4）。
 *
 * 为什么要三个 poll 变体而不是一个：
 *   send_frame 的每圈包含两次**UC 读**（描述符页经 PHYACC 视图、IntrStatus
 *   经 BAR）。若只报一个总数，将来把"上界误差"归因到 UC 读时会缺对照。
 *   A = 纯 CPU（无内存访问），B = 只有一次 MMIO 读，C = 与 send_frame 同构。
 *   C-B 就是"描述符页那一次读"的增量 —— 而 PHYACC 窗口的内存类型仍是
 *   W-T3 的开放问题，所以这个增量本身也要带着问号看（注释已写在日志键名旁）。
 *
 * 一个测量精度上的自觉：
 *   `now_us()` 的两次取样包住了 TSC 窗口**外加**两次计数器读，所以
 *   hpet 读数天然比 tsc 读数大几十~几百 ns。这在 1 µs 档不可忽略，
 *   属于尺子自身开销而不是 `delay_us` 的误差 —— 判读时按"小 N 偏大 =
 *   粒度/判读开销"这条判据读，不要当成 7% 那类换算偏差。
 */
#include "init/core_hardwares/r8169/r8169_clock_ruler.h"

#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */
#include "util/ns_timer.h"        /* timing::ns_timer / raw_time_counter */

namespace R = r8169::regs;

namespace {

// ── W-T1 档位 ────────────────────────────────────────────────
struct delay_point {
    uint32_t us;
    uint32_t reps;
};

// 7 档。小 N 多重复（要抓粒度/判读开销），大 N 少重复（时间预算）。
// 5 s 档必须量：settle 5 s 就是这一个数量级，W-T1 的判据里专门有一条
// "大 N 稳定偏移 → settle 类结论全部按 TSC 重算"。
constexpr delay_point kDelayPoints[] = {
    {1u,       20u},
    {100u,     20u},
    {1000u,    20u},
    {10000u,   20u},
    {100000u,  10u},
    {1000000u,  5u},
    {5000000u,  3u},
};
constexpr uint32_t kMaxReps = 20u;

// ── W-T4 参数 ────────────────────────────────────────────────
// 每批 1000 圈、跑 3 批取中位数：单批容易撞上一次中断/缓存事件。
constexpr uint32_t kPollIters = 1000u;
constexpr uint32_t kPollBatches = 3u;

void sort_u64(uint64_t* a, uint32_t n)
{
    for (uint32_t i = 1; i < n; ++i) {
        const uint64_t v = a[i];
        uint32_t j = i;
        while (j > 0 && a[j - 1] > v) {
            a[j] = a[j - 1];
            --j;
        }
        a[j] = v;
    }
}

void sort_u64(const uint64_t* src, uint32_t n, uint64_t* dst)
{
    for (uint32_t i = 0; i < n; ++i) dst[i] = src[i];
    sort_u64(dst, n);
}

uint64_t median_of(const uint64_t* src, uint32_t n, uint64_t* scratch)
{
    sort_u64(src, n, scratch);
    return scratch[n / 2u];
}

/**
 * 偏差（ppm）：(hpet_ns - tsc_ns) / tsc_ns，带符号用字符串前缀打印
 * （formatter 只支持无符号族，见 log/vprintkv2.h 的使用惯例）。
 */
void log_delay_point(r8169::platform& host, const delay_point& pt,
                     const uint64_t* tsc, const uint64_t* hpet,
                     const uint64_t* raw, uint32_t n)
{
    uint64_t tsc_s[kMaxReps];
    uint64_t hp_s[kMaxReps];
    uint64_t rw_s[kMaxReps];
    sort_u64(tsc, n, tsc_s);
    sort_u64(hpet, n, hp_s);
    sort_u64(raw, n, rw_s);

    const uint64_t tsc_med = tsc_s[n / 2u];
    const uint64_t hp_med = hp_s[n / 2u];
    const uint64_t raw_med = rw_s[n / 2u];

    const long long hp_ns = static_cast<long long>(hp_med) * 1000LL;
    const long long diff = hp_ns - static_cast<long long>(tsc_med);
    const long long bias = (tsc_med != 0)
                               ? (diff * 1000000LL /
                                  static_cast<long long>(tsc_med))
                               : 0;
    const char* sign = (bias < 0) ? "-" : "+";
    const unsigned long mag =
        static_cast<unsigned long>((bias < 0) ? -bias : bias);

    host.log(r8169::log_level::info,
             "clock_ruler.delay: N=%uus n=%u tsc_ns=%lu/%lu/%lu "
             "hpet_us=%lu/%lu/%lu raw_med=%lu bias=%s%lu ppm",
             static_cast<unsigned>(pt.us), static_cast<unsigned>(n),
             static_cast<unsigned long>(tsc_s[0]),
             static_cast<unsigned long>(tsc_med),
             static_cast<unsigned long>(tsc_s[n - 1u]),
             static_cast<unsigned long>(hp_s[0]),
             static_cast<unsigned long>(hp_med),
             static_cast<unsigned long>(hp_s[n - 1u]),
             static_cast<unsigned long>(raw_med), sign, mag);
}

/// W-T1：TSC 与 HPET 同时量 `delay_us(N)`。返回 false = 没取得结论。
bool run_delay_ruler(r8169::init_platform& host, timing::raw_time_counter* cnt)
{
    timing::ns_timer timer(cnt);
    if (!timer.usable()) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.delay: SKIP (ns_timer unusable: fs_per_tick=%lu, "
                 "this experiment yields no verdict)",
                 static_cast<unsigned long>(cnt->fs_per_tick()));
        return false;
    }

    host.log(r8169::log_level::info,
             "clock_ruler.delay: begin points=%u fs_per_tick=%lu "
             "(tsc window nested inside hpet window)",
             static_cast<unsigned>(sizeof(kDelayPoints) / sizeof(kDelayPoints[0])),
             static_cast<unsigned long>(cnt->fs_per_tick()));

    for (const delay_point& pt : kDelayPoints) {
        uint64_t tsc[kMaxReps];
        uint64_t hpet[kMaxReps];
        uint64_t raw[kMaxReps];

        for (uint32_t i = 0; i < pt.reps; ++i) {
            // 取样顺序刻意如此：raw/hpet 的读在 TSC 窗口之外各多一次，
            // 代价是十纳秒级，换来"hpet 窗口确实包住了 delay_us"这个可读事实。
            const uint64_t r0 = cnt->get_count();
            const uint64_t h0 = host.now_us();
            (void)timer.start();
            host.delay_us(pt.us);
            (void)timer.halt();
            const uint64_t h1 = host.now_us();
            const uint64_t r1 = cnt->get_count();

            tsc[i] = timer.count();
            hpet[i] = h1 - h0;
            raw[i] = r1 - r0;
        }

        log_delay_point(host, pt, tsc, hpet, raw, pt.reps);
    }
    return true;
}

/// W-T4 的一个变体：跑 kPollBatches 批，每批 kPollIters 圈，返回每圈 ns 汇总。
struct poll_result {
    bool     ok = false;
    uint64_t min = 0;
    uint64_t med = 0;
    uint64_t max = 0;
    uint32_t acc = 0;
};

poll_result run_poll_variant(timing::ns_timer& timer, uint32_t variant,
                             volatile uint32_t* desc,
                             volatile uint8_t* bar, uint32_t iters)
{
    poll_result out{};
    uint64_t per_iter[kPollBatches];

    for (uint32_t b = 0; b < kPollBatches; ++b) {
        uint32_t acc = 0;
        if (!timer.start()) return out;
        for (uint32_t i = 0; i < iters; ++i) {
            switch (variant) {
            case 0:   // A：纯 CPU，一圈只有索引算术
                asm volatile("" : "+r"(acc) : : "memory");
                acc += i;
                break;
            case 1:   // B：一圈一次 UC MMIO 读（IntrStatus，只读不 W1C）
                acc ^= bar[R::IntrStatus];
                break;
            default:  // C：与 send_frame 同构：描述符 opts1 + IntrStatus
                acc ^= desc[(i & 0xffu) * 4u];
                acc ^= bar[R::IntrStatus];
                break;
            }
        }
        (void)timer.halt();
        const uint64_t total = timer.count();
        if (total == timing::ns_timer::invalid) return out;
        per_iter[b] = total / iters;
        out.acc ^= acc;
    }

    out.min = per_iter[0];
    out.max = per_iter[0];
    for (uint32_t b = 0; b < kPollBatches; ++b) {
        if (per_iter[b] < out.min) out.min = per_iter[b];
        if (per_iter[b] > out.max) out.max = per_iter[b];
    }
    uint64_t scratch[kPollBatches];
    out.med = median_of(per_iter, kPollBatches, scratch);
    out.ok = true;
    return out;
}

/// W-T4：轮询一圈的代价。返回 false = 没设备/没取到读数（打 SKIP）。
bool run_poll_ruler(r8169::init_platform& host, mmu_partition& mmio_partition,
                    timing::raw_time_counter* cnt)
{
    timing::ns_timer timer(cnt);
    if (!timer.usable()) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.poll: SKIP (ns_timer unusable, no verdict)");
        return false;
    }

    r8169::device d{};
    if (!r8169::locate(host, g_init_xsdt_pbase, &d)) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.poll: SKIP (no Realtek Ethernet on PCIe/ECAM)");
        return false;
    }
    if (!d.has_window()) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.poll: SKIP (no MMIO window)");
        r8169::release_ecam(host, &d);
        return false;
    }

    r8169::window w{};
    if (!r8169::open_window(host, d, &w)) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.poll: SKIP (open_window failed)");
        r8169::release_ecam(host, &d);
        return false;
    }

    // 描述符页：一页 4 KiB，按 send_frame 的 16 B 步长读 opts1。
    // 不写环基址、不置 TxEnb、不置 BusMaster ⇒ 设备不会碰这块内存。
    const r8169::dma_buffer page = host.dma_alloc(4096, 4096);
    if (!page.valid()) {
        host.log(r8169::log_level::warn,
                 "clock_ruler.poll: SKIP (dma_alloc failed)");
        r8169::close_window(host, d, &w);
        r8169::release_ecam(host, &d);
        return false;
    }
    auto* desc = static_cast<volatile uint32_t*>(page.va);

    host.log(r8169::log_level::info,
             "clock_ruler.poll: begin iters=%u batches=%u window=BAR%u "
             "desc_view=phyacc(W-T3 open: 若为 WB 则 C 变体偏低)",
             static_cast<unsigned>(kPollIters),
             static_cast<unsigned>(kPollBatches),
             static_cast<unsigned>(w.bar_index));

    const char* names[3] = {"A_cpu_only", "B_mmio_only", "C_send_frame_shape"};
    bool all_ok = true;
    for (uint32_t v = 0; v < 3; ++v) {
        const poll_result r =
            run_poll_variant(timer, v, desc, w.bar, kPollIters);
        if (!r.ok) {
            all_ok = false;
            host.log(r8169::log_level::warn,
                     "clock_ruler.poll: %s n/a (timebase unusable)",
                     names[v]);
            continue;
        }
        host.log(r8169::log_level::info,
                 "clock_ruler.poll: %s ns_per_iter=%lu/%lu/%lu acc=0x%x",
                 names[v], static_cast<unsigned long>(r.min),
                 static_cast<unsigned long>(r.med),
                 static_cast<unsigned long>(r.max),
                 static_cast<unsigned>(r.acc));
    }

    host.dma_free(page);
    r8169::close_window(host, d, &w);
    r8169::release_ecam(host, &d);

    // 归还之后再核对计数：本函数必须一页/一个窗口都不留（round 边界的
    // live 计数由 clock_ruler 外层再核对一次）。
    const uint64_t live_dma = host.live_dma_allocations();
    const uint64_t live_mmio = host.live_mmio_mappings();
    if (live_dma != 0 || live_mmio != 0) {
        host.log(r8169::log_level::error,
                 "clock_ruler.poll: resource leak (live_dma=%lu live_mmio=%lu)",
                 static_cast<unsigned long>(live_dma),
                 static_cast<unsigned long>(live_mmio));
        return false;
    }
    return all_ok;
}

} // namespace

namespace r8169 {

bool clock_ruler(mmu_partition& mmio_partition)
{
    init_printk("r8169: clock_ruler: begin (W-T1 delay ruler + W-T4 poll "
                "ruler, same boot, separate log sections)");

    init_platform host(mmio_partition);

    // W-E1：先声明时基状态，再谈读数。降级时下面每条都会被读成"可疑"。
    log_timebase_banner(host, "clock_ruler");

    timing::raw_time_counter* cnt = host.fine_counter();

    const bool delay_ok = run_delay_ruler(host, cnt);
    const bool poll_ok = run_poll_ruler(host, mmio_partition, cnt);

    const uint64_t live_dma = host.live_dma_allocations();
    const uint64_t live_mmio = host.live_mmio_mappings();

    init_printk("r8169: clock_ruler: verdict %s (delay_ruler=%s poll_ruler=%s "
                "live_dma=%lu live_mmio=%lu)",
                (delay_ok && live_dma == 0 && live_mmio == 0) ? "DONE"
                                                              : "INCOMPLETE",
                delay_ok ? "ok" : "no-verdict",
                poll_ok ? "ok" : "skipped",
                static_cast<unsigned long>(live_dma),
                static_cast<unsigned long>(live_mmio));

    return delay_ok;
}

} // namespace r8169
