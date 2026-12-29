// ════════════════════════════════════════════════════════════════
// hpet_early.cpp（init.elf 摸黑时基）—— 参考 kernel 侧 HPET_driver / time.cpp
//
// v4：ACPI 表是 DRAM，经 init 世界窗口（PHYACC_VA）访问；HPET 寄存器是 MMIO，
// 不在窗口内——discover 只吐 PA，映射由 init_main 在 P1 里按 UC 完成，
// 本文件拿到映射好的 VA 再做寄存器编程。v3 的 modify_access 已随恒等表退休。
//
// XSDT 不在这里重新爬 gST：Phase 1a 的 XSDT_parse() 已在窗口有效时把
// XSDT 物理基址定格进 g_init_xsdt_pbase（见 init/init_xsdt.h）。
//
// 失败一律【静默】（无 HPET / period==0）：now_ts_us() 返回 0。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "init/util/hpet_early.h"

#include "firmware/gSTResloveAPIs.h"          // XSDT_Table / ACPI_Table_Header / HPET_SIGNATURE_UINT32
#include "arch/x86_64/core_hardwares/HPET.h"  // HPET::ACPItb::HPET_Table / reg_layout
#include "init/kernel_mmu.h"                  // PHYACC_VA（init 世界窗口）
#include "init/init_xsdt.h"                   // g_init_xsdt_pbase

namespace
{

constexpr u64 FS_PER_US = 1000000000ull;   // 1 µs = 1e9 fs

HPET::reg_layout::head_regs_t* g_hpet_regs = nullptr;
u64                       g_hpet_period_fs = 0;

// 摸黑找 HPET 表：XSDT（全局已定格，经窗口访问）→ 签名 "HPET" → Base_Address
phyaddr_t acpi_find_hpet_pa()
{
    if (!g_init_xsdt_pbase) return 0;

    auto* xsdt = (const XSDT_Table*)(uintptr_t)PHYACC_VA(g_init_xsdt_pbase);
    u64 ec = (xsdt->Header.Length - sizeof(ACPI_Table_Header)) / sizeof(u64);
    for (u64 i = 0; i < ec; ++i)
    {
        auto* hdr = (const ACPI_Table_Header*)(uintptr_t)PHYACC_VA(xsdt->Entry[i]);
        if (!hdr) continue;
        if (*(const u32*)hdr->Signature == HPET_SIGNATURE_UINT32)
            return ((const HPET::ACPItb::HPET_Table*)hdr)->Base_Address;
    }
    return 0;
}

}  // namespace

phyaddr_t g_init_hpet_pa = 0;
bool      g_init_hpet_settled = false;

phyaddr_t init_hpet_discover_pa()
{
    g_init_hpet_pa = acpi_find_hpet_pa();
    return g_init_hpet_pa;
}

void init_hpet_early(vaddr_t regs_va)
{
    g_init_hpet_settled = true;   // 本次初始化尝试已完成（成败都不再重试）
    if (!regs_va) return;                                   // 无 HPET：静默

    auto* regs = (HPET::reg_layout::head_regs_t*)regs_va;

    // 1) GCAP_ID：取 counter_clk_period（fs/tick）
    HPET::reg_layout::GCAP_ID gcap;
    gcap.raw = regs->capabilities_id;
    u64 period = gcap.counter_clk_period;
    if (period == 0) return;                             // 静默失败：不可用

    // 2) 停计数 → 清零主计数器 → 启计数（Spec §2.3.7：仅停机时可写 MAIN_CNT）
    HPET::reg_layout::GEN_CONFIG cfg;
    cfg.raw = regs->general_config;
    cfg.enable_cnf = 0;
    regs->general_config = cfg.raw;
    asm volatile("mfence" ::: "memory");

    regs->main_counter_value = 0;
    asm volatile("mfence" ::: "memory");

    cfg.enable_cnf = 1;
    regs->general_config = cfg.raw;
    asm volatile("mfence" ::: "memory");

    // 3) 关 timer0..2 中断（只计数）。head_regs_t 是 packed，不能取字段引用 —— 用宏原地读改写。
    u32 timer_count = (u32)gcap.num_tim_cap + 1;
#define HPET_DISABLE_TIMER(REG)                        \
    do {                                               \
        HPET::reg_layout::TIMER_CONFIG_CAP _tc;        \
        _tc.raw = (REG);                               \
        _tc.tn_int_enb_cnf = 0;                        \
        _tc.tn_type_cnf    = 0;                        \
        (REG) = _tc.raw;                               \
    } while (0)
    if (timer_count >= 1) HPET_DISABLE_TIMER(regs->timer0_config_cap);
    if (timer_count >= 2) HPET_DISABLE_TIMER(regs->timer1_config_cap);
    if (timer_count >= 3) HPET_DISABLE_TIMER(regs->timer2_config_cap);
#undef HPET_DISABLE_TIMER

    g_hpet_period_fs = period;
    g_hpet_regs      = regs;
}

// ── 时基接口（与 log/printk.h / kcirclebufflogMgr.h 同一约定：微秒）──
// 不用 __uint128_t 除法（会引 __udivti3 / libgcc）：拆成 64 位运算。
//   us = (count / 1e9) * period + (count % 1e9) * period / 1e9
// 第二项 < 1e9 * period ≤ 1e9 * 2^32 < 2^63 安全；实际 period ~7e7（~14.3MHz）时首项亦远不溢出。
extern "C" u64 now_ts_us()
{
    if (!g_hpet_regs) return 0;
    u64 count = g_hpet_regs->main_counter_value;
    u64 q = count / FS_PER_US;
    u64 r = count % FS_PER_US;
    return q * g_hpet_period_fs + (r * g_hpet_period_fs) / FS_PER_US;
}
