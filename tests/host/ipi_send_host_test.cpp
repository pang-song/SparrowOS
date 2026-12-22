// ipi_send_host_test.cpp — WP9B-2 returnable_ipi_send slot 原子读写/超时清理回归
//
// 被测：../../src/arch/x86_64/Interrupts/x86_ipi_send.cpp（与 kernel.elf 同源）
// 宿主桩：cmpxchg16b（互斥锁 + 16B 比较交换精确模拟，含可注入清槽 CAS 失败）、
//         x2apic raw_send_ipi、ktime、irq guard、panic_v2、klog::printk。
// 覆盖：
//   · 正常成功：target 写 result_box → 结果返回 + 槽清零；
//   · 槽忙碌：BUSY(2) 与 arm_busy 诊断计数；
//   · 目标不存在：4；
//   · 超时确认仍为本请求：清槽 + 返回 3 + timeout_cleared；
//   · 超时遇到非预期非零残留态：诊断计数 + CAS 清槽（修复旧实现不清槽导致恒 BUSY）；
//   · 清槽 CAS 失败：循环重读重试直至成功（成功路径与超时路径各覆盖一次）；
//   · 诊断快照/reset 字段保持。

#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/cpuid_intel.h"
#include "exec_env_detect.h"
#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "ktime.h"
#include "util/lock.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##IPI_SEND_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##IPI_SEND_HOST_FAIL## %s got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

/* ── 全局桩状态 ── */
std::mutex g_cas_mu;
/* 模拟待处理的清槽 CAS 失败次数（仅 expected!=0 && desired==0 的 CAS 生效）。 */
int g_clear_cas_fail_rem = 0;
uint64_t g_clear_cas_fail_total = 0;

enum raw_mode_t : int {
    RAW_NOOP = 0,       /* 只记录发送，不回写（模拟 target 未响应） */
    RAW_WRITE_RESULT,   /* 立即回写 result_box(hi=result, lo=1) */
};
raw_mode_t g_raw_mode = RAW_NOOP;
uint64_t g_raw_result = 0;
uint64_t g_raw_send_calls = 0;
uint32_t g_last_icr_dest = 0;
uint8_t g_last_icr_vec = 0;

/* ktime：首次调用返回 0（用于 deadline 基准），之后返回 200000 以立即触发超时。 */
uint64_t g_ktime_calls = 0;
bool g_ktime_expire = false;
void (*g_on_ktime_tick)(void) = nullptr;

} // namespace

/* ── 被测文件所需的外部符号桩 ── */
static gs_complex_t g_host_gs;
static gs_complex_t* g_host_gs_by_apicid[8] = {
    &g_host_gs, &g_host_gs, &g_host_gs, &g_host_gs,
    &g_host_gs, &g_host_gs, &g_host_gs, &g_host_gs,
};
gs_complex_t** g_gs_by_apicid = g_host_gs_by_apicid;
uint32_t logical_processor_count = 8;
vm_interval conjucnt_GSs{};
runtime_env g_env = ENV_TCG;

extern "C" bool cmpxchg16b(void* ptr, void* expected, const void* desired)
{
    std::lock_guard<std::mutex> lk(g_cas_mu);
    const bool equal = (std::memcmp(ptr, expected, 16) == 0);
    if (!equal) {
        std::memcpy(expected, ptr, 16);
        return false;
    }
    const uint64_t dlo = *static_cast<const uint64_t*>(desired);
    const uint64_t dhi = *(static_cast<const uint64_t*>(desired) + 1);
    const uint64_t elo = *static_cast<const uint64_t*>(expected);
    /* 清槽 CAS（expected 非 0、desired == 0）可注入一次失败；写回侧语义同
     * 真实 cmpxchg16b 失败：expected 得到内存当前 128-bit 值。 */
    if (dlo == 0 && dhi == 0 && elo != 0 && g_clear_cas_fail_rem > 0) {
        --g_clear_cas_fail_rem;
        ++g_clear_cas_fail_total;
        std::memcpy(expected, ptr, 16);
        return false;
    }
    std::memcpy(ptr, desired, 16);
    return true;
}

extern "C" bool cacheline_wait(void*)
{
    return false;
}

extern "C" uint32_t tran_get_x2apic_id(uint32_t processor_id)
{
    return processor_id;
}

void cpuid(uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx)
{
    (void)eax;
    if (ebx) *ebx = 0;
    if (ecx) *ecx = 0;   /* 无 WAITPKG，走 TCG pause 分支 */
    if (edx) *edx = 0;
}

bool local_irq_enabled()
{
    return true;
}

enable_interrupt_guard::enable_interrupt_guard()
    : if_enable_accept_interrupt(1)
{
}

enable_interrupt_guard::~enable_interrupt_guard() {}

namespace ktime {
uint64_t get_microsecond_stamp()
{
    const uint64_t call = ++g_ktime_calls;
    if (call == 1 && !g_ktime_expire) return 0;
    if (call == 1 && g_ktime_expire) return 0;
    if (g_on_ktime_tick) g_on_ktime_tick();
    return 200000;
}
} // namespace ktime

namespace klog {
void printk(level_t level, const char* fmt, ...)
{
    (void)level;
    (void)fmt;
}
} // namespace klog

extern "C" [[noreturn]] void panic_v2(x64_standard_context_v2* ctx,
                                      const char* fmt, ...)
{
    (void)ctx;
    (void)fmt;
    std::printf("##IPI_SEND_HOST_PANIC##\n");
    std::abort();
}

void x2apic::x2apic_driver::raw_send_ipi(x2apic::x2apic_icr_t icr)
{
    ++g_raw_send_calls;
    g_last_icr_dest = static_cast<uint32_t>(icr.param.destination.id);
    g_last_icr_vec = icr.param.vector;
    if (g_raw_mode == RAW_WRITE_RESULT) {
        g_host_gs.local_ipi_complex =
            ((__uint128_t)g_raw_result << 64) | 1;
    }
}

namespace {

void reset_env()
{
    g_host_gs.local_ipi_complex = 0;
    g_cas_mu.lock();
    g_clear_cas_fail_rem = 0;
    g_clear_cas_fail_total = 0;
    g_cas_mu.unlock();
    g_raw_mode = RAW_NOOP;
    g_raw_result = 0;
    g_raw_send_calls = 0;
    g_last_icr_dest = 0;
    g_last_icr_vec = 0;
    g_ktime_calls = 0;
    g_ktime_expire = true;
    g_on_ktime_tick = nullptr;
    returnable_ipi_diag_reset();
}

ipi_package_t make_pkg(uint32_t id, uint64_t func, void* arg)
{
    ipi_package_t p{};
    p.arg = arg;
    p.func = func;
    p.id = id;
    p.is_apicid = true;
    p.is_returnable = true;
    return p;
}

void test_success_clears_slot()
{
    reset_env();
    g_raw_mode = RAW_WRITE_RESULT;
    g_raw_result = 0xCAFEBABE12345678ull;
    ipi_package_t p = make_pkg(1, 0x1111222233334444ull,
                               reinterpret_cast<void*>(0x7777));
    __uint128_t r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 1, "success: lo result code 1");
    check_u64(static_cast<uint64_t>(r >> 64), g_raw_result,
              "success: hi result payload");
    check(g_host_gs.local_ipi_complex == 0, "success: slot cleared");
    check_u64(g_raw_send_calls, 1, "success: one raw_send_ipi");
    check_u64(g_last_icr_vec, ipi_vecs::IPI_RETURNABLE,
              "success: IPI vector RETURNABLE");
    check_u64(g_last_icr_dest, 1, "success: destination apicid");

    /* 清槽 CAS 第一次失败 → 重读重试成功，不残留槽，诊断记账。 */
    reset_env();
    g_raw_mode = RAW_WRITE_RESULT;
    g_raw_result = 0x55ull;
    g_cas_mu.lock();
    g_clear_cas_fail_rem = 1;
    g_cas_mu.unlock();
    r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 1, "cas retry: result code 1");
    check_u64(static_cast<uint64_t>(r >> 64), 0x55ull,
              "cas retry: result payload");
    check(g_host_gs.local_ipi_complex == 0, "cas retry: slot cleared");
    returnable_ipi_diag_t d{};
    returnable_ipi_diag_snapshot(&d);
    check_u64(d.release_cas_fail, 1, "cas retry: diag release_cas_fail=1");
}

void test_busy_and_missing()
{
    reset_env();
    g_host_gs.local_ipi_complex =
        ((__uint128_t)0x1234 << 64) | 0x5678;
    ipi_package_t p = make_pkg(1, 0xAAull, nullptr);
    __uint128_t r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 2, "busy: result code 2");
    check_u64(g_raw_send_calls, 0, "busy: no IPI sent");
    returnable_ipi_diag_t d{};
    returnable_ipi_diag_snapshot(&d);
    check_u64(d.arm_busy, 1, "busy: diag arm_busy=1");

    reset_env();
    p = make_pkg(99, 0xAAull, nullptr);   /* 越界 apicid 表项 */
    r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 4, "missing: result code 4");
}

void test_timeout_clears_owned_slot()
{
    reset_env();
    ipi_package_t p = make_pkg(1, 0xDEADBEEFull, nullptr);
    __uint128_t r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 3, "timeout: result code 3");
    check(g_host_gs.local_ipi_complex == 0, "timeout: owned slot cleared");
    returnable_ipi_diag_t d{};
    returnable_ipi_diag_snapshot(&d);
    check_u64(d.timeout_total, 1, "timeout: diag timeout_total=1");
    check_u64(d.timeout_cleared, 1, "timeout: diag timeout_cleared=1");
    check_u64(d.release_cas_fail, 0, "timeout: no cas retry");

    /* 超时清槽 CAS 第一次失败 → 重读重试后清槽成功。 */
    reset_env();
    g_cas_mu.lock();
    g_clear_cas_fail_rem = 1;
    g_cas_mu.unlock();
    r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 3, "timeout retry: result code 3");
    check(g_host_gs.local_ipi_complex == 0,
          "timeout retry: slot cleared after CAS retry");
    returnable_ipi_diag_snapshot(&d);
    check_u64(d.timeout_cleared, 1, "timeout retry: timeout_cleared=1");
    check_u64(d.release_cas_fail, 1, "timeout retry: release_cas_fail=1");
}

void injected_unexpected_slot_mutation()
{
    /* 在 timeout 检查点把槽改成非预期非零态（lo != 1 且 != desired）。 */
    g_host_gs.local_ipi_complex =
        ((__uint128_t)0xABCDEF01ull << 64) | 0x12345678ull;
}

void test_timeout_unexpected_state_is_cleared()
{
    reset_env();
    g_on_ktime_tick = injected_unexpected_slot_mutation;
    ipi_package_t p = make_pkg(1, 0xFEEDFACEull, nullptr);
    __uint128_t r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 3,
              "unexpected: result code 3 (timeout semantics)");
    check(g_host_gs.local_ipi_complex == 0,
          "unexpected: stray non-zero slot cleared (no permanent BUSY)");
    returnable_ipi_diag_t d{};
    returnable_ipi_diag_snapshot(&d);
    check_u64(d.timeout_total, 1, "unexpected: timeout_total=1");
    check_u64(d.timeout_unexpected, 1, "unexpected: timeout_unexpected=1");
    check_u64(d.last_unexpected_lo, 0x12345678ull,
              "unexpected: captured lo");
    check_u64(d.last_unexpected_hi, 0xABCDEF01ull,
              "unexpected: captured hi");

    /* 槽确实回到可再次抢占状态：下一次调用不再恒 BUSY。 */
    reset_env();
    g_raw_mode = RAW_WRITE_RESULT;
    g_raw_result = 7;
    r = returnable_ipi_send(&p);
    check_u64(static_cast<uint64_t>(r), 1,
              "unexpected: subsequent call acquires clean slot");
    check_u64(static_cast<uint64_t>(r >> 64), 7,
              "unexpected: subsequent call result payload");
}

} // namespace

int main()
{
    returnable_ipi_diag_reset();
    test_success_clears_slot();
    test_busy_and_missing();
    test_timeout_clears_owned_slot();
    test_timeout_unexpected_state_is_cleared();

    std::printf("##IPI_SEND_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
