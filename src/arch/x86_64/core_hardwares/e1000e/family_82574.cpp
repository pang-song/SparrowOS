/**
 * family_82574.cpp — 82574 / 82574LA / 82583V 家族 profile（H1）
 *
 * 这一跳只把现有 82574 行为**原样**搬进 `family_ops` 形状，用来在 TCG 上
 * 证明「抽接口没改坏行为」（计划 §3 H1 判据）。因此这里刻意不做 82574
 * 之外的任何 workaround：
 *   · 分页：`BM_PHY_PAGE_SELECT(22)` + MDIO addr 1（Linux
 *     `e1000e_read_phy_reg_bm2` / `e1000e_write_phy_reg_bm2`，phy.c:2500/2543）；
 *   · prepare：空实现（82574 没有 PCH 的 gate/ULP/SMBus/K1）；
 *   · reset：`CTRL.PHY_RST` 脉冲 + `reset_delay_us = 100`（82571.c:57）；
 *   · copper_setup：M88 家族 advertise + `BMCR.ANENABLE|ANRESTART`
 *     （Linux `e1000_phy_setup_autoneg` phy.c:958、`e1000_copper_link_autoneg`
 *     phy.c:1122）。
 *
 * 参考文献（只读）
 * ---------------
 *   Linux 7.3.5 `drivers/net/ethernet/intel/e1000e/`：
 *     phy.c / 82571.c（`e82_phy_ops_bm`）/ phy.h / defines.h。
 *
 * 执行上下文（H2b 实机“无响应”修复，2026-11-26）
 * ----------------------------------------------
 *   `probe()` / PHY 访问现在要求**线程上下文且允许睡眠**（H1.5 的 job worker）：
 *   10 ms 的 cfg_done 用 `kthread_sleep_hres`，只有 100/300 us 的复位时序忙等。
 *   **panic 路径以后必须走单独入口，不能直接复用本函数**（panic 里不能睡眠）。
 */
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // CTRL / STATUS
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // bits::ctrl
#include "arch/x86_64/core_hardwares/e1000e/phy.hpp"        // phy::addr / phy::adv / phy::id
#include "Scheduler/kthread_abi.h"                          // kthread_sleep_hres（10 ms 不忙等）
#include "ktime.h"                                          // 复位延时（100/300 us）

namespace e1000e_phy {

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace paddr = e1000e_abi::phy::addr;

// ── clause 22 寄存器号（Linux e1000e phy.h / mii.h）─────────────────
constexpr uint32_t kMiiBmcr      = 0x00;   // MII_BMCR
constexpr uint32_t kMiiAdvertise = 0x04;   // MII_ADVERTISE
constexpr uint32_t kMiiCtrl1000  = 0x09;   // MII_CTRL1000

// ── BMCR 位（Linux mii.h）──────────────────────────────────────────
constexpr uint16_t kBmcrAnEnable  = 0x1000; // BMCR_ANENABLE
constexpr uint16_t kBmcrAnRestart = 0x0200; // BMCR_ANRESTART

// ── MII_ADVERTISE 寄存器位（Linux mii.h）───────────────────────────
//
// ⚠ 与 `phy.hpp` 的 `phy::adv::ADVERTISE_10_HALF`（= 0x0001）**不是一回事**：
//   后者来自 e1000e `defines.h`，是驱动内部的「能力掩码」位，不是寄存器位。
//   Linux `e1000_phy_setup_autoneg` 写寄存器用的是 mii.h 的
//   `ADVERTISE_10HALF = 0x0020` 这一组。H1 第一版把两者混用，TCG 上
//   advertise 回读 0x0DEF（多出位 0..3）才暴露——这里按寄存器口径写死。
constexpr uint16_t kAdv10Half    = 0x0020; // ADVERTISE_10HALF
constexpr uint16_t kAdv10Full    = 0x0040; // ADVERTISE_10FULL
constexpr uint16_t kAdv100Half   = 0x0080; // ADVERTISE_100HALF
constexpr uint16_t kAdv100Full   = 0x0100; // ADVERTISE_100FULL
constexpr uint16_t kAdvPauseCap  = 0x0400; // ADVERTISE_PAUSE_CAP
constexpr uint16_t kAdvPauseAsym = 0x0800; // ADVERTISE_PAUSE_ASYM

// ── MII_CTRL1000（Linux mii.h）─────────────────────────────────────
constexpr uint16_t kAdv1000Half = 0x0100;  // ADVERTISE_1000HALF（我们不对外声明）
constexpr uint16_t kAdv1000Full = 0x0200;  // ADVERTISE_1000FULL

// ── 复位时序（Linux 82571.c:57 / phy.c:2136）───────────────────────
constexpr uint64_t kResetDelayUs    = 100;    // phy->reset_delay_us（82571）
constexpr uint64_t kResetSettleUs   = 300;    // usleep_range(150, 300) 上界
constexpr uint64_t kCfgDoneDelayUs  = 10'000; // e1000e_get_cfg_done_generic: mdelay(10)

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

// ════════════════════════════════════════════════════════════════
// 分页读写（phy.c:2500 / 2543，`e1000e_*_phy_reg_bm2`）
// ════════════════════════════════════════════════════════════════

loc_code_t bm_read_reg(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t* out)
{
    if (out == nullptr || page > 0xFFFFu)
        return SRC_LOC();

    // Linux：`offset > MAX_PHY_MULTI_PAGE_REG` 时先写页选择。这里用**页缓存**
    // 判断：缓存未知（首次）或页号变化时才写，避免同一页内反复写寄存器 22。
    // `BM_PHY_PAGE_SELECT` 的值是 `page`（PHY 内部再左移 5 位）。
    if (page != ctx.page) {
        if (mdic_write(ctx, paddr::BM_PHY_PAGE_SELECT,
                       static_cast<uint16_t>(page)) != 0)
            return SRC_LOC();
        ctx.page = page;
    }
    return mdic_read(ctx, reg & paddr::MAX_REG_ADDRESS, out);
}

loc_code_t bm_write_reg(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t value)
{
    if (page > 0xFFFFu)
        return SRC_LOC();

    if (page != ctx.page) {
        if (mdic_write(ctx, paddr::BM_PHY_PAGE_SELECT,
                       static_cast<uint16_t>(page)) != 0)
            return SRC_LOC();
        ctx.page = page;
    }
    return mdic_write(ctx, reg & paddr::MAX_REG_ADDRESS, value);
}

// ════════════════════════════════════════════════════════════════
// 生命周期
// ════════════════════════════════════════════════════════════════

/// 82574 没有 PCH 的 PHY 所有权 / 电源管理坑需要绕过（计划 §2.1 表）。
loc_code_t bm_prepare(phy_ctx& /*ctx*/)
{
    return 0;
}

/**
 * PHY 硬件复位（Linux `e1000e_phy_hw_reset_generic`，phy.c:2136）：
 *   CTRL |= PHY_RST → flush → udelay(reset_delay_us) → CTRL 恢复 →
 *   usleep_range(150,300) → get_cfg_done（82574 = generic 的 mdelay(10)）。
 * 只做「脉冲」，不把 CTRL 的其它位留着改掉。
 */
loc_code_t bm_reset(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    const uint32_t ctrl = mmio_read32(ctx.regs, regs::CTRL);
    mmio_write32(ctx.regs, regs::CTRL, ctrl | cbits::ctrl::PHY_RST);
    (void)mmio_read32(ctx.regs, regs::STATUS);          // e1e_flush

    ktime::microsecond_polling(kResetDelayUs);

    mmio_write32(ctx.regs, regs::CTRL, ctrl);
    (void)mmio_read32(ctx.regs, regs::STATUS);

    ktime::microsecond_polling(kResetSettleUs);
    kthread_sleep_hres(kCfgDoneDelayUs);          // 10 ms：睡眠，不忙等

    // 复位后 PHY 页选择回到硬件缺省；缓存必须作废，下一次访问重写页选择。
    ctx.page = page_unknown;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 铜缆物理层 + 自协商（M88 路径）
// ════════════════════════════════════════════════════════════════

/**
 * advertise + ANRESTART。逐位含义：
 *   MII_ADVERTISE: 10H/10F/100H/100F + PAUSE_CAP|PAUSE_ASYM（对称流控）
 *   MII_CTRL1000 : 1000FULL（**不**声明 1000HALF，Linux 明确拒绝）
 *   BMCR         : ANENABLE | ANRESTART，回读确认 ANENABLE 站住
 * 与 Linux `e1000_phy_setup_autoneg` + `e1000_copper_link_autoneg` 同形。
 */
loc_code_t m88_copper_setup(phy_ctx& ctx)
{
    uint16_t adv = 0;
    if (bm_read_reg(ctx, 0, kMiiAdvertise, &adv) != 0)
        return SRC_LOC();
    adv = static_cast<uint16_t>(
        adv & ~(kAdv10Half | kAdv10Full | kAdv100Half | kAdv100Full |
                kAdvPauseCap | kAdvPauseAsym));
    adv = static_cast<uint16_t>(
        adv | kAdv10Half | kAdv10Full | kAdv100Half | kAdv100Full |
        kAdvPauseCap | kAdvPauseAsym);
    if (bm_write_reg(ctx, 0, kMiiAdvertise, adv) != 0)
        return SRC_LOC();

    uint16_t ctrl1000 = 0;
    if (bm_read_reg(ctx, 0, kMiiCtrl1000, &ctrl1000) != 0)
        return SRC_LOC();
    ctrl1000 = static_cast<uint16_t>(ctrl1000 & ~(kAdv1000Half | kAdv1000Full));
    ctrl1000 = static_cast<uint16_t>(ctrl1000 | kAdv1000Full);
    if (bm_write_reg(ctx, 0, kMiiCtrl1000, ctrl1000) != 0)
        return SRC_LOC();

    uint16_t bmcr = 0;
    if (bm_read_reg(ctx, 0, kMiiBmcr, &bmcr) != 0)
        return SRC_LOC();
    if (bm_write_reg(ctx, 0, kMiiBmcr,
                     static_cast<uint16_t>(bmcr | kBmcrAnEnable | kBmcrAnRestart)) != 0)
        return SRC_LOC();

    uint16_t back = 0;
    if (bm_read_reg(ctx, 0, kMiiBmcr, &back) != 0)
        return SRC_LOC();
    if ((back & kBmcrAnEnable) == 0)
        return SRC_LOC();

    return 0;
}

// ════════════════════════════════════════════════════════════════
// TX 环建立时的 TIPG 缺省（H3）
// ════════════════════════════════════════════════════════════════

/**
 * 82574 / 82583V：没有「按链路速率维护 IPGT」的路径，整写 82543 copper
 * 缺省（IPGT=8 / IPGR1=8 / IPGR2=6）与 Linux 82574 初始化后的基线一致。
 * PCH 家族填 `nullptr`，理由见 `family_ops::tx_tipg_init` 的注释。
 */
void bm_tx_tipg_init(volatile uint8_t* regs)
{
    if (regs == nullptr)
        return;
    mmio_write32(regs, regs::TIPG,
                 cbits::tipg::IPGT_COPPER_82543_DEFAULT |
                 (cbits::tipg::IPGR1_82543_DEFAULT << cbits::tipg::IPGR1_SHIFT) |
                 (cbits::tipg::IPGR2_82543_DEFAULT << cbits::tipg::IPGR2_SHIFT));
}

// ════════════════════════════════════════════════════════════════
// profile（设备 ID / mac_type / PHY ID 表）
// ════════════════════════════════════════════════════════════════

constexpr family_ops kOpsBm = {
    bm_read_reg,
    bm_write_reg,
    bm_prepare,
    bm_reset,
    m88_copper_setup,
    nullptr,   // link_up：82574 / 82583V 没有 PCH post-link workaround
    nullptr,   // jumbo：82574 的 PHY 路径没有 PCH 那套巨帧 workaround
    bm_tx_tipg_init,  // TIPG：82574 整写 82543 缺省
    nullptr,          // nvm_read：82574 家族的 NVM 走 EERD，本轮不实现
};

/// 82574 / 82574LA：Linux `e1000_82574_info`（82571.c）→ mac=i82574、phy_ops=bm。
/// 实测/文档 PHY：BME1000_E_R2（0x01410CB1，QEMU 82574L 也是这个）。
constexpr family_profile kProfile82574 = {
    { e1000e_abi::device::id::E82574L, e1000e_abi::device::id::E82574LA, 0, 0 },
    e1000e_abi::device::mac_type::i82574,
    { e1000e_abi::phy::id::BME1000_E_R2, e1000e_abi::phy::id::BME1000_E, 0 },
    1,   // page0_addr：82574 的 IEEE 寄存器在 MDIO addr 1
    &kOpsBm,
};

/// 82583V：Linux `e1000_82583_info`（82571.c）→ mac=i82583，**同一份** phy_ops。
constexpr family_profile kProfile82583 = {
    { e1000e_abi::device::id::E82583V, 0, 0, 0 },
    e1000e_abi::device::mac_type::i82583,
    { e1000e_abi::phy::id::BME1000_E_R2, e1000e_abi::phy::id::BME1000_E, 0 },
    1,   // page0_addr：同上（82583V 复用 BM PHY 路径）
    &kOpsBm,
};

} // namespace

const family_profile* family_82574_lookup(uint16_t device_id)
{
    for (uint32_t i = 0; i < 4; ++i) {
        const uint16_t id = kProfile82574.device_ids[i];
        if (id == 0)
            break;
        if (id == device_id)
            return &kProfile82574;
    }
    for (uint32_t i = 0; i < 4; ++i) {
        const uint16_t id = kProfile82583.device_ids[i];
        if (id == 0)
            break;
        if (id == device_id)
            return &kProfile82583;
    }
    return nullptr;
}

} // namespace e1000e_phy
