/**
 * init_time.cpp — init.elf 世界的墙钟（RTC 锚定 + TSC/HPET 外推）
 *
 * 为什么单独一份而不是直接链 kernel 的 time.cpp/tsc.cpp/rtc.cpp：
 *   · 那三个 TU 属于 kernel.elf 的 x86_arch/中核构建（依赖 GS 槽位、kpool
 *     分配器、kernel 窗口等），init.elf 的链接集里没有它们；
 *   · init 世界只需要"一次调用给一个相干 {POSIX 秒, 秒内纳秒}"，锚定一次
 *     RTC、之后外推即可，不需要定时器/校准偏移那套。fullmemdump 的 note
 *     时间窗口与 RavenFS 的 inode 时间戳都从这里取，保证两边不打架。
 *   判据（TCG 下 TSC 不可信；KVM/BARE 还要 CPUID.80000007H:EDX[8] 的
 *   invariant 承诺，再谈 CPUID 0x15 或 HPET 校准）与 kernel `tsc_regist()`
 *   保持同一口径，避免两份"环境决定 TSC 命运"分叉。差别只有一条：kernel
 *   缺能力就 panic（调度器没时基活不了），init 缺能力只降级 + 如实记账。
 */
#include "init/util/init_time.h"
#include "init/util/printk.h"       // [tsc] 自述横幅
#include "init/util/hpet_early.h"   // g_init_hpet_settled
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

/* ── TSC 能力探测（tsc-invariant 驱动的 init 侧状态）── */
bool g_tsc_probed = false;         ///< 探测只做一次
init_tsc_caps g_tsc_caps{};        ///< 首次探测后冻结；source 指向 rodata

/* TSC 定序读：lfence 把此前所有 load（含 UC MMIO）压到 rdtsc 之前。
 * 与 util/ns_timer.h 的 tsc_counter 同一手法 —— 那边是策略对象，这边是
 * "本模块只此一份"的原始读数，两者不互相调用（避免 init 侧引入虚表开销与
 * 对象生命周期问题）。 */
uint64_t rdtsc_now()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* ── CMOS RTC：读取归 src/arch/x86_64/core_hardwares/x86_arch/cmos_rtc.cpp（init/panic 共用一份，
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

/* ── TSC 能力：invariant / TSC-deadline（与 kernel tsc_regist() 同判据）── */

/* CPUID.80000007H:EDX[8] = InvariantTSC —— "TSC 恒速"这条语义的唯一来源。
 * 先查扩展叶最大值：老 CPU 上 0x80000007 可能根本不存在，直接 cpuid 会
 * 读到别的内容（低叶回绕），必须挡掉。 */
bool probe_tsc_invariant()
{
    uint32_t a, b, c, d;
    cpuid_leaf(0x80000000u, 0, &a, &b, &c, &d);   // 扩展叶最大值
    if (a < 0x80000007u) return false;
    cpuid_leaf(0x80000007u, 0, &a, &b, &c, &d);
    return (d & (1u << 8)) != 0;
}

/* CPUID.1H:ECX[24] = TSC-deadline。init 世界不用（没有 LAPIC 定时器需求），
 * 但记下来：这是 kernel 侧 tsc_regist() 的同一条硬前提，跨世界对账要用。 */
bool probe_tsc_deadline()
{
    uint32_t a, b, c, d;
    cpuid_leaf(1u, 0, &a, &b, &c, &d);
    return (c & (1u << 24)) != 0;
}

/* ── 频率标定：CPUID.15H 优先，HPET 校准兜底 ── */
bool probe_tsc_fs_per_cycle(uint8_t env, uint64_t* fs_per_cycle,
                            uint64_t* hz_out, const char** source)
{
    if (env == ENV_TCG) return false;   // TCG：TSC 不靠谱（与 kernel 一致）

    /* CPUID.15H：freq = ecx * ebx / eax（Hz）。ecx = 晶振频率，很多平台上
     * 直接给 0 → 本路作废，落到 HPET 实测。 */
    uint32_t a, b, c, d;
    cpuid_leaf(0x15u, 0, &a, &b, &c, &d);
    if (a != 0 && b != 0 && c != 0) {
        const uint64_t tsc_hz = (uint64_t)c * b / a;
        if (tsc_hz >= 100000000ULL && tsc_hz <= 100000000000ULL) {
            *fs_per_cycle = 1000000000000000ULL / tsc_hz;   // 1e15 / Hz
            if (*fs_per_cycle != 0) {
                *hz_out  = tsc_hz;      // 取整前的值：横幅直接报这个
                *source  = "cpuid15";
                return true;
            }
        }
    }

    /* HPET 校准 fallback（init 自己的 HPET；不可用则返回 0）。
     * 注意 KVM 下的语义：guest TSC 可能被 VMM 缩放（TSC scaling），此时
     * CPUID.15 报的是主机晶振、不是 guest 的实际速率。kernel 侧靠 pvclock
     * 拿缩放系数，init 侧没有 pvclock —— 所以 KVM 下这段 HPET 实测比
     * CPUID.15 更接近真相，但目前仍按"CPUID.15 优先"的原顺序跑，留待
     * 有 KVM 实机需求时再调换（改了要在这里写理由）。 */
    const uint64_t us0 = now_ts_us();
    if (us0 == 0) return false;
    const uint64_t t0 = rdtsc_now();
    while (now_ts_us() - us0 < 10000ULL) asm volatile("pause");   // 10ms
    const uint64_t t1 = rdtsc_now();
    const uint64_t ticks = t1 - t0;
    if (ticks == 0) return false;

    /* fs/tick = 10ms * 1e9 ns/ms 换算成飞秒 / ticks = 1e13 / ticks */
    *fs_per_cycle = 10000000000000ULL / ticks;
    if (*fs_per_cycle == 0) return false;
    *hz_out = 1000000000000000ULL / *fs_per_cycle;   // 只有这个量级，取整误差 ~1ppm
    *source = "hpet_cal";
    return true;
}

/* 探测只做一次：能力、标定、信任判定。
 * 缺能力 = 降级记账，绝不 halt（init 是启动路径，停在这里整机白跑）。 */
void probe_tsc_once()
{
    if (g_tsc_probed) return;
    g_tsc_probed = true;

    const uint8_t env       = probe_env();
    const bool    invariant = probe_tsc_invariant();
    const bool    deadline  = probe_tsc_deadline();

    uint64_t    fs     = 0;
    uint64_t    hz     = 0;
    const char* source = "none";
    const bool  calibrated = probe_tsc_fs_per_cycle(env, &fs, &hz, &source);

    /* HPET 还没初始化（boot_salt 在 Phase 1a 就会经 init_time_now 触发本探测，
     * 早于 init_init 的 init_hpet_early）：此时 now_ts_us()==0 只表示「暂时没有
     * 校准时基」，不是「HPET 不可用」。不落账、不打横幅，留给 HPET 之后的
     * init_tsc_probe() 再探；否则会把 src=none/usable=0 永久钉死。 */
    if (env != ENV_TCG && !calibrated && !g_init_hpet_settled) {
        g_tsc_probed = false;
        return;
    }

    /* 三条同时成立才把 TSC 当时间用：非 TCG、恒速、有标定。
     * 不做"没有 invariant 也凑合用"——那不是降级，是造假数据。 */
    const bool usable = (env != ENV_TCG) && invariant && calibrated;

    g_tsc_caps.env          = env;
    g_tsc_caps.invariant    = invariant;
    g_tsc_caps.tsc_deadline = deadline;
    g_tsc_caps.usable       = usable;
    g_tsc_caps.fs_per_tick  = fs;      // 实测值原样保留（诊断用）
    g_tsc_caps.hz           = hz;
    g_tsc_caps.source       = source;

    g_use_tsc      = usable;
    g_fs_per_cycle = usable ? fs : 0;

    /* 一行自述：任何一份 init_log 都能自证时基是什么、换算系数多少。
     * 早期日志在 HPET 起来之前没有这条，属预期（那时候连横幅都打不出去）。 */
    const char* env_name = (env == ENV_KVM) ? "kvm"
                         : (env == ENV_TCG) ? "tcg" : "bare";
    init_printk("[tsc] env=%s invariant=%u deadline=%u src=%s "
                "tsc_hz=%lu fs_per_tick=%lu usable=%u",
                env_name,
                (unsigned)(invariant ? 1u : 0u),
                (unsigned)(deadline ? 1u : 0u),
                source,
                (unsigned long)hz,
                (unsigned long)fs,
                (unsigned)(usable ? 1u : 0u));
}

void ensure_anchored()
{
    if (g_ready) return;
    g_ready = true;   // 先置位：RTC 失败也不重试（每次重试仍是同一个坏 CMOS）

    uint64_t rtc_s = 0;
    if (rtc_read_posix_s(&rtc_s)) g_anchor_posix_s = rtc_s;

    probe_tsc_once();   // 幂等；init_main 通常已经在 HPET 之后调过一次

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

/* ── 对外：TSC 能力探测（tsc-invariant 驱动入口）── */

const init_tsc_caps& init_tsc_probe()
{
    probe_tsc_once();   // 幂等；首次调用打 [tsc] 横幅
    return g_tsc_caps;
}

bool init_tsc_trusted()
{
    probe_tsc_once();
    return g_tsc_caps.usable;
}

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
    return rdtsc_now();      // 定序读（lfence;rdtsc）；不锚定、不换算
}

uint64_t init_tsc_fs_per_tick()
{
    probe_tsc_once();        // 幂等；HPET 之后调用才拿得到 HPET 校准
    return g_use_tsc ? g_fs_per_cycle : 0;
}

uint64_t init_tsc_to_ns(uint64_t ticks)
{
    probe_tsc_once();
    if (!g_use_tsc || g_fs_per_cycle == 0) return 0;
    return tsc_to_ns(ticks);
}
