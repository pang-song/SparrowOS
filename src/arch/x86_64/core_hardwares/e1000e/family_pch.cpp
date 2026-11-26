/**
 * family_pch.cpp — I219（PCH MTP）家族 profile
 *
 * H2a：HV 分页地址规则 + 只读取证（已完成）。
 * H2b：写路径 —— `prepare` / `reset` / 82577 `copper_setup`。
 *
 * 地址 / 选页规则（逐条对拍 Linux 7.3.5）
 * --------------------------------------
 *   `drivers/net/ethernet/intel/e1000e/phy.c`：
 *     `__e1000_read_phy_reg_hv`（phy.c:2796）
 *     `__e1000_write_phy_reg_hv`（phy.c:2904）
 *     `e1000_get_phy_addr_for_hv_page`（phy.c:3020）
 *     `e1000_set_page_igp`（phy.c:338）
 *   解码：`page = offset >> 5`、`reg = offset & 0x1F`（BM_PHY_REG_PAGE/NUM）。
 *
 *   ① page 0：addr 2。reg <= 15 直接访问，**不写页选择**（IEEE 寄存器
 *      不受页选择影响）；reg > 15 才先选页 0。
 *   ② page 768（HV_INTC_FC_PAGE_START）：先按 page 0 选页（值 0），
 *      最终访问 addr 1。reg <= 15 同样不选页。
 *   ③ 769 <= page <= 799：选页值 `page << 5`（IGP_PAGE_SHIFT），
 *      addr 1。reg <= 15 不选页（Linux 只在 reg > MAX_MULTI_PAGE_REG
 *      时写 IGP01E1000_PHY_PAGE_SELECT）。
 *   ④ page 800（WUC）与 1..767（debug 端口走 16/17 地址-数据口）本跳
 *      不实现：记一行日志并返回失败。
 *
 *   注意页选择寄存器（reg 31，IGP01E1000_PHY_PAGE_SELECT）本身由
 *   `e1000_set_page_igp` 固定用 **addr 1** 写；写完再按 page 规则恢复
 *   最终访问地址（Linux 注释："sets phy.addr to 1 so the caller must set
 *   it appropriately after this function returns"）。
 *
 * SWFLAG（HW 信号量，不参与 OS 锁序）
 * -----------------------------------
 *   PCH 的每次 HV 访问在 Linux 里都先 `hw->phy.ops.acquire`（=
 *   `e1000_acquire_swflag_ich8lan`，ich8lan.c:1883）再 `release`
 *   （ich8lan.c:1946）：先等 `EXTCNF_CTRL.SWFLAG` 为 0（100 × 1 ms），
 *   置 1 后等站住（1000 × 1 ms）。KMRN 读写在 Linux 里也走同一把
 *   semaphore（`e1000e_read/write_kmrn_reg` 内部 acquire）。
 *
 *   本跳引入 `_locked` 拆分（对齐 Linux 的 `*_locked` 变体）：
 *     · `pch_access_locked` 只做「选页 + MDIC」，**不 acquire**；
 *     · 公开 `pch_read_reg/write_reg` = acquire → locked → release；
 *     · `prepare` 自己 acquire 一次，内部全部走 `_locked`；
 *     · `disable_ulp` 是独立流程，自己 acquire/release，绝不在 prepare
 *       持锁期间调用（顺序：gate → disable_ulp → acquire ...）。
 *   禁止任何「acquire 里再 acquire」。
 *
 * 本文件不认设备 ID；`family_pch_lookup` 是唯一入口。
 */
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // CTRL / STATUS / EXTCNF_CTRL
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // bits::ctrl / extcnf_ctrl / fwsm
#include "arch/x86_64/core_hardwares/e1000e/phy.hpp"        // hv / igp / smb / ulp / mii
#include "ktime.h"                                          // microsecond_polling
#include "log/printk.h"                                     // klog::printk

namespace e1000e_phy {

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace paddr = e1000e_abi::phy::addr;
namespace hv    = e1000e_abi::phy::hv;
namespace igp   = e1000e_abi::phy::igp;
namespace smb   = e1000e_abi::phy::smb;
namespace ulp   = e1000e_abi::phy::ulp;
namespace kmrn  = e1000e_abi::phy::kmrn;
namespace i217  = e1000e_abi::phy::i217;
namespace i82577 = e1000e_abi::phy::i82577;
namespace mii   = e1000e_abi::phy::mii;

// ── 等待参数（驱动策略，不是硅片 ABI；出处逐条标注）────────────────
constexpr uint32_t kSwflagReleaseTimeoutMs = 100;  // PHY_CFG_TIMEOUT（defines.h:513）
constexpr uint32_t kSwflagAcquireTimeoutMs = 1000; // SW_FLAG_TIMEOUT（ich8lan.h:226）
constexpr uint64_t kSwflagPollIntervalUs   = 1'000; // Linux mdelay(1)

constexpr uint32_t kSmbusRetryMs        = 50;   // disable_ulp / accessible: msleep(50)（ich8lan.c:1406 / 398）
constexpr uint64_t kLanphypcSettleUs    = 20;   // usleep_range(10, 20)（ich8lan.c:271）
constexpr uint32_t kLanphypcLpcdPollMs  = 5;    // usleep_range(5000, 6000)（ich8lan.c:279）
constexpr uint16_t kLanphypcLpcdCount   = 20;   // do { ... } while (count--)（ich8lan.c:277）
constexpr uint32_t kLanphypcSettleMs    = 30;   // msleep(30)（ich8lan.c:281）

constexpr uint32_t kResetBlockRetry     = 30;   // i++ < 30（ich8lan.c:2189）
constexpr uint32_t kResetBlockPollMs    = 10;   // usleep_range(10000, 11000)（ich8lan.c:2190）
constexpr uint64_t kResetDelayUs        = 100;  // phy->reset_delay_us（ich8lan.c:516）
constexpr uint64_t kResetSettleUs       = 300;  // usleep_range(150, 300)（phy.c:2157）
constexpr uint64_t kCfgDoneDelayUs      = 10'000; // e1000e_get_cfg_done_generic: mdelay(10)（phy.c:2169）
constexpr uint32_t kLanInitTimeout      = 1500; // E1000_ICH8_LAN_INIT_TIMEOUT（ich8lan.h:66）
constexpr uint64_t kLanInitPollUs       = 200;  // usleep_range(100, 200)（ich8lan.c:5870）

constexpr uint64_t kK1SettleUs          = 1'100; // usleep_range(1000, 1100)（ich8lan.c:325）
constexpr uint16_t kK1ExitTimeout       = 0xF00; // 写进 I217_PHY_TIMEOUTS.K1_EXIT_TO（ich8lan.c:338）
constexpr uint64_t kKmrnSettleUs        = 2;    // udelay(2)（phy.c:__e1000_*_kmrn_reg）

// ── PCH PHY 页 / 寄存器号（Linux 原名；编码常量见 phy.hpp）──────────
constexpr uint32_t kPage0               = 0;    // IEEE 0..15（MII_BMCR/MII_ADVERTISE…）
constexpr uint32_t kPageCvSmbCtrl       = 769;  // phy.hpp smb::CV_SMB_CTRL = phy_reg(769, 23)
constexpr uint32_t kRegCvSmbCtrl        = 23;   // CV_SMB_CTRL
constexpr uint32_t kPageHvPmCtrl        = 770;  // phy.hpp hv::PM_CTRL = phy_reg(770, 17)
constexpr uint32_t kRegHvPmCtrl         = 17;   // HV_PM_CTRL
constexpr uint32_t kPageI217Timeouts    = 770;  // phy.hpp i217::PHY_TIMEOUTS_REG = phy_reg(770, 21)
constexpr uint32_t kRegI217Timeouts     = 21;   // I217_PHY_TIMEOUTS_REG
constexpr uint32_t kPageI218UlpConfig1  = 779;  // phy.hpp ulp::I218_CONFIG1 = phy_reg(779, 16)
constexpr uint32_t kRegI218UlpConfig1   = 16;   // I218_ULP_CONFIG1
constexpr uint32_t kRegI82577Cfg        = 22;   // phy.hpp hv::CFG_REG_I82577
constexpr uint32_t kRegI82577PhyCtrl2   = 18;   // phy.hpp i82577::PHY_CTRL_2
constexpr uint32_t kRegMiiPhysId1       = 2;    // MII_PHYSID1
constexpr uint32_t kRegMiiPhysId2       = 3;    // MII_PHYSID2

// ── 82577 copper：I82577_CFG_ENABLE_DOWNSHIFT 的实际值是 enable ────
constexpr uint16_t kI82577DownshiftEnable = 3u << 10; // I82577_CFG_ENABLE_DOWNSHIFT（phy.h:112）
constexpr uint16_t kKmrnInbandParamOr    = 0x3F;      // e1000_setup_copper_link_ich8lan（ich8lan.c:5214）

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

/// 有界忙等（内核侧没有 msleep；调用点都在 worker 线程，不在 ISR/panic）。
inline void wait_us(uint64_t us)
{
    ktime::microsecond_polling(us);
}

inline void wait_ms(uint32_t ms)
{
    while (ms-- > 0)
        ktime::microsecond_polling(1'000);
}

// ════════════════════════════════════════════════════════════════
// SWFLAG（ich8lan.c:1883 / 1946）
// ════════════════════════════════════════════════════════════════

/**
 * 取得 PHY/MAC 共享资源所有权：
 *   ① 有界等 SWFLAG 归零（别人没占着）；
 *   ② 置 SWFLAG=1；
 *   ③ 有界等它站住（硬件把写吸收进共享资源）。
 * 超时不假装成功；置位后等不到会清回去，避免留下半占用的信号量。
 */
loc_code_t pch_swflag_acquire(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    uint32_t extcnf_ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);

    uint32_t timeout = kSwflagReleaseTimeoutMs;
    while ((extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) != 0) {
        if (timeout == 0) {
            klog::printk(klog::level::WARNING,
                         "[e1000e] pch: swflag acquire failed (busy) EXTCNF_CTRL=0x%08x\n",
                         (unsigned)extcnf_ctrl);
            return SRC_LOC();
        }
        ktime::microsecond_polling(kSwflagPollIntervalUs);
        extcnf_ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);
        --timeout;
    }

    extcnf_ctrl |= cbits::extcnf_ctrl::SWFLAG;
    mmio_write32(ctx.regs, regs::EXTCNF_CTRL, extcnf_ctrl);

    timeout = kSwflagAcquireTimeoutMs;
    for (;;) {
        extcnf_ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);
        if ((extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) != 0)
            return 0;
        if (timeout == 0)
            break;
        ktime::microsecond_polling(kSwflagPollIntervalUs);
        --timeout;
    }

    klog::printk(klog::level::WARNING,
                 "[e1000e] pch: swflag acquire failed (no ack) EXTCNF_CTRL=0x%08x\n",
                 (unsigned)extcnf_ctrl);
    extcnf_ctrl &= ~cbits::extcnf_ctrl::SWFLAG;
    mmio_write32(ctx.regs, regs::EXTCNF_CTRL, extcnf_ctrl);
    return SRC_LOC();
}

/**
 * 释放 SWFLAG（Linux `e1000_release_swflag_ich8lan`，ich8lan.c:1946，返回 void）。
 * 若标志已被 fw/hw 清掉，Linux 只打 `e_dbg("Semaphore unexpectedly
 * released by sw/fw/hw")`：**不影响本次访问结果**。这里对应打一行 WARNING
 * （保留现场值），但不把已经成功的 PHY 读翻成失败。
 */
void pch_swflag_release(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return;

    uint32_t extcnf_ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);
    if ((extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) == 0) {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: swflag release: not owned EXTCNF_CTRL=0x%08x\n",
                     (unsigned)extcnf_ctrl);
        return;
    }

    extcnf_ctrl &= ~cbits::extcnf_ctrl::SWFLAG;
    mmio_write32(ctx.regs, regs::EXTCNF_CTRL, extcnf_ctrl);
}

// ════════════════════════════════════════════════════════════════
// HV 选页 + 读写（phy.c:2796 / 2904）
// ════════════════════════════════════════════════════════════════

/**
 * 选页（phy.c:338 `e1000_set_page_igp`）：
 *   写 reg 31（IGP01E1000_PHY_PAGE_SELECT）= 选页值，**MDIO addr 1**。
 *   page 768 按 page 0 处理（值 0）；其余用 `page << IGP_PAGE_SHIFT`。
 * 页缓存 `ctx.page` 存的是「逻辑选页号」（768 归一为 0），选页成功才写回。
 * 只在 reg > MAX_MULTI_PAGE_REG 时调用（reg 0..15 是 IEEE，页选择无效）。
 */
loc_code_t pch_select_page(phy_ctx& ctx, uint32_t page)
{
    const uint32_t logical =
        (page == paddr::HV_INTC_FC_PAGE_START) ? 0u : page;
    if (ctx.page == logical)
        return 0;

    const uint16_t select =
        static_cast<uint16_t>((logical << paddr::PAGE_SHIFT) & 0xFFFFu);

    ctx.addr = hv::MDIO_ADDR_HV;   // e1000_set_page_igp 固定 addr 1
    if (mdic_write(ctx, igp::PAGE_SELECT, select) != 0)
        return SRC_LOC();

    ctx.page = logical;
    return 0;
}

/**
 * read/write 的**不持锁**骨架：调用方必须已持有 SWFLAG。
 * 顺序严格照 Linux：
 *   选页（仅 reg > 15）→ 按 page 定最终 addr → MDIC 访问。
 */
loc_code_t pch_access_locked(phy_ctx& ctx, uint32_t page, uint32_t reg,
                             bool write, uint16_t* out, uint16_t value)
{
    if (ctx.regs == nullptr || page > 0xFFFFu)
        return SRC_LOC();

    const uint32_t reg_num = reg & paddr::MAX_REG_ADDRESS;

    // page 800（WUC）与 1..767（debug 端口）未实现。
    if (page == paddr::BM_WUC_PAGE ||
        (page > 0 && page < paddr::HV_INTC_FC_PAGE_START)) {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: hv page %u reg %u not implemented\n",
                     (unsigned)page, (unsigned)reg_num);
        return SRC_LOC();
    }

    loc_code_t rc = 0;
    if (reg_num > paddr::MAX_MULTI_PAGE_REG)
        rc = pch_select_page(ctx, page);

    if (rc == 0) {
        // 最终访问地址：page 0（<768）→ addr 2；page >=768 → addr 1。
        ctx.addr = (page >= paddr::HV_INTC_FC_PAGE_START)
                       ? hv::MDIO_ADDR_HV
                       : hv::MDIO_ADDR_PAGE0;
        rc = write ? mdic_write(ctx, reg_num, value)
                   : mdic_read(ctx, reg_num, out);
    }
    return rc;
}

loc_code_t pch_read_locked(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t* out)
{
    return pch_access_locked(ctx, page, reg, false, out, 0);
}

loc_code_t pch_write_locked(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t value)
{
    return pch_access_locked(ctx, page, reg, true, nullptr, value);
}

/// 公开入口：每次访问自己 acquire / release（H2a 行为，保持不变）。
loc_code_t pch_access(phy_ctx& ctx, uint32_t page, uint32_t reg,
                      bool write, uint16_t* out, uint16_t value)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const loc_code_t rc = pch_access_locked(ctx, page, reg, write, out, value);

    // Linux 的 release 是 void：标志已不在只记日志，不改变本次访问的成败。
    pch_swflag_release(ctx);
    return rc;
}

loc_code_t pch_read_reg(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t* out)
{
    if (out == nullptr)
        return SRC_LOC();
    return pch_access(ctx, page, reg, false, out, 0);
}

loc_code_t pch_write_reg(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t value)
{
    return pch_access(ctx, page, reg, true, nullptr, value);
}

// ════════════════════════════════════════════════════════════════
// KMRN（MAC-PHY 内部链路；Linux e1000e_read/write_kmrn_reg）
// ════════════════════════════════════════════════════════════════

/**
 * KMRN 读（phy.c 的 `__e1000_read_kmrn_reg(locked=false)`）：
 * `KMRNCTRLSTA = OFFSET(offset) | REN`；flush；udelay(2)；回读低 16 位。
 * Linux 这条路径也走 PHY acquire（PCH = SWFLAG），所以这里同样 acquire。
 */
loc_code_t pch_kmrn_read(phy_ctx& ctx, uint32_t offset, uint16_t* out)
{
    if (ctx.regs == nullptr || out == nullptr)
        return SRC_LOC();
    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const uint32_t cmd =
        ((offset & 0x1Fu) << kmrn::OFFSET_SHIFT) | kmrn::REN;
    mmio_write32(ctx.regs, regs::KMRNCTRLSTA, cmd);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush
    wait_us(kKmrnSettleUs);
    *out = static_cast<uint16_t>(mmio_read32(ctx.regs, regs::KMRNCTRLSTA));

    pch_swflag_release(ctx);
    return 0;
}

loc_code_t pch_kmrn_write(phy_ctx& ctx, uint32_t offset, uint16_t value)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();
    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const uint32_t cmd =
        ((offset & 0x1Fu) << kmrn::OFFSET_SHIFT) | value;
    mmio_write32(ctx.regs, regs::KMRNCTRLSTA, cmd);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush
    wait_us(kKmrnSettleUs);

    pch_swflag_release(ctx);
    return 0;
}

// ════════════════════════════════════════════════════════════════
// PCH 电源管理绕过原语（ich8lan.c）
// ════════════════════════════════════════════════════════════════

/**
 * `e1000_check_reset_block_ich8lan`（ich8lan.c:2182）：
 * 轮询 `FWSM.RSPCIPHY`（ME 允许 PHY 复位）最多 30 × 10 ms。
 * 返回 true = 被 ME 禁止（Linux 返回 E1000_BLK_PHY_RESET）。
 */
bool pch_check_reset_block(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return true;

    for (uint32_t i = 0; i < kResetBlockRetry; ++i) {
        if ((mmio_read32(ctx.regs, regs::FWSM) & cbits::fwsm::RSPCIPHY) != 0)
            return false;
        wait_ms(kResetBlockPollMs);
    }
    return true;
}

/**
 * `e1000_toggle_lanphypc_pch_lpt`（ich8lan.c:254）：
 * 强制 50 ms PHY 配置计数器 → LANPHYPC_OVERRIDE + 拉低 → 释放 →
 * LPT+ 轮询 `CTRL_EXT.LPCD`（20 × 5 ms）后 msleep(30)。
 * 调用方必须持有 SWFLAG（与 Linux 一致）。
 */
void pch_toggle_lanphypc(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return;

    // Set PHY Config Counter to 50 msec
    uint32_t fextnvm3 = mmio_read32(ctx.regs, regs::FEXTNVM3);
    fextnvm3 &= ~cbits::fextnvm3::PHY_CFG_COUNTER_MASK;
    fextnvm3 |= cbits::fextnvm3::PHY_CFG_COUNTER_50MSEC;
    mmio_write32(ctx.regs, regs::FEXTNVM3, fextnvm3);

    // Toggle LANPHYPC Value bit
    uint32_t ctrl = mmio_read32(ctx.regs, regs::CTRL);
    ctrl |= cbits::ctrl::LANPHYPC_OVERRIDE;
    ctrl &= ~cbits::ctrl::LANPHYPC_VALUE;
    mmio_write32(ctx.regs, regs::CTRL, ctrl);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush
    wait_us(kLanphypcSettleUs);
    ctrl &= ~cbits::ctrl::LANPHYPC_OVERRIDE;
    mmio_write32(ctx.regs, regs::CTRL, ctrl);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush

    // pch_lpt+：等 LPCD 落定
    for (uint16_t count = kLanphypcLpcdCount; count > 0; --count) {
        wait_ms(kLanphypcLpcdPollMs);
        if ((mmio_read32(ctx.regs, regs::CTRL_EXT) & cbits::ctrl_ext::LPCD) != 0)
            break;
    }
    wait_ms(kLanphypcSettleMs);
}

/**
 * `e1000_gate_hw_phy_config_ich8lan(hw, true)`（ich8lan.c:2955）：
 * 置 `EXTCNF_CTRL.GATE_PHY_CFG`，把自动 PHY 配置交给软件。
 * 已有 1 就幂等；MTP 出口不 ungate（Linux 只对 pch2lan 且非 ME 才 ungate）。
 */
loc_code_t pch_gate_hw_phy_config(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    uint32_t extcnf_ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);
    extcnf_ctrl |= cbits::extcnf_ctrl::GATE_PHY_CFG;
    mmio_write32(ctx.regs, regs::EXTCNF_CTRL, extcnf_ctrl);

    // 回读确认闸门真的站住，避免「写了但硬件没接」被当成成功。
    if ((mmio_read32(ctx.regs, regs::EXTCNF_CTRL) &
         cbits::extcnf_ctrl::GATE_PHY_CFG) == 0)
        return SRC_LOC();
    return 0;
}

/**
 * `e1000_reconfigure_k1_params`（ich8lan.c:298，MTP 分支），调用方持 SWFLAG：
 *   FEXTNVM12.PHYPD_CTRL = P1 → 等 1 ms →
 *   I217_PHY_TIMEOUTS.K1_EXIT_TO = 0xF00。
 */
loc_code_t pch_reconfigure_k1_locked(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // Change Kumeran K1 power down state from P0s to P1
    uint32_t fextnvm12 = mmio_read32(ctx.regs, regs::FEXTNVM12);
    fextnvm12 &= ~cbits::fextnvm12::PHYPD_CTRL_MASK;
    fextnvm12 |= cbits::fextnvm12::PHYPD_CTRL_P1;
    mmio_write32(ctx.regs, regs::FEXTNVM12, fextnvm12);

    // Wait for the interface to settle
    wait_us(kK1SettleUs);

    uint16_t phy_timeout = 0;
    if (pch_read_locked(ctx, kPageI217Timeouts, kRegI217Timeouts,
                        &phy_timeout) != 0)
        return SRC_LOC();

    phy_timeout &= ~i217::PHY_TIMEOUTS_K1_EXIT_TO_MASK;
    phy_timeout |= kK1ExitTimeout;

    return pch_write_locked(ctx, kPageI217Timeouts, kRegI217Timeouts,
                            phy_timeout);
}

/// 可访问性判定结果（决定日志里的 ok / forced-smbus / lanphypc）。
enum class accessible_route {
    fail,
    direct,
    forced_smbus,
    lanphypc,
};

/**
 * 读 PHYSID1/PHYSID2（page 0，addr 2）判定 PHY 可达。
 * 照 `e1000_phy_is_accessible_pchlan`（ich8lan.c:176）的最多两轮重试。
 * 调用方持 SWFLAG。
 */
bool pch_phy_id_readable_locked(phy_ctx& ctx, uint32_t* out_id)
{
    for (uint32_t retry = 0; retry < 2; ++retry) {
        uint16_t id1 = 0;
        uint16_t id2 = 0;

        if (pch_read_locked(ctx, kPage0, kRegMiiPhysId1, &id1) != 0 ||
            id1 == 0xFFFFu)
            continue;

        if (pch_read_locked(ctx, kPage0, kRegMiiPhysId2, &id2) != 0 ||
            id2 == 0xFFFFu)
            continue;

        *out_id = (static_cast<uint32_t>(id1) << 16) |
                  (static_cast<uint32_t>(id2) & paddr::REVISION_MASK);
        return true;
    }
    return false;
}

/// 清 PHY 侧 + MAC 侧 `FORCE_SMBUS`（只有 ME 未接管时才做；ich8lan.c:222）。
void pch_unforce_smbus_locked(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return;

    if ((mmio_read32(ctx.regs, regs::FWSM) & cbits::fwsm::FW_VALID) != 0)
        return;

    uint16_t smb_ctrl = 0;
    if (pch_read_locked(ctx, kPageCvSmbCtrl, kRegCvSmbCtrl, &smb_ctrl) == 0) {
        smb_ctrl &= ~smb::CV_SMB_CTRL_FORCE_SMBUS;
        (void)pch_write_locked(ctx, kPageCvSmbCtrl, kRegCvSmbCtrl, smb_ctrl);
    }

    uint32_t mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
    mac_reg &= ~cbits::ctrl_ext::FORCE_SMBUS;
    mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);
}

/**
 * `e1000_phy_is_accessible_pchlan`（ich8lan.c:176）+ workarounds 里的
 * 「先判 → 强制 SMBus 50 ms 再判 → toggle LANPHYPC 再判」流程。
 * 调用方持 SWFLAG；返回具体成功路径用于日志。
 */
accessible_route pch_phy_is_accessible_locked(phy_ctx& ctx)
{
    uint32_t phy_id = 0;

    // ① 直接可达
    if (pch_phy_id_readable_locked(ctx, &phy_id)) {
        pch_unforce_smbus_locked(ctx);
        return accessible_route::direct;
    }

    // ② 强制 MAC 进 SMBus 模式，等 50 ms 让之前的重试跑完，再判
    uint32_t mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
    mac_reg |= cbits::ctrl_ext::FORCE_SMBUS;
    mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);
    wait_ms(kSmbusRetryMs);

    if (pch_phy_id_readable_locked(ctx, &phy_id)) {
        pch_unforce_smbus_locked(ctx);
        return accessible_route::forced_smbus;
    }

    // ③ 被 ME 禁止复位就停（Linux：Required LANPHYPC toggle blocked by ME）
    if (pch_check_reset_block(ctx))
        return accessible_route::fail;

    // ④ toggle LANPHYPC → 再判 → 清 MAC 侧 FORCE_SMBUS → 再判
    pch_toggle_lanphypc(ctx);
    if (pch_phy_id_readable_locked(ctx, &phy_id)) {
        mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
        mac_reg &= ~cbits::ctrl_ext::FORCE_SMBUS;
        mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);
        return accessible_route::lanphypc;
    }

    mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
    mac_reg &= ~cbits::ctrl_ext::FORCE_SMBUS;
    mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);

    if (pch_phy_id_readable_locked(ctx, &phy_id))
        return accessible_route::lanphypc;

    return accessible_route::fail;
}

/**
 * `e1000_disable_ulp_lpt_lp(force=true)`（ich8lan.c:1364）的**非 ME 路径**：
 *   toggle LANPHYPC → 解 PHY 侧 FORCE_SMBUS（失败就临时强制 MAC 侧 +
 *   50 ms 重试）→ 解 MAC 侧 FORCE_SMBUS → HV_PM_CTRL.K1_ENABLE=1 →
 *   清 I218_ULP_CONFIG1 有效位再置 START → 清 FEXTNVM7.DISABLE_SMB_PERST。
 * `force` 末尾的 `e1000_phy_hw_reset + msleep(50)` **不在本函数做**：
 * 显式 PHY 复位归 `pch_reset`（H2b 拆分约定），避免 prepare 里复位两次。
 *
 * 本函数自己 acquire/release SWFLAG，调用者（prepare）此刻**未持锁**。
 */
loc_code_t pch_disable_ulp(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    const uint32_t fwsm = mmio_read32(ctx.regs, regs::FWSM);
    if ((fwsm & cbits::fwsm::FW_VALID) != 0) {
        // ME 接管时 Linux 走 H2ME 邮箱；本跳不实现。记一行并跳过，
        // 避免在 ME 场景下用非 ME 流程硬改 PHY。
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: ulp: FW_VALID=1 (ME active), skip non-ME flow "
                     "FWSM=0x%08x\n",
                     (unsigned)fwsm);
        return 0;
    }

    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    // force=true → toggle LANPHYPC Value bit
    pch_toggle_lanphypc(ctx);

    // Unforce SMBus mode in PHY（失败时临时强制 MAC 侧 50 ms 再试）
    uint16_t smb_ctrl = 0;
    loc_code_t rc = pch_read_locked(ctx, kPageCvSmbCtrl, kRegCvSmbCtrl, &smb_ctrl);
    if (rc != 0) {
        uint32_t mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
        mac_reg |= cbits::ctrl_ext::FORCE_SMBUS;
        mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);
        wait_ms(kSmbusRetryMs);
        rc = pch_read_locked(ctx, kPageCvSmbCtrl, kRegCvSmbCtrl, &smb_ctrl);
    }

    if (rc == 0) {
        smb_ctrl &= ~smb::CV_SMB_CTRL_FORCE_SMBUS;
        (void)pch_write_locked(ctx, kPageCvSmbCtrl, kRegCvSmbCtrl, smb_ctrl);

        // Unforce SMBus mode in MAC
        uint32_t mac_reg = mmio_read32(ctx.regs, regs::CTRL_EXT);
        mac_reg &= ~cbits::ctrl_ext::FORCE_SMBUS;
        mmio_write32(ctx.regs, regs::CTRL_EXT, mac_reg);

        // K1 被 ULP 硬件关掉；退出 ULP 时重新打开
        uint16_t pm_ctrl = 0;
        rc = pch_read_locked(ctx, kPageHvPmCtrl, kRegHvPmCtrl, &pm_ctrl);
        if (rc == 0) {
            pm_ctrl |= hv::PM_CTRL_K1_ENABLE;
            rc = pch_write_locked(ctx, kPageHvPmCtrl, kRegHvPmCtrl, pm_ctrl);
        }

        // Clear ULP enabled configuration，然后置 START 提交
        uint16_t ulp_cfg = 0;
        if (rc == 0)
            rc = pch_read_locked(ctx, kPageI218UlpConfig1,
                                 kRegI218UlpConfig1, &ulp_cfg);
        if (rc == 0) {
            ulp_cfg &= static_cast<uint16_t>(
                ~(ulp::CONFIG1_IND | ulp::CONFIG1_STICKY_ULP |
                  ulp::CONFIG1_RESET_TO_SMBUS | ulp::CONFIG1_WOL_HOST |
                  ulp::CONFIG1_INBAND_EXIT | ulp::CONFIG1_EN_ULP_LANPHYPC |
                  ulp::CONFIG1_DIS_CLR_STICKY_ON_PERST |
                  ulp::CONFIG1_DISABLE_SMB_PERST));
            rc = pch_write_locked(ctx, kPageI218UlpConfig1,
                                  kRegI218UlpConfig1, ulp_cfg);
        }
        if (rc == 0) {
            ulp_cfg |= ulp::CONFIG1_START;
            rc = pch_write_locked(ctx, kPageI218UlpConfig1,
                                  kRegI218UlpConfig1, ulp_cfg);
        }

        // Clear Disable SMBus Release on PERST# in MAC
        if (rc == 0) {
            uint32_t fextnvm7 = mmio_read32(ctx.regs, regs::FEXTNVM7);
            fextnvm7 &= ~cbits::fextnvm7::DISABLE_SMB_PERST;
            mmio_write32(ctx.regs, regs::FEXTNVM7, fextnvm7);
        }
    }

    pch_swflag_release(ctx);
    return rc;
}

// ════════════════════════════════════════════════════════════════
// 生命周期：prepare（workarounds 前半）
// ════════════════════════════════════════════════════════════════

/**
 * `e1000_init_phy_workarounds_pchlan`（ich8lan.c:341）前半：
 *   ① gate → ② disable_ulp → ③ acquire SWFLAG → ④ K1 →
 *   ⑤ accessibility（SMBus / LANPHYPC）→ ⑥ release。
 * 显式 PHY reset 留给 `pch_reset`（调用顺序 prepare → reset）。
 */
loc_code_t pch_prepare(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ① Gate automatic PHY configuration by hardware
    if (pch_gate_hw_phy_config(ctx) != 0) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: gate failed EXTCNF_CTRL=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::EXTCNF_CTRL));
        return SRC_LOC();
    }
    klog::printk(klog::level::INFO, "[e1000e] pch: gate ok\n");

    // ② Forcibly disable ULP（非致命：Linux 同样只 e_warn 后继续）
    const loc_code_t ulp_rc = pch_disable_ulp(ctx);
    if (ulp_rc == 0)
        klog::printk(klog::level::INFO, "[e1000e] pch: ulp ok\n");
    else
        klog::printk(klog::level::WARNING, "[e1000e] pch: ulp warn\n");

    // ③ 从这里开始持 SWFLAG，内部一律走 *_locked
    if (pch_swflag_acquire(ctx) != 0) {
        klog::printk(klog::level::ERROR, "[e1000e] pch: swflag failed\n");
        return SRC_LOC();
    }

    // ④ MTP：reconfigure K1（非致命，Linux 只 e_dbg）
    if (pch_reconfigure_k1_locked(ctx) == 0)
        klog::printk(klog::level::INFO, "[e1000e] pch: k1 ok\n");
    else
        klog::printk(klog::level::WARNING, "[e1000e] pch: k1 warn\n");

    // ⑤ PHY 可达性（SMBus 解绑 / 必要时 toggle LANPHYPC）
    const accessible_route route = pch_phy_is_accessible_locked(ctx);
    if (route == accessible_route::fail) {
        pch_swflag_release(ctx);
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: accessible failed FWSM=0x%08x "
                     "CTRL_EXT=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::FWSM),
                     (unsigned)mmio_read32(ctx.regs, regs::CTRL_EXT));
        return SRC_LOC();
    }

    // ⑥ Release SWFLAG
    pch_swflag_release(ctx);

    switch (route) {
    case accessible_route::direct:
        klog::printk(klog::level::INFO, "[e1000e] pch: accessible ok\n");
        break;
    case accessible_route::forced_smbus:
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: accessible forced-smbus\n");
        break;
    case accessible_route::lanphypc:
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: accessible lanphypc\n");
        break;
    default:
        break;
    }
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 生命周期：reset（workarounds 后半 + phy_hw_reset_ich8lan）
// ════════════════════════════════════════════════════════════════

/**
 * 照 `init_phy_workarounds_pchlan` 后半 + `e1000e_phy_hw_reset_generic`
 * + `e1000_get_cfg_done_ich8lan`：
 *   ① check_reset_block（30 × 10 ms，被 ME 禁则失败）
 *   ② CTRL.PHY_RST 脉冲（SWFLAG 包住，100 us）→ settle 300 us
 *   ③ get_cfg_done：mdelay(10) → 等 LAN_INIT_DONE（有界）→ 清 PHYRA
 *   ④ 再 check_reset_block（ME 复位后又锁就停）
 *   ⑤ MTP：acquire → reconfigure_k1 → release
 *   ⑥ 页缓存失效（复位后 PHY 页选择回到缺省）
 */
loc_code_t pch_reset(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ① Reset blocked by ME?
    if (pch_check_reset_block(ctx)) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: reset blocked by ME FWSM=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::FWSM));
        return SRC_LOC();
    }

    // ② PHY reset pulse（Linux generic 在 acquire 内写 CTRL）
    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const uint32_t ctrl = mmio_read32(ctx.regs, regs::CTRL);
    mmio_write32(ctx.regs, regs::CTRL, ctrl | cbits::ctrl::PHY_RST);
    (void)mmio_read32(ctx.regs, regs::STATUS);          // e1e_flush
    wait_us(kResetDelayUs);
    mmio_write32(ctx.regs, regs::CTRL, ctrl);
    (void)mmio_read32(ctx.regs, regs::STATUS);          // e1e_flush

    pch_swflag_release(ctx);
    wait_us(kResetSettleUs);

    // ③ get_cfg_done：generic mdelay(10) + LAN_INIT_DONE + 清 PHYRA
    wait_us(kCfgDoneDelayUs);

    bool lan_init_done = false;
    uint32_t status = 0;
    for (uint32_t i = 0; i < kLanInitTimeout; ++i) {
        status = mmio_read32(ctx.regs, regs::STATUS);
        if ((status & cbits::status::LAN_INIT_DONE) != 0) {
            lan_init_done = true;
            break;
        }
        wait_us(kLanInitPollUs);
    }

    // Clear the Init Done bit for the next init event
    status = mmio_read32(ctx.regs, regs::STATUS);
    if ((status & cbits::status::LAN_INIT_DONE) != 0)
        mmio_write32(ctx.regs, regs::STATUS,
                     status & ~cbits::status::LAN_INIT_DONE);

    if (!lan_init_done) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: LAN_INIT_DONE timeout STATUS=0x%08x\n",
                     (unsigned)status);
        return SRC_LOC();
    }

    // Clear PHY Reset Asserted bit
    status = mmio_read32(ctx.regs, regs::STATUS);
    if ((status & cbits::status::PHYRA) != 0)
        mmio_write32(ctx.regs, regs::STATUS,
                     status & ~cbits::status::PHYRA);

    // ④ ME blocked access after reset?
    if (pch_check_reset_block(ctx)) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: reset blocked by ME after reset "
                     "FWSM=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::FWSM));
        return SRC_LOC();
    }

    // ⑤ MTP：reconfigure K1（拿不到锁就停，K1 失败只告警）
    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();
    const loc_code_t k1_rc = pch_reconfigure_k1_locked(ctx);
    pch_swflag_release(ctx);
    if (k1_rc != 0)
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: k1 after reset warn\n");

    // ⑥ 复位后页缓存失效
    ctx.page = page_unknown;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 生命周期：82577 copper setup + autoneg
// ════════════════════════════════════════════════════════════════

/**
 * 照 `e1000_setup_copper_link_pch_lpt`（ich8lan.c:5283）+
 * `e1000_copper_link_setup_82577`（phy.c:665）+
 * `e1000_phy_setup_autoneg` / `e1000_copper_link_autoneg`（phy.c:958/1117）：
 *   CTRL.SLU=1、清 FRCSPD/FRCDPX
 *   → I82577_CFG |= ASSERT_CRS_ON_TX | ENABLE_DOWNSHIFT
 *   → I82577_PHY_CTRL_2 MDIX = auto
 *   → KMRN TIMEOUTS=0xFFFF、INBAND_PARAM |= 0x3F
 *   → advertise(MII_ADVERTISE / MII_CTRL1000) + BMCR ANENABLE|ANRESTART
 * 全部经公开 `pch_read_reg/write_reg`（各自 acquire），不在持锁时调。
 */
loc_code_t pch_copper_setup(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ── MAC 侧：Slave/Master 用自动，清强制速率/双工 ─────────────
    uint32_t ctrl = mmio_read32(ctx.regs, regs::CTRL);
    ctrl |= cbits::ctrl::SLU;
    ctrl &= ~(cbits::ctrl::FRCSPD | cbits::ctrl::FRCDPX);
    mmio_write32(ctx.regs, regs::CTRL, ctrl);

    // ── 82577：CRS on Tx + downshift（Linux 是 ENABLE_DOWNSHIFT）──
    uint16_t cfg = 0;
    if (pch_read_reg(ctx, kPage0, kRegI82577Cfg, &cfg) != 0)
        return SRC_LOC();
    cfg |= (hv::CFG_ASSERT_CRS_ON_TX_I82577 | kI82577DownshiftEnable);
    if (pch_write_reg(ctx, kPage0, kRegI82577Cfg, cfg) != 0)
        return SRC_LOC();

    // ── 82577：MDI/MDIX = Auto（mdix=0 的默认分支）───────────────
    uint16_t ctrl2 = 0;
    if (pch_read_reg(ctx, kPage0, kRegI82577PhyCtrl2, &ctrl2) != 0)
        return SRC_LOC();
    ctrl2 &= ~i82577::CTRL2_MDIX_CFG_MASK;
    ctrl2 |= i82577::CTRL2_AUTO_MDI_MDIX;
    if (pch_write_reg(ctx, kPage0, kRegI82577PhyCtrl2, ctrl2) != 0)
        return SRC_LOC();

    // ── KMRN：拉长轮询超时 + in-band 参数 ───────────────────────
    // 计划 §3 H2 明确要求；注意 Linux pch_lpt+ 的
    // `e1000_setup_copper_link_pch_lpt` 并不写 KMRN（只有更老的
    // `e1000_setup_copper_link_ich8lan` 才写），本驱动按计划保留，
    // 作为对 10 Mbps 下 PHY 轮询超时的加固。
    if (pch_kmrn_write(ctx, kmrn::TIMEOUTS, 0xFFFFu) != 0)
        return SRC_LOC();
    uint16_t inband = 0;
    if (pch_kmrn_read(ctx, kmrn::INBAND_PARAM, &inband) != 0)
        return SRC_LOC();
    inband |= kKmrnInbandParamOr;
    if (pch_kmrn_write(ctx, kmrn::INBAND_PARAM, inband) != 0)
        return SRC_LOC();

    // ── advertise 10/100 全半双工 + PAUSE（保留其它位）──────────
    uint16_t adv = 0;
    if (pch_read_reg(ctx, kPage0, mii::ADVERTISE, &adv) != 0)
        return SRC_LOC();
    adv &= static_cast<uint16_t>(
        ~(mii::ADVERTISE_10HALF | mii::ADVERTISE_10FULL |
          mii::ADVERTISE_100HALF | mii::ADVERTISE_100FULL |
          mii::ADVERTISE_PAUSE_CAP | mii::ADVERTISE_PAUSE_ASYM));
    adv |= static_cast<uint16_t>(
        mii::ADVERTISE_10HALF | mii::ADVERTISE_10FULL |
        mii::ADVERTISE_100HALF | mii::ADVERTISE_100FULL |
        mii::ADVERTISE_PAUSE_CAP | mii::ADVERTISE_PAUSE_ASYM);
    if (pch_write_reg(ctx, kPage0, mii::ADVERTISE, adv) != 0)
        return SRC_LOC();

    // ── 1000Base-T：只声明 full（Linux 明确拒绝 1000HALF）───────
    uint16_t ctrl1000 = 0;
    if (pch_read_reg(ctx, kPage0, mii::CTRL1000, &ctrl1000) != 0)
        return SRC_LOC();
    ctrl1000 &= static_cast<uint16_t>(
        ~(mii::ADVERTISE_1000HALF | mii::ADVERTISE_1000FULL));
    ctrl1000 |= mii::ADVERTISE_1000FULL;
    if (pch_write_reg(ctx, kPage0, mii::CTRL1000, ctrl1000) != 0)
        return SRC_LOC();

    // ── 启动自协商并回读 ANENABLE ───────────────────────────────
    uint16_t bmcr = 0;
    if (pch_read_reg(ctx, kPage0, mii::BMCR, &bmcr) != 0)
        return SRC_LOC();
    if (pch_write_reg(ctx, kPage0, mii::BMCR,
                      static_cast<uint16_t>(
                          bmcr | mii::BMCR_ANENABLE | mii::BMCR_ANRESTART)) != 0)
        return SRC_LOC();

    uint16_t back = 0;
    if (pch_read_reg(ctx, kPage0, mii::BMCR, &back) != 0)
        return SRC_LOC();
    if ((back & mii::BMCR_ANENABLE) == 0)
        return SRC_LOC();

    return 0;
}

// ════════════════════════════════════════════════════════════════
// profile（设备 ID / mac_type / PHY ID 表）
// ════════════════════════════════════════════════════════════════

constexpr family_ops kOpsPch = {
    pch_read_reg,
    pch_write_reg,
    pch_prepare,
    pch_reset,
    pch_copper_setup,
};

/// I219 MTP（PSLaptop 目标硅片）：Linux `e1000_pch_mtp_info`（ich8lan.c）
/// → mac=pch_mtp、phy_ops=hv。I217 PHY ID 0x015400A0。
constexpr family_profile kProfilePch = {
    { e1000e_abi::device::id::PCH_MTP_I219_LM18,
      e1000e_abi::device::id::PCH_MTP_I219_V18, 0, 0 },
    e1000e_abi::device::mac_type::pch_mtp,
    { e1000e_abi::phy::id::I217_E, 0, 0 },
    hv::MDIO_ADDR_PAGE0,   // page 0 / IEEE 寄存器在 MDIO addr 2
    &kOpsPch,
};

} // namespace

const family_profile* family_pch_lookup(uint16_t device_id)
{
    for (uint32_t i = 0; i < 4; ++i) {
        const uint16_t id = kProfilePch.device_ids[i];
        if (id == 0)
            break;
        if (id == device_id)
            return &kProfilePch;
    }
    return nullptr;
}

} // namespace e1000e_phy
