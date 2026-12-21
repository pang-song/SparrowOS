#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "log/printk.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "ktime.h"
#include "util/lock.h"
#include "exec_env_detect.h"

#include <cerrno>
extern "C" bool cmpxchg16b(void* ptr, void* expected, const void* desired);
extern uint32_t logical_processor_count;
extern vm_interval conjucnt_GSs;

// ── 辅助：id → gs_complex_t* 解析 ─────────────────────────────────
static gs_complex_t* resolve_target(uint32_t id, bool is_apicid)
{
    if (is_apicid)
        return g_gs_by_apicid[id];

    if (id >= logical_processor_count)
        return nullptr;
    return (gs_complex_t*)(conjucnt_GSs.vbase() + id * GS_COMPLEX_STRIDE);
}

// ── 辅助：取目标的 x2APIC ID（从 slot[1] 编码提取） ──────────────
static uint32_t target_x2apicid(gs_complex_t* cx)
{
    return (uint32_t)(cx->slots[PROCESSOR_ID_GS_INDEX] >> 32);
}

// ── 辅助：构建定向 ICR ────────────────────────────────────────────
static x2apic::x2apic_icr_t make_ipi_icr(uint8_t vec, uint32_t dest_apicid)
{
    x2apic::x2apic_icr_t icr = {};
    icr.raw=0;
    icr.param.level = 1;        // assert, 不是 INIT de-assert                                                                                                                       
    icr.param.trigger_mode = 0; // edge（已经是 0，显式写出更好）  
    icr.param.vector               = vec;
    icr.param.delivery_mode        = LAPIC_PARAMS_ENUM::DELIVERY_MODE_T::FIXED;
    icr.param.destination_mode     = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL;
    icr.param.destination_shorthand= LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::NO_SHORTHAND;
    icr.param.destination.id       = dest_apicid;
    return icr;
}
// ── 定向 resched IPI ──────────────────────────────────────────────
// 用途：跨核唤醒后把目标核从 idle/hlt 或长任务里踢进调度器。
// 只写 ICR，不等待结果，因此可在中断上下文调用（RX/TX 完成路径）。
// 目标核的 IPI_RESCHED 处理体是 resched()，它自带「正在调度」门，
// 重复投递是幂等的。
extern "C" void send_resched_ipi(uint32_t processor_id)
{
    if (processor_id >= logical_processor_count)
        return;
    const uint32_t apicid = tran_get_x2apic_id(processor_id);
    if (apicid == 0xFFFFFFFFu)
        return;
    x2apic::x2apic_driver::raw_send_ipi(
        make_ipi_icr(ipi_vecs::IPI_RESCHED, apicid));
}

extern "C" bool cacheline_wait(void* addr);// false=store 唤醒, true=超时/其他
// ── 轮询辅助：等待 slot.lo64 变为 1 ────────────────────────────
// KVM/BARE_METAL + WAITPKG → UMONITOR + cacheline_wait
// TCG / 无 WAITPKG         → pause() spin
// 返回 true=预期值到达, false=超时
static bool ipi_wait_lo(volatile __uint128_t* slot, uint64_t deadline_us)
{
    /* 单次 WAITPKG 探测 (CPUID leaf 0x07, subleaf 0, ECX bit 5) */
    static bool waitpkg_checked = false;
    static bool has_waitpkg = false;
    if (!waitpkg_checked) {
        cpuid_tmp cpuid7(0x07, 0x00);
        has_waitpkg = (cpuid7.ecx >> 5) & 1;
        waitpkg_checked = true;
    }

    /* 只读 lo64，避免编译器生成 __uint128_t 分裂读 */
    volatile uint64_t* lo = (volatile uint64_t*)slot;

    if (g_env == ENV_TCG || !has_waitpkg) {
        /* TCG / 无 WAITPKG → pause 自旋 */
        while (*lo != 1) {
            if (ktime::get_microsecond_stamp() >= deadline_us) {
                asm volatile("mfence" ::: "memory");
                if (*lo == 1) return true;
                return false;
            }
            asm volatile("pause");
        }
        return true;
    }

    /* KVM / BARE_METAL + WAITPKG → UMONITOR + cacheline_wait */
    while (*lo != 1) {
        if (ktime::get_microsecond_stamp() >= deadline_us) {
            asm volatile("mfence" ::: "memory");
            if (*lo == 1) return true;
            return false;
        }
        cacheline_wait((void*)slot);
    }
    return true;
}

/* ===================================================================
 * ipi_rpc_context_assert — v4 规范 R1/R3 硬断言
 * ===================================================================
 * 核间 RPC（returnable/fly）只允许「内核线程态 + 不持 IF=0 临界区」调用。
 * 两者等价于入口 IF==1：中断门（IPI/#PF 等）与 *_interrupt_about_guard
 * 临界区都会把 IF 置 0。违规即 panic——而不是退化成关中断互等死锁。
 */
static inline void ipi_rpc_context_assert(const char* who)
{
    if (local_irq_enabled())
        return;
    panic_v2(nullptr, "%s (RPC called with IF=0)",
             (who ? who : "(no message)"));
}

/* ===================================================================
 * returnable_ipi_send — 返回型 IPI
 * ===================================================================
 * 抢占目标 slot → 发送 IPI_RETURNABLE → 轮询结果（10ms 超时）
 * 返回值: hi64=fn(arg) 返回值, lo64=结果码
 *   1=成功, 2=抢占失败(BUSY), 3=超时, 4=目标不存在
 */
__uint128_t returnable_ipi_send(ipi_package_t *package)
{
    gs_complex_t* complex = resolve_target(package->id, package->is_apicid);
    if (!complex)
        return (__uint128_t)0 << 64 | 4;   // 不存在

    ipi_rpc_context_assert("returnable_ipi_send: RPC called with IF=0 (must be thread ctx, no IF=0 critical section)");
    // 等待对端回写 slot 期间必须保持 IF=1：否则对端（同样可能在等我们）的 IPI 无法投递，
    // 两个 shootdown 互等即成死锁。slot 抢占本身是 try-lock，不依赖关中断。
    enable_interrupt_guard irq;

    /* 抢占 slot */
    __uint128_t expected = 0;
    __uint128_t desired  = package->func
                         | ((__uint128_t)(uint64_t)package->arg << 64);
    if (!cmpxchg16b(&complex->local_ipi_complex, &expected, &desired))
        return (__uint128_t)0 << 64 | 2;   // BUSY

    /* 发 IPI */
    uint32_t dest_apicid = package->is_apicid
        ? package->id
        : target_x2apicid(complex);
    x2apic::x2apic_driver::raw_send_ipi(make_ipi_icr(ipi_vecs::IPI_RETURNABLE, dest_apicid));

    /* 轮询结果：lo64 != func → target 已消费并写回 */
    uint64_t deadline = ktime::get_microsecond_stamp() + 100000;  // 100ms (真机 10ms 太紧)
    if (!ipi_wait_lo(&complex->local_ipi_complex, deadline)) {
        // R6 迟到消费重检：
        //  (a) 若对端在 deadline 后瞬间回写(lo64==1)，按成功处理（不丢这次失效）；
        //  (b) 否则确认 slot 仍是本次 armed 的 request 再原子释放；
        //      若既非回写也非本请求，则不强写（避免与 target 回写竞争）——直接放弃。
        for (;;) {
            __uint128_t cur = complex->local_ipi_complex;
            if ((uint64_t)cur == 1) {                       // (a) 已回写结果
                uint64_t res = (uint64_t)(cur >> 64);
                __uint128_t z = 0;
                cmpxchg16b(&complex->local_ipi_complex, &cur, &z);
                return (__uint128_t)res << 64 | 1;
            }
            if (cur == desired) {                           // (b) 仍是我们的请求 → 释放
                __uint128_t z = 0;
                if (cmpxchg16b(&complex->local_ipi_complex, &cur, &z))
                    return (__uint128_t)0 << 64 | 3;        // 超时
                continue;                                   // 竞争：重读
            }
            return (__uint128_t)0 << 64 | 3;                // 非预期态（try-lock 下不应发生）
        }
    }
    __uint128_t val = complex->local_ipi_complex;
    uint64_t result = (uint64_t)(val >> 64);
     __uint128_t release_zero=0;
    cmpxchg16b(&complex->local_ipi_complex, &val, &release_zero);     // 释放槽
    return (__uint128_t)result << 64 | 1;  // 成功
}

/* ===================================================================
 * fly_ipi_send — 跑飞型 IPI（不等待结果）
 * ===================================================================
 * 抢占目标 slot → 发送 IPI_RUNAWAY → 立即返回
 * 返回值: lo64=结果码（1=成功, 2=抢占失败, 4=目标不存在）
 */
uint64_t fly_ipi_send(ipi_package_t *package)
{
    gs_complex_t* complex = resolve_target(package->id, package->is_apicid);
    if (!complex) {
        pr_err("[DBG] fly_ipi_send: resolve_target(%u) = nullptr\n", (uint32_t)package->id);
        return 4;
    }
    ipi_rpc_context_assert("fly_ipi_send: RPC called with IF=0 (must be thread ctx, no IF=0 critical section)");
    // 同 returnable_ipi_send：确认消费/回写期间保持 IF=1，不得关中断。
    enable_interrupt_guard irq;

    __uint128_t expected = 0;
    __uint128_t desired  = package->func
                         | ((__uint128_t)(uint64_t)package->arg << 64);
    if (!cmpxchg16b(&complex->local_ipi_complex, &expected, &desired)) {
        return 2;   // BUSY
    }

    uint32_t dest_apicid = package->is_apicid
        ? package->id
        : target_x2apicid(complex);

    pr_info("[DBG] fly_ipi_send: dest_apicid=0x%llx (from slot[1]>>32)\n",
            (unsigned long long)(uint32_t)dest_apicid);

    x2apic::x2apic_icr_t icr = make_ipi_icr(ipi_vecs::IPI_RUNAWAY, dest_apicid);
    x2apic::x2apic_driver::raw_send_ipi(icr);

    /* 轮询确认：target 将 lo64 置 1 表示已消费 */
    uint64_t deadline = ktime::get_microsecond_stamp() + 100000;  // 100ms (真机 10ms 太紧)
    __uint128_t release_zero=0;
    if (!ipi_wait_lo(&complex->local_ipi_complex, deadline)) {
        pr_err("[DBG] fly_ipi_send: TIMEOUT, slot lo=0x%llx\n",
               (unsigned long long)(uint64_t)complex->local_ipi_complex);
        cmpxchg16b(&complex->local_ipi_complex, &desired, &release_zero);
        return 3;                         // 超时
    }
    __uint128_t val = complex->local_ipi_complex;
    cmpxchg16b(&complex->local_ipi_complex, &val, &release_zero);
    return 1;                               // 成功
}

/* ===================================================================
 * broadcast_halt — 广播停机（ALL_EXCLUDING_SELF，不碰 slot）
 * =================================================================== */
extern "C" void broadcast_halt()
{
    x2apic::x2apic_icr_t icr = {};
    icr.param.vector               = ipi_vecs::IPI_HALT;
    icr.param.delivery_mode        = LAPIC_PARAMS_ENUM::DELIVERY_MODE_T::FIXED;
    icr.param.destination_mode     = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL;
    icr.param.destination_shorthand= LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::ALL_EXCLUDING_SELF;
    icr.param.destination.id       = 0xFFFFFFFF;
    x2apic::x2apic_driver::raw_send_ipi(icr);
}

/* ===================================================================
 * halt_on — 定向停机（不碰 slot）
 * =================================================================== */
extern "C" void halt_on(uint32_t id, bool is_apicid)
{
    uint32_t apicid = is_apicid ? id : target_x2apicid(
        (gs_complex_t*)(conjucnt_GSs.vbase() + id * GS_COMPLEX_STRIDE));
    x2apic::x2apic_driver::raw_send_ipi(make_ipi_icr(ipi_vecs::IPI_HALT, apicid));
}