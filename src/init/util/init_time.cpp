/**
 * init_time.cpp — init.elf 世界的墙钟（RTC 锚定 + TSC/HPET 外推）
 *
 * 为什么单独一份而不是直接链 kernel 的 time.cpp/tsc.cpp/rtc.cpp：
 *   · 那三个 TU 属于 kernel.elf 的 x86_arch/中核构建（依赖 GS 槽位、kpool
 *     分配器、kernel 窗口等），init.elf 的链接集里没有它们；
 *   · init 世界只需要"一次调用给一个相干 {POSIX 秒, 秒内纳秒}"，锚定一次
 *     RTC、之后外推即可，不需要定时器/校准偏移那套。fullmemdump 的 note
 *     时间窗口与 RavenFS 的 inode 时间戳都从这里取，保证两边不打架。
 *   判据（TCG 下 TSC 不可信、KVM/BARE 靠 CPUID 0x15 或 HPET 校准）与
 *   kernel `tsc_regist()` 保持同一口径，避免两份"环境决定 TSC 命运"分叉。
 */
#include "init/util/init_time.h"

#include <sys/io.h>                 // outb/inb（与 init PortDriver 同源用法）

/* 时基契约在 log/printk.h（extern "C"）：init 世界由 hpet_early.cpp 提供
 * （无 HPET 时恒 0），kernel 世界由 init_printk.cpp 接 ktime。这里只取声明，
 * 不引 printk 的整套 sink 基础设施。 */
extern "C" uint64_t now_ts_us();

namespace {

/* ── 秒内纳秒上限 ── */
constexpr uint64_t NS_PER_S = 1000000000ULL;

/* ── CMOS RTC（MC146818，只读）—— 与 kernel rtc.cpp 同寄存器口径 ── */
constexpr uint8_t RTC_ADDR   = 0x70;
constexpr uint8_t RTC_DATA   = 0x71;
constexpr uint8_t REG_SEC    = 0x00;
constexpr uint8_t REG_MIN    = 0x02;
constexpr uint8_t REG_HOUR   = 0x04;
constexpr uint8_t REG_DAY    = 0x07;
constexpr uint8_t REG_MONTH  = 0x08;
constexpr uint8_t REG_YEAR   = 0x09;
constexpr uint8_t REG_CENT   = 0x32;
constexpr uint8_t REG_STATUSA = 0x0A;
constexpr uint8_t REG_STATUSB = 0x0B;
constexpr uint8_t UIP_BIT     = 0x80;

/* ── 全局状态（单线程 init 世界，静态足够；首次调用懒初始化）── */
bool     g_ready        = false;
bool     g_use_tsc      = false;   ///< false = 只有 RTC 秒（TSC/HPET 均不可用）
uint64_t g_fs_per_cycle = 0;       ///< TSC 每 tick 的飞秒；0 = 不可用
uint64_t g_anchor_posix_s = 0;     ///< RTC 锚点：epoch 秒
uint64_t g_anchor_tsc     = 0;     ///< RTC 锚点处的 TSC
uint64_t g_anchor_hpet_us = 0;     ///< RTC 锚点处的 HPET 微秒

inline uint8_t cmos_in(uint8_t reg)
{
    outb(reg, RTC_ADDR);
    return inb(RTC_DATA);
}

bool uip_busy()
{
    return (cmos_in(REG_STATUSA) & UIP_BIT) != 0;
}

uint8_t bcd2bin(uint8_t bcd)
{
    return (uint8_t)((bcd & 0x0F) + ((bcd >> 4) * 10));
}

bool is_leap(uint16_t y)
{
    return (y % 400 == 0) || (y % 4 == 0 && y % 100 != 0);
}

uint8_t days_in_month(uint16_t y, uint8_t m)
{
    static const uint8_t dpm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m < 1 || m > 12) return 0;
    uint8_t d = dpm[m - 1];
    if (m == 2 && is_leap(y)) d = 29;
    return d;
}

/// CMOS → epoch 秒（UTC）。失败返回 false。
bool rtc_read_posix_s(uint64_t* out)
{
    /* 等 UIP 落下（最多 10 轮），与 kernel rtc.cpp 同策略 */
    for (int i = 0; i < 10 && uip_busy(); ++i)
        for (int j = 0; j < 100; ++j) asm volatile("pause");

    const uint8_t sb  = cmos_in(REG_STATUSB);
    const bool    bin = (sb & 0x04) != 0;
    const bool    h24 = (sb & 0x02) != 0;

    uint8_t sec = cmos_in(REG_SEC);
    uint8_t min = cmos_in(REG_MIN);
    uint8_t hr  = cmos_in(REG_HOUR);
    uint8_t day = cmos_in(REG_DAY);
    uint8_t mon = cmos_in(REG_MONTH);
    uint8_t yr  = cmos_in(REG_YEAR);
    uint8_t cen = cmos_in(REG_CENT);

    if (!bin) {
        sec = bcd2bin(sec);
        min = bcd2bin(min);
        day = bcd2bin(day);
        mon = bcd2bin(mon);
        yr  = bcd2bin(yr);
        cen = bcd2bin(cen);
        if (!h24) {
            const bool pm = (hr & 0x80) != 0;
            hr = bcd2bin((uint8_t)(hr & 0x7F));
            if (hr == 12) hr = 0;
            if (pm) hr = (uint8_t)(hr + 12);
        } else {
            hr = bcd2bin(hr);
        }
    } else if (!h24) {
        const bool pm = (hr & 0x80) != 0;
        hr &= 0x7F;
        if (hr == 12) hr = 0;
        if (pm) hr = (uint8_t)(hr + 12);
    }

    if (mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hr > 23 || min > 59 || sec > 59)
        return false;

    uint16_t year = (uint16_t)(cen * 100 + yr);
    if (year < 1970) year = (uint16_t)(year + 100);

    uint64_t days = 0;
    for (uint16_t y = 1970; y < year; ++y) days += is_leap(y) ? 366 : 365;
    for (uint8_t m = 1; m < mon; ++m) days += days_in_month(year, m);
    days += (uint64_t)(day - 1);

    *out = days * 86400ULL + (uint64_t)hr * 3600ULL +
           (uint64_t)min * 60ULL + (uint64_t)sec;
    return true;
}

/* ── 环境探测（照搬 kernel exec_env_detect 的判据）── */
enum : uint8_t { ENV_BARE_METAL = 0, ENV_KVM = 1, ENV_TCG = 2 };

void cpuid_leaf(uint32_t leaf, uint32_t sub,
                uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx)
{
    asm volatile("cpuid"
                 : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                 : "a"(leaf), "c"(sub));
}

uint8_t probe_env()
{
    uint32_t a, b, c, d;
    cpuid_leaf(0x40000000u, 0, &a, &b, &c, &d);
    if (b == 0x4B4D564B && c == 0x564B4D56 && d == 0x0000004D)
        return ENV_KVM;
    if (a == 0x40000001u && b == 0x54474354 && c == 0x43544743 && d == 0x47435447)
        return ENV_TCG;
    return ENV_BARE_METAL;
}

uint64_t rdtsc_now()
{
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* ── TSC 频率判定（kernel tsc_regist 的 KVM/BARE 分支口径）── */
bool probe_tsc_fs_per_cycle(uint8_t env, uint64_t* fs_per_cycle)
{
    if (env == ENV_TCG) return false;   // TCG：TSC 不靠谱（与 kernel 一致）

    /* CPUID.15H：freq = ecx * ebx / eax（Hz） */
    uint32_t a, b, c, d;
    cpuid_leaf(0x15u, 0, &a, &b, &c, &d);
    if (a != 0 && b != 0 && c != 0) {
        const uint64_t tsc_hz = (uint64_t)c * b / a;
        if (tsc_hz >= 100000000ULL && tsc_hz <= 100000000000ULL) {
            *fs_per_cycle = 1000000000000000ULL / tsc_hz;   // 1e15 / Hz
            return *fs_per_cycle != 0;
        }
    }

    /* HPET 校准 fallback（init 自己的 HPET；不可用则返回 0） */
    const uint64_t us0 = now_ts_us();
    if (us0 == 0) return false;
    const uint64_t t0 = rdtsc_now();
    while (now_ts_us() - us0 < 10000ULL) asm volatile("pause");   // 10ms
    const uint64_t t1 = rdtsc_now();
    const uint64_t ticks = t1 - t0;
    if (ticks == 0) return false;

    /* fs/tick = 10ms * 1e9 ns/ms 换算成飞秒 / ticks = 1e13 / ticks */
    *fs_per_cycle = 10000000000000ULL / ticks;
    return *fs_per_cycle != 0;
}

void ensure_anchored()
{
    if (g_ready) return;
    g_ready = true;   // 先置位：RTC 失败也不重试（每次重试仍是同一个坏 CMOS）

    uint64_t rtc_s = 0;
    if (rtc_read_posix_s(&rtc_s)) g_anchor_posix_s = rtc_s;

    const uint8_t env = probe_env();
    g_use_tsc = probe_tsc_fs_per_cycle(env, &g_fs_per_cycle);

    /* 锚点：TSC 模式记 TSC，否则记 HPET 微秒（TCG 的虚拟时基） */
    g_anchor_tsc     = rdtsc_now();
    g_anchor_hpet_us = now_ts_us();
}

/// TSC ticks → 纳秒（两段式，避免 __uint128_t 除法拖 libgcc 的 __udivti3）
uint64_t tsc_to_ns(uint64_t ticks)
{
    const uint64_t q = ticks / 1000000ULL;
    const uint64_t r = ticks % 1000000ULL;
    return q * g_fs_per_cycle + (r * g_fs_per_cycle) / 1000000ULL;
}

} // namespace

void init_time_now(wall_clock_point_t* out)
{
    if (out == nullptr) return;
    ensure_anchored();

    uint64_t elapsed_ns = 0;
    if (g_use_tsc && g_fs_per_cycle != 0) {
        elapsed_ns = tsc_to_ns(rdtsc_now() - g_anchor_tsc);
    } else {
        const uint64_t us = now_ts_us();
        if (us > g_anchor_hpet_us)
            elapsed_ns = (us - g_anchor_hpet_us) * 1000ULL;
    }

    const uint64_t total_ns = g_anchor_posix_s * NS_PER_S + elapsed_ns;
    out->posix_s     = total_ns / NS_PER_S;
    out->nanoseconds = (uint32_t)(total_ns % NS_PER_S);
}

uint32_t init_time_x2apic_id()
{
    uint32_t lo, hi;
    /* IA32_APIC_BASE[10] = x2APIC enable */
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
    const uint64_t apic_base = ((uint64_t)hi << 32) | lo;
    if (apic_base & (1ULL << 10)) {
        asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x802u));
        return lo;
    }
    /* xAPIC 模式：CPUID.1H.EBX[31:24] = 初始 APIC ID（不碰 MMIO） */
    uint32_t a, b, c, d;
    cpuid_leaf(1u, 0, &a, &b, &c, &d);
    return b >> 24;
}

/* ── 原始 TSC 口径（声明与纪律见 init_time.h）── */

uint64_t init_tsc_now()
{
    return rdtsc_now();      // 纯 rdtsc：不锚定、不换算，任何时刻都能调
}

uint64_t init_tsc_fs_per_tick()
{
    ensure_anchored();       // 幂等；HPET 之后调用才拿得到实测校准
    return g_use_tsc ? g_fs_per_cycle : 0;
}

uint64_t init_tsc_to_ns(uint64_t ticks)
{
    ensure_anchored();
    if (!g_use_tsc || g_fs_per_cycle == 0) return 0;
    return tsc_to_ns(ticks);
}
