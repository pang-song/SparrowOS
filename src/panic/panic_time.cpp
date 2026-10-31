// ════════════════════════════════════════════════════════════════
// panic_time.cpp — panic 世界的只读时间源（RTC / TSC / HPET）
//
// 纪律（设计方 2026-10-31 定基调）：
//   · 只解读，不写、不改变时间源状态。整份文件里没有任何 outb 到
//     RTC 数据端口、没有任何写 HPET GEN_CONFIG（连清主计数器都没有）、
//     没有任何 wrmsr（KVM pvclock 需要 wrmsr 注册，panic 走 CPUID 15H/16H
//     + HPET 实测，不注册自己的 pvclock 页）。
//   · 三层各自可独立降级：MMU 起不来 → 没有 HPET，TSC/RTC 照常；
//     TSC 频率解析不出来 → HPET 或 RTC 兜底；RTC 读不出来 → 只给 uptime。
//
// 三端解析（TSC 频率）：
//   端1 CPUID.15H   TSC Hz = ECX * EBX / EAX（晶体频率 × 倍率）
//   端2 CPUID.16H   TSC Hz = EAX MHz（标称基频，只在前两端都空时兜底）
//   端3 HPET 实测   固定窗口内 Δticks / Δns（唯一能自证的经验值）
//   15H 与实测同时可用时按 1% 互证；不一致以实测为准并打 DIFF。
//
// 环境分派（与 kernel tsc_regist()/init_time 同口径）：
//   TCG      → TSC 不当微秒源（QEMU 虚拟时钟下不可信），HPET 当微秒源；
//   KVM/BARE → TSC 当微秒源；TSC 非 invariant 且 HPET 可用时退回 HPET。
//   TCG 下仍把三端解析结果打出来 —— 这是这套解析代码唯一可自动验收的路径。
// ════════════════════════════════════════════════════════════════
#include "panic/panic_time.h"

#include "panic/panic_mmu.h"        // 运行期 UC 映射（HPET BAR 的唯一出口）
#include "panic/panic_printk.h"     // panic_log::printk
#include "util/cmos_rtc.h"          // CMOS 只读（init/panic 共用）
#include "arch/x86_64/core_hardwares/HPET.h"   // 寄存器布局（不复制第二份）

namespace {

constexpr uint64_t kNsPerS       = 1000000000ULL;
constexpr uint64_t kFsPerNs      = 1000000ULL;      // 1 ns = 1e6 fs
constexpr uint64_t kFsPerCycle1  = 1000000000000000ULL;  // 1e15：Hz → fs/tick
constexpr uint64_t kMeasureNs    = 20ULL * 1000000ULL;   // 20 ms 测量窗口
constexpr uint64_t kFreqMinHz    = 100ULL * 1000000ULL;       // 100 MHz
constexpr uint64_t kFreqMaxHz    = 100000ULL * 1000000ULL;    // 100 GHz
constexpr uint64_t kCrystalMaxHz = 1000ULL * 1000000ULL;      // 晶体频率上限 1 GHz
constexpr uint64_t kRatioMax     = 100000ULL;                 // TSC:晶体 倍率上限

panic_time_report g_rpt = {};
bool g_ready = false;

// ── HPET 只读句柄（g_hpet 非空 = 已映射且可用）──
HPET::reg_layout::head_regs_t* g_hpet = nullptr;
uint64_t g_hpet_period_fs = 0;      // GCAP_ID.COUNTER_CLK_PERIOD
uint64_t g_hpet_wrap_ticks = 0;     // 32-bit 计数器回绕累计
uint32_t g_hpet_last32 = 0;

inline uint64_t rdtsc_raw()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

inline void cpuid_leaf(uint32_t leaf, uint32_t sub,
                       uint32_t* eax, uint32_t* ebx,
                       uint32_t* ecx, uint32_t* edx)
{
    asm volatile("cpuid"
                 : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                 : "a"(leaf), "c"(sub));
}

// 与 init_time / kernel exec_env_detect 同一判据：CPUID 0x40000000 的厂商串。
uint8_t detect_env()
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(0x40000000u, 0, &a, &b, &c, &d);
    if (b == 0x4B4D564B && c == 0x564B4D56 && d == 0x0000004D) return 1;   // KVM
    if (a == 0x40000001u && b == 0x54474354 && c == 0x43544743 &&
        d == 0x47435447) return 2;                                        // TCG
    return 0;                                                             // BARE
}

// HPET 主计数器原始 tick（64-bit 硬件直接用；32-bit 计数器现场累计回绕）。
inline uint64_t hpet_ticks()
{
    if (g_hpet == nullptr) return 0;
    if (g_rpt.hpet_64bit) return g_hpet->main_counter_value;
    const uint32_t cur = (uint32_t)g_hpet->main_counter_value;
    if (cur < g_hpet_last32) g_hpet_wrap_ticks += (1ULL << 32);
    g_hpet_last32 = cur;
    return g_hpet_wrap_ticks + cur;
}

// 主计数器 → 纳秒。不用 128 位除法（拆 q/r，两项都远不溢出）：
//   ns = (count / 1e6) * period_fs + (count % 1e6) * period_fs / 1e6
uint64_t hpet_ns()
{
    if (g_hpet == nullptr || g_hpet_period_fs == 0) return 0;
    const uint64_t count = hpet_ticks();
    const uint64_t q = count / 1000000ULL;
    const uint64_t r = count % 1000000ULL;
    return q * g_hpet_period_fs + (r * g_hpet_period_fs) / 1000000ULL;
}

// 端 1：CPUID.15H。返回 Hz，0 = 不可用。
uint64_t tsc_hz_from_cpuid15(uint32_t max_basic)
{
    if (max_basic < 0x15u) return 0;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(0x15u, 0, &a, &b, &c, &d);
    if (a == 0 || b == 0 || c == 0) return 0;
    // 先卡住病态值再加乘：c*b 在合理区间内不会溢出 64 位。
    if (c > kCrystalMaxHz || b > kRatioMax) return 0;
    const uint64_t hz = (uint64_t)c * (uint64_t)b / (uint64_t)a;
    if (hz < kFreqMinHz || hz > kFreqMaxHz) return 0;
    g_rpt.cpuid15_crystal_hz = c;
    g_rpt.cpuid15_ratio_num  = b;
    g_rpt.cpuid15_ratio_den  = a;
    return hz;
}

// 端 2：CPUID.16H（EBX = 基频 MHz）。按 Intel SDM 语义先查 15H 是否覆盖；
// 这里只在 15H 缺失时兜底，且标记 trusted=0（标称值 ≠ 实测 TSC）。
uint64_t tsc_hz_from_cpuid16(uint32_t max_basic)
{
    if (max_basic < 0x16u) return 0;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(0x16u, 0, &a, &b, &c, &d);
    if (a == 0) return 0;
    const uint64_t hz = (uint64_t)a * 1000000ULL;
    if (hz < kFreqMinHz || hz > kFreqMaxHz) return 0;
    return hz;
}

// 端 3：用 HPET 主计数器给 TSC 定时。返回 fs/tick（0 = 失败），*hz_out = Hz。
// 只读：不写 GEN_CONFIG、不清计数器 —— 因此窗口起点是"当前计数器值"。
uint64_t measure_tsc_with_hpet(uint64_t* hz_out)
{
    *hz_out = 0;
    if (g_hpet == nullptr || g_hpet_period_fs == 0) return 0;

    const uint64_t ns0 = hpet_ns();
    const uint64_t t0  = rdtsc_raw();

    uint64_t ns1 = ns0;
    for (uint64_t spin = 0; spin < 400000000ULL; ++spin) {
        ns1 = hpet_ns();
        if (ns1 - ns0 >= kMeasureNs) break;
        asm volatile("pause");
    }
    const uint64_t t1 = rdtsc_raw();

    if (ns1 <= ns0) return 0;                 // 计数器冻结 / 窗口没走完
    const uint64_t dns = ns1 - ns0;
    const uint64_t dtk = t1 - t0;
    if (dtk == 0) return 0;

    // fs/tick = Δns * 1e6 / Δtick（Δns ≈ 2e7 → 乘积 2e13，安全）
    const uint64_t fs = (dns * kFsPerNs) / dtk;
    if (fs == 0 || fs > 0xFFFFFFFFULL) return 0;
    const uint64_t hz = (dtk * kNsPerS) / dns;
    if (hz < kFreqMinHz || hz > kFreqMaxHz) return 0;
    *hz_out = hz;
    return fs;
}

inline uint64_t abs_diff(uint64_t a, uint64_t b)
{
    return (a > b) ? (a - b) : (b - a);
}

// ── HPET 层：映射 + 只读能力判定（绝不写寄存器）──
void probe_hpet(const panic_bbs_t* bbs)
{
    if (bbs == nullptr || bbs->hpet_mmio_pa == 0) {
        panic_log::printk("panic_time: hpet off (bbs hpet_mmio_pa=0)\n");
        return;
    }
    if ((bbs->hpet_mmio_pa & 0xFFF) != 0) {
        panic_log::printk("panic_time: hpet off (pa=0x%lx not 4K aligned)\n",
                          (unsigned long)bbs->hpet_mmio_pa);
        return;
    }

    vaddr_t va = 0;
    // HPET 寄存器块 1024 B；映射按页取整（panic_mmu 内部做）。
    if (!panic_mmu_map_mmio(bbs->hpet_mmio_pa, 0x400, &va)) {
        panic_log::printk("panic_time: hpet off (UC map failed pa=0x%lx)\n",
                          (unsigned long)bbs->hpet_mmio_pa);
        return;
    }
    g_rpt.hpet_mapped = 1;
    g_rpt.hpet_va = va;
    g_hpet = reinterpret_cast<HPET::reg_layout::head_regs_t*>(va);

    HPET::reg_layout::GCAP_ID gcap;
    gcap.raw = g_hpet->capabilities_id;
    HPET::reg_layout::GEN_CONFIG cfg;
    cfg.raw = g_hpet->general_config;

    g_rpt.hpet_64bit     = gcap.count_size_cap;
    g_rpt.hpet_period_fs = gcap.counter_clk_period;
    g_rpt.hpet_enabled   = cfg.enable_cnf;

    // 判据只有两条：period 非 0（换算可能）+ init 已使能（我们不会去使能）。
    if (gcap.counter_clk_period != 0 && cfg.enable_cnf) {
        g_hpet_period_fs = gcap.counter_clk_period;
        g_rpt.hpet_usable = 1;
        g_hpet_last32 = (uint32_t)g_hpet->main_counter_value;
    }

    panic_log::printk("panic_time: hpet pa=0x%lx va=0x%lx period_fs=%lu "
                      "enabled=%u 64bit=%u usable=%u%s\n",
                      (unsigned long)bbs->hpet_mmio_pa, (unsigned long)va,
                      (unsigned long)gcap.counter_clk_period,
                      (unsigned)cfg.enable_cnf, (unsigned)gcap.count_size_cap,
                      (unsigned)g_rpt.hpet_usable,
                      cfg.enable_cnf ? "" : " (not enabled; read-only => skip)");
}

// ── TSC 三端：解析 + 互证 + 择一 ──
void resolve_tsc(uint32_t max_basic)
{
    const uint64_t hz15 = tsc_hz_from_cpuid15(max_basic);
    const uint64_t hz16 = tsc_hz_from_cpuid16(max_basic);
    uint64_t hz_meas = 0;
    uint64_t fs_meas = 0;

    g_rpt.has_cpuid15 = hz15 ? 1 : 0;
    g_rpt.tsc_hz_cpuid15 = hz15;
    g_rpt.has_cpuid16 = hz16 ? 1 : 0;
    g_rpt.tsc_hz_cpuid16 = hz16;

    if (g_rpt.tsc_present && g_rpt.hpet_usable) {
        fs_meas = measure_tsc_with_hpet(&hz_meas);
        if (fs_meas != 0) {
            g_rpt.has_measured   = 1;
            g_rpt.tsc_hz_measured = hz_meas;
        }
    }

    // 日志：三端逐条摊开（absent / 数值），让"为什么选这个频率"可复核。
    if (hz15)
        panic_log::printk("panic_time: tsc/cpuid15 crystal=%luHz ratio=%lu:%lu "
                          "-> %luHz\n",
                          (unsigned long)g_rpt.cpuid15_crystal_hz,
                          (unsigned long)g_rpt.cpuid15_ratio_num,
                          (unsigned long)g_rpt.cpuid15_ratio_den,
                          (unsigned long)hz15);
    else
        panic_log::printk("panic_time: tsc/cpuid15 absent (max_leaf=0x%lx)\n",
                          (unsigned long)max_basic);

    if (hz16)
        panic_log::printk("panic_time: tsc/cpuid16 -> %luHz (nominal)\n",
                          (unsigned long)hz16);
    else
        panic_log::printk("panic_time: tsc/cpuid16 absent\n");

    if (g_rpt.hpet_usable)
        panic_log::printk("panic_time: tsc/measured -> %luHz fs/tick=%lu "
                          "(window=%lums, hpet)\n",
                          (unsigned long)hz_meas, (unsigned long)fs_meas,
                          (unsigned long)(kMeasureNs / 1000000ULL));
    else
        panic_log::printk("panic_time: tsc/measured skipped (no hpet)\n");

    // 择一：实测 > 15H > 16H；15H 与实测同时存在时按 1% 互证。
    uint64_t chosen_hz = 0;
    uint64_t chosen_fs = 0;
    if (hz15 && hz_meas) {
        const uint64_t hi = (hz15 > hz_meas) ? hz15 : hz_meas;
        const uint64_t pct = abs_diff(hz15, hz_meas) * 100ULL / hi;
        g_rpt.tsc_confirmed = (pct <= 1ULL) ? 1 : 0;
        if (g_rpt.tsc_confirmed) {
            chosen_hz = hz15;
            chosen_fs = kFsPerCycle1 / hz15;
        } else {
            chosen_hz = hz_meas;
            chosen_fs = fs_meas;
            panic_log::printk("panic_time: tsc DIFF 15H vs measured = %lu%% "
                              "(> 1%%) -> measured wins\n", (unsigned long)pct);
        }
    } else if (hz15) {
        chosen_hz = hz15;
        chosen_fs = kFsPerCycle1 / hz15;
    } else if (hz_meas) {
        chosen_hz = hz_meas;
        chosen_fs = fs_meas;
    } else if (hz16) {
        chosen_hz = hz16;
        chosen_fs = kFsPerCycle1 / hz16;
    }

    g_rpt.tsc_hz = chosen_hz;
    g_rpt.tsc_fs_per_cycle = (uint32_t)chosen_fs;
    g_rpt.tsc_trusted = (hz15 || hz_meas) ? 1 : 0;

    if (chosen_hz)
        panic_log::printk("panic_time: tsc chosen %luHz fs/tick=%lu "
                          "confirmed=%u trusted=%u\n",
                          (unsigned long)chosen_hz,
                          (unsigned long)g_rpt.tsc_fs_per_cycle,
                          (unsigned)g_rpt.tsc_confirmed,
                          (unsigned)g_rpt.tsc_trusted);
    else
        panic_log::printk("panic_time: tsc chosen NONE (no frequency source)\n");
}

}  // namespace

// ============================================================================
// 公共接口
// ============================================================================
bool panic_time_init(const panic_bbs_t* bbs)
{
    g_rpt = panic_time_report{};
    g_ready = false;
    g_hpet = nullptr;
    g_hpet_period_fs = 0;
    g_hpet_wrap_ticks = 0;
    g_hpet_last32 = 0;

    g_rpt.env = detect_env();

    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(0, 0, &a, &b, &c, &d);
    const uint32_t max_basic = a;

    cpuid_leaf(1, 0, &a, &b, &c, &d);
    g_rpt.tsc_present  = (uint8_t)((d >> 4) & 1u);    // CPUID.1H:EDX[4]
    g_rpt.tsc_deadline = (uint8_t)((c >> 24) & 1u);   // CPUID.1H:ECX[24]（仅记录）

    cpuid_leaf(0x80000000u, 0, &a, &b, &c, &d);
    if (a >= 0x80000007u) {
        cpuid_leaf(0x80000007u, 0, &a, &b, &c, &d);
        g_rpt.tsc_invariant = (uint8_t)((d >> 8) & 1u);  // EDX[8]
    }

    panic_log::printk("panic_time: env=%u tsc(present=%u invariant=%u "
                      "deadline=%u)\n",
                      (unsigned)g_rpt.env, (unsigned)g_rpt.tsc_present,
                      (unsigned)g_rpt.tsc_invariant,
                      (unsigned)g_rpt.tsc_deadline);

    // HPET 层（需要运行期分区；MMU 失败时这里只是打一行 off）
    probe_hpet(bbs);

    // TSC 三端
    resolve_tsc(max_basic);

    // ── 选微秒源 + 锚定 ──
    const bool tsc_clock_ok =
        (g_rpt.env != 2) && g_rpt.tsc_present && g_rpt.tsc_fs_per_cycle != 0;

    uint8_t src = PANIC_CLOCK_NONE;
    if (tsc_clock_ok && !g_rpt.tsc_invariant && g_rpt.hpet_usable) {
        // 非 invariant 的 TSC 会随 P-state 变率，取证窗口里宁可慢一点也不猜。
        src = PANIC_CLOCK_HPET;
        panic_log::printk("panic_time: tsc not invariant -> hpet as clock\n");
    } else if (tsc_clock_ok) {
        src = PANIC_CLOCK_TSC;
    } else if (g_rpt.hpet_usable) {
        src = PANIC_CLOCK_HPET;
    }

    // 锚点：在 RTC 读的**前后**各取一次 tick，取中点配那一刻的秒值 ——
    // RTC 只有秒粒度，几微秒的偏斜本来就看不见；中点只是把误差对折掉。
    uint64_t tick0 = 0, tick1 = 0;
    if (src == PANIC_CLOCK_TSC) {
        tick0 = rdtsc_raw();
    } else if (src == PANIC_CLOCK_HPET) {
        tick0 = hpet_ns();
    }

    cmos_datetime dt{};
    const bool rtc_ok = cmos_read_datetime(&dt);

    if (src == PANIC_CLOCK_TSC) {
        tick1 = rdtsc_raw();
    } else if (src == PANIC_CLOCK_HPET) {
        tick1 = hpet_ns();
    }

    g_rpt.has_rtc = rtc_ok ? 1 : 0;
    if (rtc_ok) {
        g_rpt.rtc_epoch_s = cmos_datetime_to_epoch_sec(dt);
        g_rpt.anchor_ns = g_rpt.rtc_epoch_s * kNsPerS;
        panic_log::printk("panic_time: rtc %04lu-%02lu-%02lu %02lu:%02lu:%02lu "
                          "UTC epoch=%lu\n",
                          (unsigned long)dt.year, (unsigned long)dt.month,
                          (unsigned long)dt.day, (unsigned long)dt.hour,
                          (unsigned long)dt.minute, (unsigned long)dt.second,
                          (unsigned long)g_rpt.rtc_epoch_s);
    } else {
        g_rpt.anchor_ns = 0;
        panic_log::printk("panic_time: rtc unreadable (wall clock = uptime)\n");
    }
    g_rpt.anchor_ticks = tick0 + (tick1 - tick0) / 2;

    if (src == PANIC_CLOCK_NONE && rtc_ok) src = PANIC_CLOCK_RTC;
    g_rpt.clock_src = src;

    static const char* const kSrcName[] = {"none", "rtc(seconds)", "tsc", "hpet"};
    const uint8_t idx = (src <= PANIC_CLOCK_HPET) ? src : 0;
    panic_log::printk("panic_time: clock=%s anchor_ns=%lu anchor_tick=0x%lx\n",
                      kSrcName[idx], (unsigned long)g_rpt.anchor_ns,
                      (unsigned long)g_rpt.anchor_ticks);

    g_ready = true;
    return (src == PANIC_CLOCK_TSC || src == PANIC_CLOCK_HPET);
}

uint64_t panic_time_raw_tsc()
{
    return rdtsc_raw();
}

uint64_t panic_time_now_ns()
{
    if (!g_ready) return 0;
    switch (g_rpt.clock_src) {
    case PANIC_CLOCK_TSC: {
        const uint64_t dt = rdtsc_raw() - g_rpt.anchor_ticks;
        const uint64_t fs = g_rpt.tsc_fs_per_cycle;
        // ticks * fs = fs；拆 q/r 避免长时间运行后乘积接近 2^64。
        const uint64_t q = dt / 1000000ULL;
        const uint64_t r = dt % 1000000ULL;
        return g_rpt.anchor_ns + q * fs + (r * fs) / 1000000ULL;
    }
    case PANIC_CLOCK_HPET:
        return g_rpt.anchor_ns + (hpet_ns() - g_rpt.anchor_ticks);
    default:
        return g_rpt.anchor_ns;   // 秒级锚点 / 未锚定：不前进
    }
}

uint64_t panic_time_now_us()
{
    return panic_time_now_ns() / 1000ULL;
}

void panic_time_now(panic_wall_clock* out)
{
    if (out == nullptr) return;
    const uint64_t ns = panic_time_now_ns();
    out->posix_s = ns / kNsPerS;
    out->nanoseconds = (uint32_t)(ns % kNsPerS);
    out->src = g_ready ? g_rpt.clock_src : (uint8_t)PANIC_CLOCK_NONE;
}

void panic_time_spin_us(uint64_t us)
{
    if (us == 0) return;
    // 只有"会走字"的时基才能用来定时；RTC-only/none 直接返回（不去假等）。
    if (g_rpt.clock_src != PANIC_CLOCK_TSC && g_rpt.clock_src != PANIC_CLOCK_HPET)
        return;
    const uint64_t t0 = panic_time_now_ns();
    const uint64_t delta = us * 1000ULL;
    while (panic_time_now_ns() - t0 < delta) asm volatile("pause");
}

const panic_time_report* panic_time_get()
{
    return &g_rpt;
}
