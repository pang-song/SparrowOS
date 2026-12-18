#include "ktime.h"
#include "util/OS_utils.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/core_hardwares/HPET.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/base.h"                            // MAX_PROCESSORS_COUNT
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/core_hardwares/tsc.h"
#include "arch/x86_64/core_hardwares/rtc.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"          // TOKEN_FLAG_MASK_TOKEN_SCHEDULE
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"   // returnable_ipi_send
#include "log/printk.h"
#include "exec_env_detect.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "memory/FreePagesAllocator.h"                       // 每核实例：精确页
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"               // PHYACC_VA
#include "debug/wraith_probe.h"   // WRAITH 取证：取时分派自证探针（H0/H1）
#include <new>                    // placement new：每核实例出生

// ── RTC 锚定状态 ─────────────────────────────────────────────
static bool        g_rtc_ready        = false;
static uint64_t    g_anchor_us;             // get_microsecond_stamp() at anchor
static uint64_t    g_anchor_epoch_us;       // RTC epoch microseconds at anchor
static int64_t     g_calib_offset_us;       // modify_time 校准偏移

// TSC 基准锚定（KVM/BARE）：tsc_regist() 标定完成前按 HPET 计时；标定完成后
// 首次取时把 TSC 锚到同一 HPET 读数上，之后用 (rdtsc - base_tsc) 外推。
// 这样不会在 tsc_regist 处从「HPET 自 init 启动累计」跳回「TSC 自 VM 启动累计」
// （后者含固件 OVMF 时间，且两个起点相差数百 ms）。
static bool     g_tsc_base_valid = false;
static uint64_t g_tsc_base_tsc   = 0;
static uint64_t g_tsc_base_us    = 0;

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

    // KVM / Bare metal：TSC 标定由 tsc_regist()（basic_init）完成，在那之前的
    // kernel 极早期日志（exec_env_prepare / FPA::Init / Welcome ...）tsc_fs_per_cycle
    // 仍为 0，换算只能得到 0。此时退回 init 已配置好的 HPET：
    // readonly_timer 在 exec_env_prepare 的 init_panic_early_support() 里就绪，
    // 早于 init_printk_bringup() 的首条 kernel 日志，因此这段日志时间戳可用。
    if (tsc_fs_per_cycle == 0 || readonly_timer == nullptr) {
        if (readonly_timer == nullptr) return 0;
        return readonly_timer->get_time_stamp_in_us();
    }
    // 标定刚完成：以当前 HPET 读数为锚，后续 TSC 外推与 HPET/init 时间轴连续。
    // 调用窗口在 basic_init（单 BSP、无并发），此后不再改写基准。
    if (!g_tsc_base_valid) {
        g_tsc_base_tsc   = rdtsc();
        g_tsc_base_us    = readonly_timer->get_time_stamp_in_us();
        g_tsc_base_valid = true;
    }
    return g_tsc_base_us + tsc_to_us(rdtsc() - g_tsc_base_tsc);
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

// ── 每核时钟事件队列实例 ─────────────────────────────────────
//   · 与每核调度域结构体（each_cpu_sched_cmplx）同命运：纯 RAM、内核生命周期、FPA 精确页 +
//     placement new（per_cpu_timer_base 含非平凡成员，不能 memset 代替构造）；
//   · 数组按 MAX_PROCESSORS_COUNT 取上限，只构造 ncpu 个；boot 已断言核数 ≤ 上限。
namespace
{
ktime::per_cpu_timer_base* g_timer_bases = nullptr;
uint32_t                   g_timer_ncpu  = 0;

constexpr uint64_t kArmMinUs         = 10;      // 武装下限（hrtick_start: 10000 ns）
constexpr uint64_t kArmDeadbandUs    = 5;       // 重编程死区（hrtick_needs_rearm: 5000 ns）
constexpr uint64_t kHangBackoffMaxUs = 100000;  // hang 退避上限（100 ms）
constexpr uint32_t kTickRetryMax     = 3;       // ISR 内连续处理轮数上限

inline ktime::per_cpu_timer_base& base_of_self()
{
    uint32_t cpu = fast_get_processor_id();
    if (cpu >= g_timer_ncpu) cpu = 0;   // 防御：boot 已断言核数 ≤ MAX_PROCESSORS_COUNT
    return g_timer_bases[cpu];
}
} // namespace

bool ktime::timer_base_ready() { return g_timer_bases != nullptr; }

ktime::per_cpu_timer_base& ktime::timer_base()
{
    static_assert(sizeof(per_cpu_timer_base) % 8 == 0, "timer base should stay 8B-aligned");
    return base_of_self();
}

bool ktime::timer_base_init(uint32_t ncpu)
{
    if (g_timer_bases != nullptr) return true;
    if (ncpu == 0) return false;
    if (ncpu > MAX_PROCESSORS_COUNT) ncpu = MAX_PROCESSORS_COUNT;

    const uint64_t bytes = sizeof(ktime::per_cpu_timer_base) * (uint64_t)ncpu;
    const uint64_t pages = (bytes + 0xFFFull) >> 12;
    KURD_t kurd{};
    const phyaddr_t pbase = FreePagesAllocator::alloc(
        pages << 12, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
    if (pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(kurd))
        return false;

    ktime::per_cpu_timer_base* p =
        reinterpret_cast<ktime::per_cpu_timer_base*>(PHYACC_VA(pbase));
    for (uint32_t i = 0; i < ncpu; ++i) new (&p[i]) ktime::per_cpu_timer_base();
    g_timer_ncpu  = ncpu;
    g_timer_bases = p;
    return true;
}

void ktime::per_cpu_timer_base::arm_if_needed(uint64_t now_us)
{
    const uint64_t next = next_deadline();
    if (next == 0) {
        if (armed_us != 0) { heart_beat_alarm::cancel_clock(); armed_us = 0; }
        return;
    }

    /* 过去的 deadline（或近到不足 10 µs）一律推到 now+10 µs：既不让硬件见到 0
     * （写 0 = 解除武装，绝不能当“立即”），也不给 timer DoS 留口子。 */
    uint64_t target = next;
    if (target < now_us + kArmMinUs) target = now_us + kArmMinUs;

    if (armed_us != 0) {
        if (target >= armed_us)                  return;   /* 更晚：吃提前中断更便宜 */
        if (armed_us - target <= kArmDeadbandUs) return;   /* 死区：不值得重写 MSR */
    }
    heart_beat_alarm::set_clock_by_offset(target - now_us);
    armed_us = target;
}

uint64_t ktime::timer_tick()
{
    /* 未就绪（boot 极早期）：维持旧行为（强制 resched），什么都不碰。 */
    if (g_timer_bases == nullptr) return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;

    per_cpu_timer_base& base = base_of_self();
    base.armed_us = 0;                    /* one-shot 已被消费 */

    bool     need_resched = false;
    uint32_t retries      = 0;
    const uint64_t entry  = get_microsecond_stamp();

    for (;;) {
        const uint64_t now = get_microsecond_stamp();
        timer_node* due = base.detach_due(now);
        if (due == nullptr) break;

        /* 先整批摘下再逐个回调：回调里可以自由 insert/cancel，树始终一致。 */
        for (timer_node* n = due; n != nullptr; ) {
            timer_node* nx = n->next_due;
            n->next_due = nullptr;
            if (n->kind == node_kind::timeslice) {
                /* 常驻槽位：不回池、不重插；由 sched() 出口的 renew 重设。 */
                need_resched = true;
            } else if (n->func != nullptr &&
                       (n->func(n->ctx) & TOKEN_FLAG_MASK_TOKEN_SCHEDULE) != 0) {
                need_resched = true;
            }
            n = nx;                       /* 节点归属主：这里不释放 */
        }

        if (++retries < kTickRetryMax) continue;   /* 还有到期项 → 再扫一轮 */

        /* 连续 kTickRetryMax 轮都还有到期项：判定 hang（回调太慢 / 被虚拟化拖走），
         * 主动退避，避免中断活锁。对齐 hrtimer_interrupt 的 retries/hang_detected。 */
        const uint64_t now2 = get_microsecond_stamp();
        const uint64_t next = base.next_deadline();
        ++base.nr_retries;
        if (next != 0 && next <= now2) {
            const uint64_t delta = now2 - entry;
            if (delta > base.max_hang_us) base.max_hang_us = (uint32_t)delta;
            uint64_t backoff = delta;
            if (backoff < kArmMinUs)         backoff = kArmMinUs;
            if (backoff > kHangBackoffMaxUs) backoff = kHangBackoffMaxUs;
            heart_beat_alarm::set_clock_by_offset(backoff);
            base.armed_us = now2 + backoff;
            return need_resched ? TOKEN_FLAG_MASK_TOKEN_SCHEDULE : 0;
        }
        break;
    }

    base.arm_if_needed(get_microsecond_stamp());
    return need_resched ? TOKEN_FLAG_MASK_TOKEN_SCHEDULE : 0;
}

void ktime::renew_slice(uint64_t ddline_us)
{
    if (g_timer_bases == nullptr) return;
    per_cpu_timer_base& base = base_of_self();
    if (!base.renew_timeslice(ddline_us)) {
        /* 只可能是「同一节点重复插入」= 逻辑违约。就地停住，不带着坏队列跑。 */
        pr_err("[ktime] renew_timeslice: duplicate insert cpu=%u\n",
               (uint32_t)fast_get_processor_id());
        for (;;) asm volatile("cli; hlt" ::: "memory");
    }
    base.arm_if_needed(get_microsecond_stamp());
}

// ── 通用定时事件 ─────────────────────────────────────────────
namespace
{
/* 在属主核的 IPI 处理体里执行：把节点从本核队列摘掉。
 * IPI 处理体天然 IF=0，与同核时钟 ISR 互斥 ⇒ 不需要额外锁。 */
uint64_t timer_erase_on_owner(void* arg)
{
    ktime::timer_node* n = (ktime::timer_node*)arg;
    return base_of_self().erase(*n) ? 1ull : 0ull;
}
} // namespace

bool ktime::timer_register(timer_node& n, uint64_t ddline_us,
                           uint64_t (*fn)(void*), void* ctx)
{
    if (g_timer_bases == nullptr)          return false;
    if (fn == nullptr || ddline_us == 0)   return false;   /* 0 = 「未武装」，保留 */
    if (n.rb.queued)                       return false;   /* 已在某条队列里 */

    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    per_cpu_timer_base& b = base_of_self();
    n.ddline_us = ddline_us;
    n.seq       = b.next_seq();
    n.func      = fn;
    n.ctx       = ctx;
    n.kind      = node_kind::generic;
    n.owner_cpu = (uint8_t)fast_get_processor_id();
    n.next_due  = nullptr;
    const bool ok = b.insert(n);
    if (ok) b.arm_if_needed(get_microsecond_stamp());
    if (flags & (1ull << 9)) asm volatile("sti" ::: "memory");
    return ok;
}

ktime::cancel_result ktime::timer_cancel_sync(timer_node& n)
{
    if (g_timer_bases == nullptr) return cancel_result::failed;

    const uint32_t self = (uint32_t)fast_get_processor_id();
    if (n.owner_cpu == self) {
        /* 同核：cli 后与时钟 ISR 互斥，摘到就是摘到、摘不到就是已经到期。 */
        uint64_t flags;
        asm volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
        const bool erased = base_of_self().erase(n);
        if (flags & (1ull << 9)) asm volatile("sti" ::: "memory");
        return erased ? cancel_result::cancelled : cancel_result::already_fired;
    }

    /* 跨核：让属主核自己摘（每核队列 CPU-local，绝不代写别人的队列）。
     * 回调若正在跑，等它跑完；返回之后回调不会再执行。 */
    ipi_package_t ipi{};
    ipi.arg           = &n;
    ipi.func          = (uint64_t)&timer_erase_on_owner;
    ipi.id            = n.owner_cpu;
    ipi.is_apicid     = false;
    ipi.is_returnable = true;
    const __uint128_t res = returnable_ipi_send(&ipi);
    const uint64_t lo = (uint64_t)res;
    if (lo == 1)
        return ((uint64_t)(res >> 64) != 0) ? cancel_result::cancelled
                                            : cancel_result::already_fired;

    pr_err("[ktime] timer_cancel_sync: remote erase failed lo=%llu owner=%u\n",
           (unsigned long long)lo, (uint32_t)n.owner_cpu);
    return cancel_result::failed;
}

// ── Heart beat alarm ─────────────────────────────────────────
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
