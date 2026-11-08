/**
 * r8169_reset_experiment.cpp — 复位判据的独立实体机实验（第二跳 2b）
 *
 * 契约与流程见 r8169_reset_experiment.h 头注释。本文件是**实验**，不是驱动：
 *   · 只在这里写“哨兵环基址”（驱动的 TX 路径永远不这么做）；
 *   · 结论分「契约项」（PASS/FAIL）与「事实项」（OBSERVE/SKIP）——
 *     真机上“复位清掉了环基址”与“没清掉”都是有效数据，后者不该被判成
 *     驱动错误，但必须记下来（第三跳写自己的环基址时要用）。
 *
 * 安全边界（写之前先想清楚）：
 *   · 哨兵值不指向任何真实内存，且 `ChipCmd` 的 TxEnb/RxEnb 在被复位清零前
 *     也没有被置起，所以**不会有任何 DMA 发生**；
 *   · 与探针一样，除了 BAR 尺寸探测（locate 内，恢复原值）与必要的
 *     Command.MEM（open_window 内，恢复原值）之外，配置空间不动；
 *   · 结束前解除窗口与 ECAM 映射，P1 台账不残留。
 */
#include "init/core_hardwares/r8169/r8169_reset_experiment.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

// 哨兵环基址：纯模式常量，不指向任何真实内存，也不含任何机器事实。
// 取两个互不相同、页对齐、且低位非零的值，便于在日志里一眼看出“这是实验写的”。
constexpr uint64_t kCanaryTxRingBase = 0x5EED1000ull;
constexpr uint64_t kCanaryRxRingBase = 0x5EED2000ull;

uint64_t ring_base(const r8169::controller& ctl, uint32_t off_lo, uint32_t off_hi)
{
    return static_cast<uint64_t>(ctl.r32(off_lo)) |
           (static_cast<uint64_t>(ctl.r32(off_hi)) << 32);
}

void write_ring_base(r8169::controller& ctl, uint32_t off_lo, uint32_t off_hi,
                     uint64_t base)
{
    ctl.w32(off_lo, static_cast<uint32_t>(base & 0xFFFFFFFFull));
    ctl.w32(off_hi, static_cast<uint32_t>(base >> 32));
}

uint32_t mac_lo(const r8169::controller& ctl) { return ctl.r32(R::MAC0); }
uint32_t mac_hi(const r8169::controller& ctl) { return ctl.r32(R::MAC4); }

} // namespace

namespace r8169 {

bool reset_experiment(mmu_partition& mmio_partition)
{
    init_printk("r8169: reset_experiment: begin (independent real-machine "
                "experiment: writes ring-base canaries, then ChipCmd reset)");

    init_platform host(mmio_partition);

    // 时基横幅（W-E1）：复位等待预算是"次数 × 间隔"，降级时钟下它不是时间。
    log_timebase_banner(host, "reset_experiment");

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: reset_experiment: no Realtek Ethernet "
                    "(class 02/00) on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: reset_experiment: no MMIO register window "
                    "(I/O-mapped only) — nothing to reset through");
        release_ecam(host, &d);
        return false;
    }

    window w{};
    if (!open_window(host, d, &w)) {
        release_ecam(host, &d);
        init_printk("r8169: reset_experiment: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }

    controller ctl(host, w.bar, w.bytes);
    if (!ctl.usable()) {
        init_printk("r8169: reset_experiment: window 0x%lx too small for "
                    "ChipCmd (need >= 0x100)",
                    static_cast<unsigned long>(w.bytes));
        close_window(host, d, &w);
        release_ecam(host, &d);
        init_printk("r8169: reset_experiment: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }

    init_printk("r8169: reset_experiment: window BAR%u pa=0x%lx bytes=0x%lx "
                "MSE=%s (reset budget: %u x %u us + %u us settle)",
                static_cast<unsigned>(w.bar_index),
                static_cast<unsigned long>(d.window_pa),
                static_cast<unsigned long>(w.bytes),
                w.opened_mse ? "opened-by-us" : "firmware-left-on",
                static_cast<unsigned>(controller::reset_poll_budget()),
                static_cast<unsigned>(controller::reset_poll_interval_us()),
                100u);

    // ── 1. 基线（复位前）──
    const uint8_t  cmd_before      = ctl.r8(R::ChipCmd);
    const uint16_t intr_before     = ctl.r16(R::IntrStatus);   // W1C：只读
    const uint8_t  cfg9346_before  = ctl.r8(R::Cfg9346);
    const uint64_t tx_before       = ring_base(ctl, R::TxDescStartAddrLow,
                                               R::TxDescStartAddrHigh);
    const uint64_t rx_before       = ring_base(ctl, R::RxDescAddrLow,
                                               R::RxDescAddrHigh);
    const uint32_t mar0_before     = ctl.r32(R::MAR0);
    const uint32_t mac0_before     = mac_lo(ctl);
    const uint32_t mac4_before     = mac_hi(ctl);

    init_printk("r8169: reset_experiment: baseline ChipCmd=0x%02x "
                "IntrStatus=0x%04x Cfg9346=0x%02x MAR0=0x%08x "
                "TX ring=0x%lx RX ring=0x%lx MAC=0x%08x:0x%08x",
                static_cast<unsigned>(cmd_before),
                static_cast<unsigned>(intr_before),
                static_cast<unsigned>(cfg9346_before),
                static_cast<unsigned>(mar0_before),
                static_cast<unsigned long>(tx_before),
                static_cast<unsigned long>(rx_before),
                static_cast<unsigned>(mac0_before),
                static_cast<unsigned>(mac4_before));

    // ── 2. 写哨兵环基址 + 回读（证明“寄存器写通道”真的到达硅片）──
    //      如果写不进去，那么“复位后读回 0”就不能证明是复位清掉的
    //      ——那可能只是我们从没写进去过。
    write_ring_base(ctl, R::TxDescStartAddrLow, R::TxDescStartAddrHigh,
                    kCanaryTxRingBase);
    write_ring_base(ctl, R::RxDescAddrLow, R::RxDescAddrHigh,
                    kCanaryRxRingBase);
    const uint64_t tx_canary = ring_base(ctl, R::TxDescStartAddrLow,
                                         R::TxDescStartAddrHigh);
    const uint64_t rx_canary = ring_base(ctl, R::RxDescAddrLow,
                                         R::RxDescAddrHigh);

    init_printk("r8169: reset_experiment: canary written TX=0x%lx RX=0x%lx "
                "(readback TX=0x%lx RX=0x%lx)",
                static_cast<unsigned long>(kCanaryTxRingBase),
                static_cast<unsigned long>(kCanaryRxRingBase),
                static_cast<unsigned long>(tx_canary),
                static_cast<unsigned long>(rx_canary));

    // ── 3. 复位（1100 µs 预算，超时 SRC_LOC，不重试）──
    //      轮询次数由 controller::hw_reset 自己打进日志（成功/超时都打）。
    const loc_code_t rc = ctl.hw_reset();

    // ── 4. 复位后再读一遍 ──
    const uint8_t  cmd_after     = ctl.r8(R::ChipCmd);
    const uint16_t intr_after    = ctl.r16(R::IntrStatus);
    const uint8_t  cfg9346_after = ctl.r8(R::Cfg9346);
    const uint64_t tx_after      = ring_base(ctl, R::TxDescStartAddrLow,
                                             R::TxDescStartAddrHigh);
    const uint64_t rx_after      = ring_base(ctl, R::RxDescAddrLow,
                                             R::RxDescAddrHigh);
    const uint32_t mar0_after    = ctl.r32(R::MAR0);
    const uint32_t mac0_after    = mac_lo(ctl);
    const uint32_t mac4_after    = mac_hi(ctl);

    init_printk("r8169: reset_experiment: after reset ChipCmd=0x%02x "
                "IntrStatus=0x%04x Cfg9346=0x%02x MAR0=0x%08x "
                "TX ring=0x%lx RX ring=0x%lx MAC=0x%08x:0x%08x",
                static_cast<unsigned>(cmd_after),
                static_cast<unsigned>(intr_after),
                static_cast<unsigned>(cfg9346_after),
                static_cast<unsigned>(mar0_after),
                static_cast<unsigned long>(tx_after),
                static_cast<unsigned long>(rx_after),
                static_cast<unsigned>(mac0_after),
                static_cast<unsigned>(mac4_after));

    // ── 5. 结论 ──
    uint32_t n_pass = 0, n_fail = 0, n_skip = 0;
    auto verdict = [&](const char* what, int result, const char* detail) {
        if (result > 0) {
            ++n_pass;
            init_printk("r8169: reset_experiment: check %-26s PASS  %s", what, detail);
        } else if (result == 0) {
            ++n_fail;
            init_printk("r8169: reset_experiment: check %-26s FAIL  %s", what, detail);
        } else {
            ++n_skip;
            init_printk("r8169: reset_experiment: check %-26s OBS   %s", what, detail);
        }
    };

    // 说明：格式化数字一律走 platform::log（vprintkv2），不在 verdict 里
    // 手搓十进制——判定行只放“是什么结论”，数值由紧邻的日志行承载。

    // 5.1 写通道有效：哨兵必须原样读回（否则后面所有“归零”都不可信）
    const bool canary_ok = (tx_canary == kCanaryTxRingBase) &&
                           (rx_canary == kCanaryRxRingBase);
    verdict("write path honours writes", canary_ok ? 1 : 0,
            canary_ok ? "ring-base registers accepted the canary"
                      : "canary did not read back — writes are ignored, "
                        "reset verdict cannot be trusted");

    // 5.2 复位契约：CmdReset 在预算内自清
    if (rc == 0) {
        verdict("reset self-clear (timing)", 1,
                "CmdReset cleared within budget (poll count logged above)");
    } else {
        verdict("reset self-clear (timing)", 0,
                "CmdReset did not clear within budget — see the reset: line "
                "above for the last ChipCmd value");
    }

    // 5.3 事实项：环基址是否被复位清掉（真机两种结果都是有效数据）
    if (tx_after == 0 && rx_after == 0) {
        verdict("ring base cleared by reset", -1,
                "TX=0 RX=0 after reset (canary gone → reset clears ring base)");
    } else {
        // 原值已在 “after reset” 那行里；第三跳写自己的环基址时必须知道它。
        verdict("ring base cleared by reset", -1,
                "retained after reset — see TX/RX ring values in the "
                "\"after reset\" line above");
    }

    // 5.4 事实项：MAC 是否幸存（复位若清掉 MAC，第三跳必须先重写它）
    verdict("MAC survives reset", -1,
            ((mac0_before == mac0_after) && (mac4_before == mac4_after))
                ? "MAC unchanged across reset"
                : "MAC CHANGED across reset (compare the two baseline lines)");

    // 5.4b 事实项：Cfg9346 解锁窗口与 MAR0 的残值
    verdict("Cfg9346 / MAR0 state", -1,
            ((cfg9346_after == cfg9346_before) && (mar0_after == mar0_before))
                ? "Cfg9346 and MAR0 unchanged across reset"
                : "Cfg9346 or MAR0 changed across reset (compare the two "
                  "baseline lines)");

    // 5.5 资源归零（窗口已解除映射、我们开的 MSE 已恢复）
    close_window(host, d, &w);
    release_ecam(host, &d);
    const bool clean = (host.live_mmio_mappings() == 0) &&
                       (host.live_dma_allocations() == 0);
    if (!clean) {
        host.log(log_level::error, "reset_experiment: live mmio=%lu dma=%lu",
                 static_cast<unsigned long>(host.live_mmio_mappings()),
                 static_cast<unsigned long>(host.live_dma_allocations()));
    }
    verdict("resources released", clean ? 1 : 0,
            clean ? "window unmapped, MSE restored, no DMA"
                  : "live mmio/dma counters non-zero");

    init_printk("r8169: reset_experiment: verdict %s (%u pass / %u fail / %u obs)",
                (n_fail == 0) ? "PASS" : "FAIL",
                static_cast<unsigned>(n_pass),
                static_cast<unsigned>(n_fail),
                static_cast<unsigned>(n_skip));

    return n_fail == 0;
}

} // namespace r8169
