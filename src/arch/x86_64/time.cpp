#include "ktime.h"
#include "util/OS_utils.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/core_hardwares/HPET.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/core_hardwares/tsc.h"
#include "arch/x86_64/core_hardwares/rtc.h"
#include "log/printk.h"
#include "exec_env_detect.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "debug/wraith_probe.h"   // WRAITH 取证：取时分派自证探针（H0/H1）

// ── RTC 锚定状态 ─────────────────────────────────────────────
static bool        g_rtc_ready        = false;
static uint64_t    g_anchor_us;             // get_microsecond_stamp() at anchor
static uint64_t    g_anchor_epoch_us;       // RTC epoch microseconds at anchor
static int64_t     g_calib_offset_us;       // modify_time 校准偏移

// ── TSC → 时间 换算 ──────────────────────────────────────────
//
// tsc_fs_per_cycle = TSC 每 tick 的 femtoseconds
//   microsecond = ( tsc_ticks * tsc_fs_per_cycle ) / FS_per_mius
//   nanosecond  = ( tsc_ticks * tsc_fs_per_cycle ) / fs_per_ns
//
// 用 __uint128_t 避免乘法溢出。

static inline uint64_t tsc_to_us(uint64_t ticks)
{
    return (uint64_t)((__uint128_t)ticks * tsc_fs_per_cycle / FS_per_mius);
}

static inline uint64_t tsc_to_ns(uint64_t ticks)
{
    return (uint64_t)((__uint128_t)ticks * tsc_fs_per_cycle / fs_per_ns);
}

/*
 * 时间戳分派：
 *
 *   TCG        → HPET（readonly_timer->get_time_stamp_in_us()）
 *   KVM/BARE   → TSC（tsc_to_us）
 *                 注意：KVM 下 guest TSC = host_TSC×ratio+offset，从 0 开始单调增长，
 *                        tsx_fs_per_cycle 来自 pvclock，包含 scaling 校正。
 *                        BARE_METAL 下 tsc_fs_per_cycle 来自 CPUID 0x15 或 HPET 校准。
 */
miusecond_time_stamp_t ktime::get_microsecond_stamp()
{
    if (g_env == ENV_TCG)
    {
        // WRAITH 取证（廉价、仅异常时写环）：分派指针被踩 = 即将 call 到野地址。
        // wh02：CPU1 经此路径 RIP=0 取指 #PF。热路径只加一次比较。
        if (!wraith::kernel_va_ok(readonly_timer))
            WRAITH_LOG("H0 KTIME-BAD-TIMER pid=%u timer=%llx rsp=%llx gs=%llx ra=%llx\n",
                (unsigned)fast_get_processor_id(),
                (unsigned long long)(uint64_t)readonly_timer,
                (unsigned long long)wraith::rsp_now(),
                (unsigned long long)wraith::gs_now(),
                (unsigned long long)(uint64_t)__builtin_return_address(0));
        return readonly_timer->get_time_stamp_in_us();
    }

    // KVM / Bare metal
    return tsc_to_us(rdtsc());
}

uint64_t ktime::get_nanosecond_stamp()
{
    if (g_env == ENV_TCG)
        return 0;

    // KVM / Bare metal
    return tsc_to_ns(rdtsc());
}

// ── 忙等 ─────────────────────────────────────────────────────
void ktime::microsecond_polling(uint64_t microseconds)
{
    uint64_t deadline = get_microsecond_stamp() + microseconds;
    while (get_microsecond_stamp() < deadline)
        asm volatile("pause");
}

// ── RTC 时间 ─────────────────────────────────────────────────
macro_tm ktime::GetTime_in_os()
{
    macro_tm t = {};
    t.utc_offset = 0x7FFF;

    if (!g_rtc_ready) {
        rtc_read_time(&t);
        g_anchor_us = get_microsecond_stamp();
        g_anchor_epoch_us = macro_tm_to_epoch_sec(&t) * 1000000ULL;
        g_rtc_ready = true;
        return t;
    }

    uint64_t now_us   = get_microsecond_stamp();
    uint64_t elapsed  = (now_us >= g_anchor_us) ? (now_us - g_anchor_us) : 0;
    int64_t  cur_epoch_us = (int64_t)g_anchor_epoch_us
                          + (int64_t)elapsed
                          + g_calib_offset_us;
    if (cur_epoch_us < 0)
        cur_epoch_us = 0;

    uint64_t sec  = (uint64_t)cur_epoch_us / 1000000ULL;
    uint64_t us_f = (uint64_t)cur_epoch_us % 1000000ULL;
    epoch_sec_to_macro_tm(sec, (uint16_t)(us_f / 1000), &t);
    return t;
}

int ktime::modify_time(macro_tm time)
{
    uint64_t given_epoch_us = macro_tm_to_epoch_sec(&time) * 1000000ULL;

    if (!g_rtc_ready) {
        g_anchor_us       = get_microsecond_stamp();
        g_anchor_epoch_us = given_epoch_us;
        g_calib_offset_us = 0;
        g_rtc_ready = true;
        return 0;
    }

    uint64_t now_us   = get_microsecond_stamp();
    uint64_t elapsed  = (now_us >= g_anchor_us) ? (now_us - g_anchor_us) : 0;
    int64_t  cur_epoch_us = (int64_t)g_anchor_epoch_us + (int64_t)elapsed;
    g_calib_offset_us = (int64_t)given_epoch_us - cur_epoch_us;
    return 0;
}

// ── 每核时钟事件队列 ─────────────────────────────────────────
//
// 排序键 (ddline_us, seq)：ddline 不同就按它；相同则按插入先后（FIFO）。
// 复合键保证「两个不同节点」的 Compare 永不返回 0 —— 于是
// deadline_queue::insert 返回 false 只可能是「同一节点重复插入」这一个真实 bug，
// 调用方可直接 panic，不用再猜是不是等键。
int ktime::timer_cmp(const timer_node& a, const timer_node& b)
{
    if (a.ddline_us != b.ddline_us) return a.ddline_us < b.ddline_us ? -1 : 1;
    if (a.seq       != b.seq)       return a.seq       < b.seq       ? -1 : 1;
    return 0;
}

// ── Heart beat alarm ─────────────────────────────────────────
//
// TCG        → lapic_timer_one_shot（虚拟时钟）
// KVM/BARE   → lapic_timer_tsc_ddline（硬件 TSC deadline）

void ktime::heart_beat_alarm::processor_regist()
{
    if (g_env == ENV_TCG)
        x2apic::lapic_timer_one_shot::processor_regist();
    else
        x2apic::lapic_timer_tsc_ddline::processor_regist();
}

void ktime::heart_beat_alarm::set_clock_by_stamp(miusecond_time_stamp_t stamp)
{
    if (g_env == ENV_TCG)
        x2apic::lapic_timer_one_shot::set_clock_by_stamp(stamp);
    else
        x2apic::lapic_timer_tsc_ddline::set_clock_by_stamp(stamp);
}

void ktime::heart_beat_alarm::set_clock_by_offset(miusecond_time_stamp_t offset)
{
    if (g_env == ENV_TCG)
        x2apic::lapic_timer_one_shot::set_clock_by_offset(offset);
    else
        x2apic::lapic_timer_tsc_ddline::set_clock_by_offset(offset);
}

void ktime::heart_beat_alarm::cancel_clock()
{
    if (g_env == ENV_TCG)
        x2apic::lapic_timer_one_shot::cancel_clock();
    else
        x2apic::lapic_timer_tsc_ddline::cancel_clock();
}

bool ktime::heart_beat_alarm::is_alarm_set()
{
    if (g_env == ENV_TCG)
        return x2apic::lapic_timer_one_shot::is_alarm_valid();
    else
        return x2apic::lapic_timer_tsc_ddline::is_alarm_valid();
}
