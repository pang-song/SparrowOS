#include "arch/x86_64/core_hardwares/HPET.h"
#include "memory/all_pages_arr.h"
#include "ktime.h"
#include "memory/AddresSpace.h"
#include "util/OS_utils.h"
#include "log/printk.h"
#include "debug/wraith_probe.h"   // WRAITH 取证：取时 regs 自证探针（H1）

HPET_driver* readonly_timer = nullptr;



/* ── KURD 模板 ───────────────────────────────────────────────────── */
KURD_t HPET_driver::default_kurd() {
    return KURD_t(0, 0, module_code::DEVICES_CORE,
                  COREHARDWARES_LOCATIONS::LOCATION_CODE_HPET,
                  0, 0, err_domain::CORE_MODULE);
}
KURD_t HPET_driver::default_success() {
    KURD_t k = default_kurd();
    k.result = result_code::SUCCESS;
    k.level  = level_code::INFO;
    return k;
}

/* ═══════════════════════════════════════════════════════════════════
 * Init — HPET 初始化
 *
 * 时序（IA-PC HPET Spec 1.0a §3.2.6 建议 + 补充）：
 *   1. 读取 GCAP_ID，校验 counter_clk_period 非零
 *   2. 清零主计数器（ENABLE_CNF=0 时写 MAIN_CNT）
 *   3. 使能主计数器（ENABLE_CNF=1）
 *   4. 可选：禁用所有定时器中断（TN_INT_ENB_CNF=0）
 *
 * 注意：必须在 ENABLE_CNF=0 时写入 MAIN_CNT，否则行为未定义。
 * ═══════════════════════════════════════════════════════════════════ */
KURD_t HPET_driver::Init(vm_interval* entry) {
    using namespace COREHARDWARES_LOCATIONS::HPET_DRIVER_EVENTS::INIT_RESULTS::FAIL_REASONS;
    KURD_t fail = default_kurd();
    fail.event_code = COREHARDWARES_LOCATIONS::HPET_DRIVER_EVENTS::INIT;
    fail.result     = result_code::FAIL;
    fail.level      = level_code::ERROR;

    if (!entry || !entry->vbase()) {
        pr_err("[HPET] Init: invalid entry\n");
        fail.reason = INVALID_ACPI_ADDR;
        return fail;
    }

    regs = reinterpret_cast<HPET::reg_layout::head_regs_t*>(entry->vbase());

    // ── 1. 读取 GCAP_ID ───────────────────────────────────────────────
    HPET::reg_layout::GCAP_ID gcap;
    gcap.raw = regs->capabilities_id;

    hpet_timer_period_fs = gcap.counter_clk_period;
    if (hpet_timer_period_fs == 0) {
        pr_err("[HPET] counter_clk_period=0, unusable\n");
        fail.reason = COUNTER_PERIOD_ZERO;
        return fail;
    }


    pr_info("[HPET] rev=0x%x timers=%u counter=%s vendor=0x%x period=%llu fs\n",
            (uint32_t)gcap.rev_id, (uint32_t)(gcap.num_tim_cap + 1),
            (gcap.count_size_cap ? "64-bit" : "32-bit"),
            (uint32_t)gcap.vendor_id, (unsigned long long)(uint64_t)hpet_timer_period_fs);

    // ── 2/3. 主计数器：init.elf 的 hpet_early 已经配置并启动过它，kernel 只是
    //       收养同一块 MMIO 映射。若计数器已在跑就保持继续计数——在这里清零重来
    //       会让 init → kernel 的日志时间戳从 0 重置，破坏跨世界连续性。
    //       只有接手时计数器确实停着（未初始化）才清零并使能。
    HPET::reg_layout::GEN_CONFIG cfg;
    cfg.raw = regs->general_config;
    if (cfg.enable_cnf == 0) {
        regs->main_counter_value = 0;  // Spec §2.3.7: 仅当计数器停止时写入
        asm volatile("mfence" ::: "memory");
        cfg.enable_cnf = 1;
        regs->general_config = cfg.raw;
        asm volatile("mfence" ::: "memory");
    }

    // ── 4. 禁用所有定时器的中断（仅计数，不产生中断） ────────────────
    uint32_t timer_count = gcap.num_tim_cap + 1;
    if (timer_count >= 1) {
        HPET::reg_layout::TIMER_CONFIG_CAP tc;
        tc.raw = regs->timer0_config_cap;
        tc.tn_int_enb_cnf = 0;
        tc.tn_type_cnf    = 0;    // one-shot
        regs->timer0_config_cap = tc.raw;
    }
    if (timer_count >= 2) {
        HPET::reg_layout::TIMER_CONFIG_CAP tc;
        tc.raw = regs->timer1_config_cap;
        tc.tn_int_enb_cnf = 0;
        tc.tn_type_cnf    = 0;
        regs->timer1_config_cap = tc.raw;
    }
    if (timer_count >= 3) {
        HPET::reg_layout::TIMER_CONFIG_CAP tc;
        tc.raw = regs->timer2_config_cap;
        tc.tn_int_enb_cnf = 0;
        tc.tn_type_cnf    = 0;
        regs->timer2_config_cap = tc.raw;
    }

    pr_info("[HPET] Init done, main counter running\n");
    return default_success();
}

/* ═══════════════════════════════════════════════════════════════════
 * get_time_stamp_in_us — 返回自使能以来的微秒数
 *
 *   微秒数 = 主计数器值 × counter_clk_period(fs) / 10^9
 *
 * 使用 __uint128_t 避免 64-bit 乘法溢出。
 * 主计数器为 64-bit，周期为 32-bit，乘积 < 2^64 × 2^32 = 2^96，
 * 128-bit 运算足够。
 * ═══════════════════════════════════════════════════════════════════ */
uint64_t HPET_driver::get_time_stamp_in_us() {
    if (!regs) return 0;

    // WRAITH 取证（廉价、仅异常时写环）：regs 被踩 = 即将访问野地址。
    // wh02 CPU0：#PF CR2=0x75fbf48 —— regs 被换成了取时值。热路径只加一次比较。
    if (!wraith::kernel_va_ok(regs))
        WRAITH_LOG("H1 HPET-BAD-REGS pid=%u this=%llx regs=%llx rsp=%llx gs=%llx ra=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)this,
            (unsigned long long)(uint64_t)regs,
            (unsigned long long)wraith::rsp_now(),
            (unsigned long long)wraith::gs_now(),
            (unsigned long long)(uint64_t)__builtin_return_address(0));

    uint64_t count = regs->main_counter_value;
    __uint128_t fs = __uint128_t(count) * hpet_timer_period_fs;
    return uint64_t(fs / FS_per_mius);
}

/* ═══════════════════════════════════════════════════════════════════
 * dump_regs — 打印关键寄存器值（调试用）
 * ═══════════════════════════════════════════════════════════════════ */
void HPET_driver::dump_regs() {
    if (!regs) { pr_err("[HPET] regs=nullptr\n"); return; }

    HPET::reg_layout::GCAP_ID gcap;
    gcap.raw = regs->capabilities_id;
    HPET::reg_layout::GEN_CONFIG cfg;
    cfg.raw = regs->general_config;

    pr_info("[HPET] GCAP_ID  = 0x%llx (period=%llufs)\n",
            (unsigned long long)(uint64_t)gcap.raw,
            (unsigned long long)(uint64_t)gcap.counter_clk_period);
    pr_info("[HPET] CFG      = 0x%llx (enable=%u)\n",
            (unsigned long long)(uint64_t)cfg.raw, (uint32_t)cfg.enable_cnf);
    pr_info("[HPET] MAIN_CNT = 0x%llx (~%llu us)\n",
            (unsigned long long)(uint64_t)regs->main_counter_value,
            (unsigned long long)get_time_stamp_in_us());
}
