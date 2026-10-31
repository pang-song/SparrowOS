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
#include "util/cmos_rtc.h"          // CMOS 只读（init/panic 共用一份）

/* 时基契约在 log/printk.h（extern "C"）：init 世界由 hpet_early.cpp 提供
 * （无 HPET 时恒 0），kernel 世界由 init_printk.cpp 接 ktime。这里只取声明，
 * 不引 printk 的整套 sink 基础设施。 */
extern "C" uint64_t now_ts_us();

namespace {

/* ── 秒内纳秒上限 ── */
constexpr uint64_t NS_PER_S = 1000000000ULL;

/* ── 全局状态（单线程 init 世界，静态足够；首次调用懒初始化）── */
bool     g_ready        = false;
bool     g_use_tsc      = false;   ///< false = 只有 RTC 秒（TSC/HPET 均不可用）
uint64_t g_fs_per_cycle = 0;       ///< TSC 每 tick 的飞秒；0 = 不可用
uint64_t g_anchor_posix_s = 0;     ///< RTC 锚点：epoch 秒
uint64_t g_anchor_tsc     = 0;     ///< RTC 锚点处的 TSC
uint64_t g_anchor_hpet_us = 0;     ///< RTC 锚点处的 HPET 微秒

/* ── CMOS RTC：读取归 src/utils/cmos_rtc.cpp（init/panic 共用一份，
 *    只写地址锁存端口；这里只做"失败不锚定"的策略判断）── */
bool rtc_read_posix_s(uint64_t* out)
{
    cmos_datetime t{};
    if (!cmos_read_datetime(&t)) return false;
    *out = cmos_datetime_to_epoch_sec(t);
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
