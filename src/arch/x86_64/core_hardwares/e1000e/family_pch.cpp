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
 *   置 1 后等站住（1000 × 1 ms）。（KMRN 读写在 Linux 里也走同一把
 *   semaphore，但 MTP 的 `setup_copper_link_pch_lpt` 不写 KMRN，本文件
 *   不再实现该路径。）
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
 *
 * 执行上下文（H2b 实机“无响应”修复，2026-11-26）
 * ----------------------------------------------
 *   `probe()` / PHY 访问现在要求**线程上下文且允许睡眠**（H1.5 的 job worker）：
 *   ≥ 1 ms 的硬件等待一律 `kthread_sleep_hres(us)`，只有 100/300 us、MDIC 50 us
 *   这类短等待才忙等。原因：PCH 的 ULP/reset/LANPHYPC/LAN_INIT 累计可达
 *   数百 ms，忙等会饿死同 CPU 的 shell / i8042 LED worker。
 *   **panic 路径以后必须走单独入口，不能直接复用本函数**（panic 里不能睡眠）。
 */
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // CTRL / STATUS / EXTCNF_CTRL
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // bits::ctrl / extcnf_ctrl / fwsm
#include "arch/x86_64/core_hardwares/e1000e/nvm.hpp"        // nvm::eeprom::SUM（校验和自证）
#include "arch/x86_64/core_hardwares/e1000e/phy.hpp"        // hv / igp / smb / ulp / mii
#include "Scheduler/kthread_abi.h"                           // kthread_sleep_hres（≥1 ms 不忙等）
#include "ktime.h"                                          // microsecond_polling（短延时）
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
namespace i217  = e1000e_abi::phy::i217;
namespace emi   = e1000e_abi::phy::emi;
namespace i82577 = e1000e_abi::phy::i82577;
namespace mii   = e1000e_abi::phy::mii;
namespace bm_wuc = e1000e_abi::phy::bm_wuc;
namespace kmrn  = e1000e_abi::phy::kmrn;
namespace jumbo = e1000e_abi::phy::jumbo;

// ── 等待参数（驱动策略，不是硅片 ABI；出处逐条标注）────────────────
constexpr uint32_t kSwflagReleaseTimeoutMs = 100;  // PHY_CFG_TIMEOUT（defines.h:513）
constexpr uint32_t kSwflagAcquireTimeoutMs = 1000; // SW_FLAG_TIMEOUT（ich8lan.h:226）
constexpr uint64_t kSwflagPollIntervalUs   = 1'000; // Linux mdelay(1) → 睡眠 1 ms

constexpr uint32_t kSmbusRetryMs        = 50;   // disable_ulp / accessible: msleep(50)（ich8lan.c:1406 / 398）
constexpr uint64_t kLanphypcSettleUs    = 20;   // usleep_range(10, 20)（ich8lan.c:271）
constexpr uint32_t kLanphypcLpcdPollMs  = 5;    // usleep_range(5000, 6000)（ich8lan.c:279）
constexpr uint16_t kLanphypcLpcdCount   = 20;   // do { ... } while (count--)（ich8lan.c:277）
constexpr uint32_t kLanphypcSettleMs    = 30;   // msleep(30)（ich8lan.c:281）

constexpr uint32_t kResetBlockRetry     = 30;   // i++ < 30（ich8lan.c:2189）
constexpr uint32_t kResetBlockPollMs    = 10;   // usleep_range(10000, 11000)（ich8lan.c:2190）
// 全芯片复位（`e1000_reset_hw_ich8lan`，ich8lan.c:4834）：
//   · 关 PCIe master 后等它在 STATUS 里消失（Linux MASTER_DISABLE_TIMEOUT=800
//     次 × 100~200 us；这里给 200 次 × 100 us = 20 ms，硬件正常在微秒级完成）；
//   · RCTL=0 / TCTL=PSP 之后 usleep_range(10000,11000)；
//   · CTRL = PHY_RST|RST 之后 msleep(20)。
constexpr uint32_t kMasterDisablePoll    = 200;
constexpr uint64_t kMasterDisablePollUs  = 100;
constexpr uint32_t kChipResetSettleMs    = 10;
// ⚠ 单位是**毫秒**，必须经 `wait_ms()` 喂给 `kthread_sleep_hres`（后者吃微秒）。
// 2026-11-29 的实机死锁就是这里把 20 直接传给了 `kthread_sleep_hres`（= 20 µs）。
constexpr uint32_t kChipResetDelayMs     = 20;
constexpr uint32_t kCfgDoneDelayMs      = 10;   // e1000e_get_cfg_done_generic: mdelay(10)（phy.c:2169）
constexpr uint32_t kLanInitTimeout      = 300;  // E1000_ICH8_LAN_INIT_TIMEOUT = 1500 × 200 us
                                                // → 等总量不变，改成 300 × 1 ms 的睡眠
constexpr uint64_t kLanInitPollUs       = 1'000; // 1 ms（原 usleep_range(100, 200)，见上）

constexpr uint64_t kK1SettleUs          = 1'100; // usleep_range(1000, 1100)（ich8lan.c:325）
constexpr uint16_t kK1ExitTimeout       = 0xF00; // 写进 I217_PHY_TIMEOUTS.K1_EXIT_TO（ich8lan.c:338）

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
constexpr uint32_t kPagePtrGap          = 776;  // PHY_REG(776, 20)：SPT+ 的 K1/PTR 间隔
constexpr uint32_t kRegPtrGap           = 20;   // PHY_REG(776, 20)
constexpr uint32_t kPagePllClockGate    = 772;  // phy.hpp i217::PLL_CLOCK_GATE_REG
constexpr uint32_t kRegPllClockGate     = 28;   // I217_PLL_CLOCK_GATE_REG
constexpr uint32_t kRegI82577Cfg        = 22;   // phy.hpp hv::CFG_REG_I82577
constexpr uint32_t kRegI82577PhyCtrl2   = 18;   // phy.hpp i82577::PHY_CTRL_2
constexpr uint32_t kRegMiiPhysId1       = 2;    // MII_PHYSID1
constexpr uint32_t kRegMiiPhysId2       = 3;    // MII_PHYSID2
// H2e：post-PHY-reset 的两个 HV 寄存器（ich8lan.c:3038 / phy.c:2497）
constexpr uint32_t kPageBmPortGenCfg    = 769;  // BM_PORT_CTRL_PAGE（phy_reg(769,17)）
constexpr uint32_t kRegBmPortGenCfg     = 17;   // BM_PORT_GEN_CFG
constexpr uint32_t kPageHvOemBits       = 768;  // phy_reg(768,25)
constexpr uint32_t kRegHvOemBits        = 25;   // HV_OEM_BITS

// ── H2c post-link workaround 取值（ich8lan.c:1521 起 pch2lan+ 段落）──
constexpr uint32_t kTipgIpgt10Half      = 0xFF;   // 10M half：IPGT=0xFF
constexpr uint32_t kTipgIpgtSptFdNonGig = 0x0C;   // pch_spt+ full 且非 1000
constexpr uint32_t kTipgIpgtDefault     = 0x08;   // 其它：回默认
constexpr uint16_t kPllGate100Or10      = 0x3E8;  // speed 100/10
constexpr uint16_t kPllGate1000Mtp      = 0x1D5;  // 1000M 且 MTP/PTP
constexpr uint16_t kPllGateDefault      = 0xFA;   // 其它
constexpr uint16_t kPtrGapMin           = 0x18;    // (data >> 2) & 0x3FF 下限
constexpr uint16_t kPtrGapNonGig        = 0xC023;  // 非 1000M 直接写回的值

/// 本 profile 只服务 I219 MTP；Linux 的 `hw->mac.type` 分支按此常量折叠。
constexpr e1000e_abi::device::mac_type kMacType =
    e1000e_abi::device::mac_type::pch_mtp;
static_assert(kMacType >= e1000e_abi::device::mac_type::pch_spt,
              "pch_link_up 的 SPT+ 分支依赖 pch_mtp >= pch_spt 的枚举顺序");

// ── 82577 copper：I82577_CFG_ENABLE_DOWNSHIFT 的实际值是 enable ────
constexpr uint16_t kI82577DownshiftEnable = 3u << 10; // I82577_CFG_ENABLE_DOWNSHIFT（phy.h:112）

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

/// 短延时忙等：只给 100/300 us 这类 ≤ 1 ms 的硬件时序（调用点都在 worker 线程）。
inline void wait_us(uint64_t us)
{
    ktime::microsecond_polling(us);
}

/// ≥ 1 ms 的等待一律睡眠，把 CPU 让给 shell / 其它 worker（H2b 实机修复）。
inline void wait_ms(uint32_t ms)
{
    if (ms != 0)
        kthread_sleep_hres(static_cast<miusecond_time_stamp_t>(ms) * 1'000u);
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
        kthread_sleep_hres(kSwflagPollIntervalUs);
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
        kthread_sleep_hres(kSwflagPollIntervalUs);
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

// ── KMRN 间接访问（phy.c:491 `__e1000_read_kmrn_reg` / phy.c:545 写）──
//
// KMRNCTRLSTA(0x34) 是一个「命令+数据」共用的寄存器：
//   写 = (offset << 16) | data        （不置 REN）
//   读 = (offset << 16) | REN，再回读低 16 位 data
// Linux 每次访问前 acquire SWFLAG；下面两个 `_locked` 版本与 PHY 的
// `pch_read_locked/write_locked` 同层，供调用方在一次 acquire 内连续使用。
constexpr uint64_t kKmrnSettleUs = 2;   // udelay(2)（phy.c:511 / 566）

loc_code_t pch_kmrn_read_locked(phy_ctx& ctx, uint32_t offset, uint16_t* out)
{
    if (ctx.regs == nullptr || out == nullptr)
        return SRC_LOC();

    const uint32_t cmd =
        ((offset & 0x1Fu) << kmrn::OFFSET_SHIFT) | kmrn::REN;
    mmio_write32(ctx.regs, regs::KMRNCTRLSTA, cmd);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush
    wait_us(kKmrnSettleUs);
    *out = static_cast<uint16_t>(mmio_read32(ctx.regs, regs::KMRNCTRLSTA));
    return 0;
}

loc_code_t pch_kmrn_write_locked(phy_ctx& ctx, uint32_t offset, uint16_t value)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    const uint32_t cmd =
        ((offset & 0x1Fu) << kmrn::OFFSET_SHIFT) | value;
    mmio_write32(ctx.regs, regs::KMRNCTRLSTA, cmd);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // e1e_flush
    wait_us(kKmrnSettleUs);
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

    // Wait for the interface to settle（1.1 ms：走睡眠，不忙等）
    kthread_sleep_hres(kK1SettleUs);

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
    klog::printk(klog::level::INFO, "[e1000e] pch: enter gate\n");
    if (pch_gate_hw_phy_config(ctx) != 0) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: gate failed EXTCNF_CTRL=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::EXTCNF_CTRL));
        return SRC_LOC();
    }
    klog::printk(klog::level::INFO, "[e1000e] pch: gate ok\n");

    // ② Forcibly disable ULP（非致命：Linux 同样只 e_warn 后继续）
    klog::printk(klog::level::INFO, "[e1000e] pch: enter ulp\n");
    const loc_code_t ulp_rc = pch_disable_ulp(ctx);
    if (ulp_rc == 0)
        klog::printk(klog::level::INFO, "[e1000e] pch: ulp ok\n");
    else
        klog::printk(klog::level::WARNING, "[e1000e] pch: ulp warn\n");

    // ③ 从这里开始持 SWFLAG，内部一律走 *_locked
    klog::printk(klog::level::INFO, "[e1000e] pch: enter swflag\n");
    if (pch_swflag_acquire(ctx) != 0) {
        klog::printk(klog::level::ERROR, "[e1000e] pch: swflag failed\n");
        return SRC_LOC();
    }

    // ④ MTP：reconfigure K1（非致命，Linux 只 e_dbg）
    klog::printk(klog::level::INFO, "[e1000e] pch: enter k1\n");
    if (pch_reconfigure_k1_locked(ctx) == 0)
        klog::printk(klog::level::INFO, "[e1000e] pch: k1 ok\n");
    else
        klog::printk(klog::level::WARNING, "[e1000e] pch: k1 warn\n");

    // ⑤ PHY 可达性（SMBus 解绑 / 必要时 toggle LANPHYPC）
    klog::printk(klog::level::INFO, "[e1000e] pch: enter accessible\n");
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
// 生命周期：post-PHY-reset（H2e）
// ════════════════════════════════════════════════════════════════

/**
 * `e1000_oem_bits_config_ich8lan(hw, d0_state=true)`（ich8lan.c:2497）：
 * 用 MAC `PHY_CTRL` 重写 PHY 的 `HV_OEM_BITS`（768.25）：
 *   清 `GBE_DIS | LPLU` → 按 PHY_CTRL 的 `GBE_DISABLE` / `D0A_LPLU` 重填
 *   → 未复位被禁时置 `RESTART_AN` 提交。
 *
 * 为什么 H2e 必须补：I219 datasheet §9.5.8.2 写明 `a1000_dis`（bit6）
 * 复位后默认为 1（1000 Mb/s 禁用），而 `rev_aneg`（bit2）= 1 会让自协商
 * 走「最低速优先」。实测 PHY 复位后 `HV_OEM_BITS` 同时带这两位时，
 * 对端 base page 只出现 10/100、`MII_STAT1000=0`，链路钉在 10M。
 * Linux 每次 PHY 复位后都会按 PHY_CTRL 覆盖这两位，所以 Linux 是 1G。
 *
 * `FEXTNVM.SW_CONFIG_ICH8M=0` 时硬件自己配置 OEM 位，本函数返回 0。
 * 全部在**一次** SWFLAG acquire 内完成（对齐 Linux 的 acquire→locked→release）。
 */
loc_code_t pch_oem_bits_config(phy_ctx& ctx, bool d0_state)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // Linux `hw->mac.type < e1000_pchlan` 才早退；本 profile 是 pch_mtp。
    // 但 pchlan 的 `EXTCNF_CTRL.OEM_WRITE_ENABLE` 分支不适用于 MTP，省掉。
    if ((mmio_read32(ctx.regs, regs::FEXTNVM) &
         cbits::fextnvm::SW_CONFIG_ICH8M) == 0)
        return 0;

    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const uint32_t mac_phy_ctrl = mmio_read32(ctx.regs, regs::PHY_CTRL);

    uint16_t oem = 0;
    loc_code_t rc = pch_read_locked(ctx, kPageHvOemBits, kRegHvOemBits, &oem);
    if (rc == 0) {
        oem &= static_cast<uint16_t>(~(hv::OEM_BITS_GBE_DIS |
                                       hv::OEM_BITS_LPLU));
        if (d0_state) {
            if ((mac_phy_ctrl & cbits::phy_ctrl::GBE_DISABLE) != 0)
                oem |= hv::OEM_BITS_GBE_DIS;
            if ((mac_phy_ctrl & cbits::phy_ctrl::D0A_LPLU) != 0)
                oem |= hv::OEM_BITS_LPLU;
        } else {
            if ((mac_phy_ctrl & (cbits::phy_ctrl::GBE_DISABLE |
                                 cbits::phy_ctrl::NOND0A_GBE_DISABLE)) != 0)
                oem |= hv::OEM_BITS_GBE_DIS;
            if ((mac_phy_ctrl & (cbits::phy_ctrl::D0A_LPLU |
                                 cbits::phy_ctrl::NOND0A_LPLU)) != 0)
                oem |= hv::OEM_BITS_LPLU;
        }

        // d0_state 或 MTP（!= pchlan）且复位未被 ME 禁 → 重启自协商提交。
        // check_reset_block 只轮询 FWSM，不会碰 PHY 页，可在持锁时调用
        // （Linux 同样是在 acquire 内调它）。
        if ((d0_state || kMacType != e1000e_abi::device::mac_type::pchlan) &&
            !pch_check_reset_block(ctx))
            oem |= hv::OEM_BITS_RESTART_AN;

        rc = pch_write_locked(ctx, kPageHvOemBits, kRegHvOemBits, oem);
    }

    pch_swflag_release(ctx);
    return rc;
}

// ════════════════════════════════════════════════════════════════
// sw_lcd_config（D0b1 / R0.6）：NVM 扩展配置区 → PHY
// ════════════════════════════════════════════════════════════════

/// 扩展配置区里「页选择」用的寄存器号（Linux `IGP01E1000_PHY_PAGE_SELECT`）。
constexpr uint16_t kLcdPageSelect = 0x1F;

/**
 * `e1000_sw_lcd_config_ich8lan()`（ich8lan.c:2240）里对**数据面**有效的部分。
 *
 * 为什么必须有：PCH 的 PHY 平台调校（AFE / Kumeran / in-band / PM_CTRL 那一组）
 * 不在 PHY 的 ROM 里，而在 NVM 的「扩展配置区」；该区在掉电/复位后**不会**
 * 自动重载（Linux 函数头注原话），所以每次 PHY 复位后由 SW 读出来写回。
 * 我们以前一条都没写 —— 实机表现为 RX 逐帧 FCS 坏（D0b 四窗 `frames=0`、
 * `crcerrs` ≈ 每窗 B+L 帧数），而 TX 正常。
 *
 * 读法（形状现场算，不写死任何值）：
 *   word_addr = ((EXTCNF_CTRL & 0x0FFF0000) >> 16) << 1    // DWORD → 字
 *   项数      =  (EXTCNF_SIZE & 0x00FF0000) >> 16
 *   每项两字：**先值、后地址**；地址 == 0x1F 是页选择（`addr |= page` 后继续），
 *   其余用 `addr |= 当前页` 写一条 PHY 寄存器。
 *
 * 与 Linux 的**故意差异**（都落日志，不静默）：
 *   ① 先把 NVM 字 0..0x3F 求和，必须等于 `NVM_SUM`(0xBABA) 才敢写 PHY。
 *      Linux 不校验；但 flash 协议读错时值常常「看着合理」，脏值写进 PHY
 *      比不写危险得多（D0b1 §9.2 的失败策略）。
 *   ② 校验和不过 / 读失败 / 任一条写失败 → **整段跳过 + ERROR**，不阻断
 *      online（Linux 是 return ret_val，会让整条 bring-up 失败）。
 *   ③ 不做同段的 `e1000_write_smbus_addr()` + `HV_LED_CONFIG`：那是 BMC
 *      SMBus 地址与 LED 极性，不碰数据面；需要 NVM 的 SMBus 字，属另一块。
 *
 * 整段持 SWFLAG（与 Linux 的 `phy.ops.acquire` 等价），内部一律走
 * `pch_write_locked`，不嵌套 acquire。
 */
loc_code_t pch_sw_lcd_config(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ① SW_CONFIG=0 → 硬件自己配置 PHY，SW 不插手（Linux 同样直接返回 0）。
    if ((mmio_read32(ctx.regs, regs::FEXTNVM) &
         cbits::fextnvm::SW_CONFIG_ICH8M) == 0) {
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: sw_lcd: hardware configures PHY "
                     "(FEXTNVM.SW_CONFIG=0), skip\n");
        return 0;
    }

    const uint32_t ctrl = mmio_read32(ctx.regs, regs::EXTCNF_CTRL);
    const uint32_t size = mmio_read32(ctx.regs, regs::EXTCNF_SIZE);
    const uint32_t count =
        (size & cbits::extcnf_size::EXT_PCIE_LENGTH_MASK) >>
        cbits::extcnf_size::EXT_PCIE_LENGTH_SHIFT;
    const uint32_t base_dword =
        (ctrl & cbits::extcnf_ctrl::EXT_CNF_POINTER_MASK) >>
        cbits::extcnf_ctrl::EXT_CNF_POINTER_SHIFT;

    if (count == 0) {
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: sw_lcd: ext region empty "
                     "(EXTCNF_SIZE=0x%08x), skip\n", (unsigned)size);
        return 0;
    }

    const uint32_t word_addr = base_dword << 1;

    // ② 校验和自证（我们的策略，不是 Linux 的）
    uint32_t sum = 0;
    {
        uint16_t head[64];
        if (pch_nvm_read_words(ctx.regs, 0, 64, head) != 0) {
            klog::printk(klog::level::ERROR,
                         "[e1000e] pch: sw_lcd: NVM head read failed, skip\n");
            return SRC_LOC();
        }
        for (uint32_t i = 0; i < 64; ++i)
            sum += head[i];
        sum &= 0xFFFFu;
        if (sum != e1000e_abi::nvm::eeprom::SUM) {
            klog::printk(klog::level::ERROR,
                         "[e1000e] pch: sw_lcd: NVM checksum 0x%04x != "
                         "0x%04x, skip (不拿脏值写 PHY)\n",
                         (unsigned)sum,
                         (unsigned)e1000e_abi::nvm::eeprom::SUM);
            return SRC_LOC();
        }
    }

    // ③ 整段持 SWFLAG
    if (pch_swflag_acquire(ctx) != 0) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: sw_lcd: swflag acquire failed, skip\n");
        return SRC_LOC();
    }

    klog::printk(klog::level::INFO,
                 "[e1000e] pch: sw_lcd begin base_word=0x%04x count=%u "
                 "checksum=0x%04x\n",
                 (unsigned)word_addr, (unsigned)count, (unsigned)sum);

    // 分批读：一次 16 项 = 32 字。栈上不放大缓冲，flash 往返也不至于太碎。
    constexpr uint32_t kPairsPerBatch = 16;
    uint16_t page = 0;
    uint32_t written = 0;
    loc_code_t rc = 0;

    for (uint32_t i = 0; i < count;) {
        const uint32_t batch =
            (count - i > kPairsPerBatch) ? kPairsPerBatch : (count - i);
        const uint32_t at = word_addr + i * 2;
        uint16_t buf[kPairsPerBatch * 2];

        if (at > 0xFFFFu ||
            pch_nvm_read_words(ctx.regs, static_cast<uint16_t>(at),
                               static_cast<uint16_t>(batch * 2), buf) != 0) {
            klog::printk(klog::level::ERROR,
                         "[e1000e] pch: sw_lcd: NVM read failed at word "
                         "0x%04x (item %u), abort\n",
                         (unsigned)at, (unsigned)i);
            rc = SRC_LOC();
            break;
        }

        for (uint32_t k = 0; k < batch; ++k) {
            const uint16_t value = buf[k * 2];
            uint16_t addr = buf[k * 2 + 1];

            if (addr == kLcdPageSelect) {
                page = value;              // 页选择项本身不是写
                continue;
            }
            addr = static_cast<uint16_t>((addr & 0x1Fu) | page);

            const uint32_t pg = addr >> paddr::PAGE_SHIFT;
            const uint32_t rg = addr & paddr::MAX_REG_ADDRESS;
            const loc_code_t wrc = pch_write_locked(ctx, pg, rg, value);
            if (wrc != 0) {
                klog::printk(klog::level::ERROR,
                             "[e1000e] pch: sw_lcd: write failed item=%u "
                             "page=%u reg=%u value=0x%04x, abort\n",
                             (unsigned)(i + k), (unsigned)pg, (unsigned)rg,
                             (unsigned)value);
                rc = wrc;
                break;
            }
            ++written;
            klog::printk(klog::level::INFO,
                         "[e1000e] pch: sw_lcd: page=%u reg=%u value=0x%04x\n",
                         (unsigned)pg, (unsigned)rg, (unsigned)value);
        }
        if (rc != 0)
            break;
        i += batch;
    }

    pch_swflag_release(ctx);

    if (rc == 0)
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: sw_lcd ok (writes=%u)\n",
                     (unsigned)written);
    return rc;
}

/**
 * `e1000_post_phy_reset_ich8lan`（ich8lan.c:3007）里对 pch_mtp 生效的部分：
 *   ① 复位未被 ME 禁时，等 10 ms 让硬件静下来；
 *   ② 清 `BM_PORT_GEN_CFG.BM_WUC_HOST_WU_BIT`（812/82577 的 Rx buffer 隐患，
 *      Linux 对所有 >= pchlan 的 MAC 都做）；
 *   ③ `sw_lcd_config`：NVM 扩展配置区 → PHY（D0b1 / R0.6，见下）；
 *   ④ `oem_bits_config(d0=true)`。
 *
 * 返回值：①②③ 失败只告警不阻断（③ 见函数头注的「故意差异 ②」）；
 * ④ 的失败上抛，让调用方日志能定位到 oem-bits 这一步。
 */
loc_code_t pch_post_reset(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // Linux：复位被禁则 post 流程整体跳过（返回 0，不是失败）。
    if (pch_check_reset_block(ctx)) {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: post-reset skipped (reset blocked by ME)\n");
        return 0;
    }

    wait_ms(kCfgDoneDelayMs);   // usleep_range(10000, 11000)

    // ② host wakeup 位：读失败不阻断后续 oem_bits。
    uint16_t gen = 0;
    if (pch_read_reg(ctx, kPageBmPortGenCfg, kRegBmPortGenCfg, &gen) == 0) {
        gen &= static_cast<uint16_t>(~bm_wuc::WUC_HOST_WU_BIT);
        (void)pch_write_reg(ctx, kPageBmPortGenCfg, kRegBmPortGenCfg, gen);
    } else {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: BM_PORT_GEN_CFG read failed\n");
    }

    // ③ sw_lcd_config：NVM 扩展配置区 → PHY（D0b1 / R0.6）
    //
    // 失败只告警不阻断：整段跳过时 PHY 回到「只有 ROM 默认值」的状态，
    // online 仍然能起 link（TX 可用），RX 则会以「每一帧 FCS 坏」的形式
    // 暴露——比让整条 bring-up 在 reset 阶段就断掉更容易判读。
    if (pch_sw_lcd_config(ctx) != 0)
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: sw_lcd warn (整段跳过，PHY 只有 ROM 默认值)\n");

    // ④ OEM bits：这一步直接决定 1000 是否被 a1000_dis 禁掉。
    const loc_code_t oem_rc = pch_oem_bits_config(ctx, true);
    if (oem_rc == 0) {
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: oem-bits ok (GBE_DIS/LPLU per PHY_CTRL)\n");
    } else {
        klog::printk(klog::level::WARNING, "[e1000e] pch: oem-bits warn\n");
    }

    return oem_rc;
}

// ════════════════════════════════════════════════════════════════
// 生命周期：reset（workarounds 后半 + phy_hw_reset_ich8lan）
// ════════════════════════════════════════════════════════════════

/**
 * 照 `init_phy_workarounds_pchlan` 后半 + `e1000e_phy_hw_reset_generic`
 * + `e1000_get_cfg_done_ich8lan`：
 *   ① check_reset_block（30 × 10 ms，被 ME 禁则失败）
 *   ② CTRL.PHY_RST 脉冲（SWFLAG 包住，100 us）→ settle 300 us
 *   ③ get_cfg_done：mdelay(10) → 等 LAN_INIT_DONE（有界，超时告警继续）
 *      → 清 PHYRA
 *   ④ 再 check_reset_block（ME 复位后又锁就停）
 *   ⑤ MTP：acquire → reconfigure_k1 → release
 *   ⑥ 页缓存失效（复位后 PHY 页选择回到缺省）
 */
loc_code_t pch_reset(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ① Reset blocked by ME?
    klog::printk(klog::level::INFO, "[e1000e] pch: enter reset-block\n");
    if (pch_check_reset_block(ctx)) {
        klog::printk(klog::level::ERROR,
                     "[e1000e] pch: reset blocked by ME FWSM=0x%08x\n",
                     (unsigned)mmio_read32(ctx.regs, regs::FWSM));
        return SRC_LOC();
    }

    // ② 全芯片复位（Linux `e1000_reset_hw_ich8lan()`，ich8lan.c:4834）
    //
    // 为什么必须是**全芯片**而不是只脉冲 PHY_RST：Linux 那段注释写得很直白
    // ——「Full-chip reset requires MAC and PHY reset at the same time to make
    // sure the interface between MAC and the external PHY is reset.」
    // 我们此前只写 `CTRL.PHY_RST`，MAC 侧（含 Kumeran 接口、地址过滤表、
    // TCTL/RCTL）一直是固件留下的现场。实机现象正好落在「MAC↔PHY 这一段」：
    // link 1000/full、TX 正常，RX 每帧 FCS 坏（D0b 四窗 `frames=0`）。
    //
    // 顺序逐条照 Linux：关 PCIe master → 关中断 → 停 TX/RX → 10 ms →
    // `CTRL = ctrl | PHY_RST | RST` → 20 ms。RST 由硬件自清，不再回写。
    klog::printk(klog::level::INFO, "[e1000e] pch: enter chip-reset\n");

    // (a) 关 PCIe master：复位期间挂在总线上的请求会让复位不干净。
    //     超时只告警（Linux 同样只 e_dbg 后继续）。
    uint32_t ctrl_m = mmio_read32(ctx.regs, regs::CTRL);
    mmio_write32(ctx.regs, regs::CTRL,
                 ctrl_m | cbits::ctrl::GIO_MASTER_DISABLE);
    (void)mmio_read32(ctx.regs, regs::STATUS);          // e1e_flush
    bool master_off = false;
    for (uint32_t i = 0; i < kMasterDisablePoll; ++i) {
        if ((mmio_read32(ctx.regs, regs::STATUS) &
             cbits::status::GIO_MASTER_ENABLE) == 0) {
            master_off = true;
            break;
        }
        wait_us(kMasterDisablePollUs);
    }
    if (!master_off)
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: chip-reset: GIO master still enabled\n");

    // (b) 关中断 + 停 TX/RX，再等 10 ms 让在飞事务落地。
    mmio_write32(ctx.regs, regs::IMC, 0xFFFFFFFFu);
    mmio_write32(ctx.regs, regs::RCTL, 0);
    mmio_write32(ctx.regs, regs::TCTL, cbits::tctl::PSP);
    (void)mmio_read32(ctx.regs, regs::STATUS);          // e1e_flush
    wait_ms(kChipResetSettleMs);

    // (c) 同一拍置 PHY_RST 与 RST（这是与「只脉冲 PHY_RST」的唯一区别）。
    klog::printk(klog::level::INFO,
                 "[e1000e] pch: enter phy-reset (chip reset, MAC+PHY)\n");
    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

    const uint32_t ctrl = mmio_read32(ctx.regs, regs::CTRL);
    mmio_write32(ctx.regs, regs::CTRL,
                 ctrl | cbits::ctrl::PHY_RST | cbits::ctrl::RST);

    // ⚠ 这里**绝对不能读任何寄存器**。Linux 在完全同一行上的注释是
    //   ew32(CTRL, (ctrl | E1000_CTRL_RST));
    //   /* cannot issue a flush here because it hangs the hardware */
    //   msleep(20);
    // 我们的 `e1e_flush` 就是「读一次 STATUS」。复位一旦写入，在硬件完成
    // 之前发起的 MMIO 读等不到 PCIe completion —— 实机表现是整机停住
    // （shell 不再出下一行、i8042 的 LED worker 也不跑，大写锁定灯不变）。
    // 2026-11-29 实机三份日志（KSEVATJ…/Z43VT1…/H8CC4T…）就是在
    // `online: started` 之后一行都没有：那一版这里写了 flush，且把
    // `kChipResetDelayMs` 直接当微秒喂给了 `kthread_sleep_hres`（20 µs）。
    wait_ms(kChipResetDelayMs);                          // Linux msleep(20)

    // 复位之后**这 20 ms 之内一次寄存器都不碰**，这是 Linux 的隐式契约：
    // 它的下一次读发生在 `e1000_get_cfg_done_generic()` 的 mdelay(10) 之后
    // （≈30 ms）。所以这里刻意不做三件事：
    //   · 不回读/清 CTRL：RST 由硬件自清，Linux 也不回读；
    //   · 不调用 `pch_swflag_release()`：它第一步就要读 EXTCNF_CTRL，而复位
    //     已经把 SWFLAG 清掉了（Linux 在这条路径上也只是 clear_bit 软件标记，
    //     不碰硬件位）。真若复位没发生、SWFLAG 还占着，后面的
    //     `pch_swflag_acquire()` 会有界超时并打 WARNING，是「可判读的失败」，
    //     不是挂死；
    //   · 不做 300 us 的 settle 忙等：下面 get_cfg_done 的 10 ms 已经覆盖。
    //
    // 然后才是 ③ get_cfg_done（mdelay(10) + 有界等 LAN_INIT_DONE），
    // 与 Linux 的读数时机一致。

    // ③ get_cfg_done：generic mdelay(10) + 有界等 LAN_INIT_DONE
    klog::printk(klog::level::INFO, "[e1000e] pch: enter cfg-done\n");
    wait_ms(kCfgDoneDelayMs);

    bool lan_init_done = false;
    uint32_t status = 0;
    for (uint32_t i = 0; i < kLanInitTimeout; ++i) {
        status = mmio_read32(ctx.regs, regs::STATUS);
        if ((status & cbits::status::LAN_INIT_DONE) != 0) {
            lan_init_done = true;
            break;
        }
        kthread_sleep_hres(kLanInitPollUs);
    }

    // Linux `e1000_lan_init_done_ich8lan` 是 void：等不到只 e_dbg，不阻断。
    // 这里升为 WARNING 但继续往下走——后面还有 reset-block 检查、PHY ID
    // 读取、copper_setup，真有问题会在那些具名步骤暴露，而不是在这里
    // 把一次可能仍可用的 PHY 直接判死。
    if (!lan_init_done)
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: LAN_INIT_DONE timeout (continuing) "
                     "STATUS=0x%08x\n",
                     (unsigned)status);

    // Clear PHY Reset Asserted bit（只清 PHYRA）
    status = mmio_read32(ctx.regs, regs::STATUS);
    if ((status & cbits::status::PHYRA) != 0)
        mmio_write32(ctx.regs, regs::STATUS,
                     status & ~cbits::status::PHYRA);

    // ④ ME blocked access after reset?
    klog::printk(klog::level::INFO, "[e1000e] pch: enter post-k1\n");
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

    // ⑥ 清 LAN_INIT_DONE（Linux `e1000_lan_init_done_ich8lan` 末尾会清；
    //    我们此前只清 PHYRA，会把上一次 init 的完成位留到下一次）。
    status = mmio_read32(ctx.regs, regs::STATUS);
    if ((status & cbits::status::LAN_INIT_DONE) != 0)
        mmio_write32(ctx.regs, regs::STATUS,
                     status & ~cbits::status::LAN_INIT_DONE);

    // ⑦ 复位后页缓存失效
    ctx.page = page_unknown;

    // ⑧ H2e：Linux `e1000_phy_hw_reset_ich8lan` 在 generic 复位之后一定会
    //    跑 `e1000_post_phy_reset_ich8lan`。我们此前漏了这一段，导致 PHY
    //    带着复位默认的 `a1000_dis=1`（1000 禁用）去自协商，落到 10M。
    klog::printk(klog::level::INFO, "[e1000e] pch: enter post-reset\n");
    const loc_code_t post_rc = pch_post_reset(ctx);
    if (post_rc == 0)
        klog::printk(klog::level::INFO, "[e1000e] pch: post-reset ok\n");
    else
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: post-reset warn\n");

    // ⑨ 复位收尾（`e1000_reset_hw_ich8lan` 尾部，ich8lan.c:4926 起）：
    //    · 再关一次中断并读 ICR 清 residue（复位期间可能积了事件）；
    //    · `KABGTXD |= BGSQLBIAS` —— AFE 的 band-gap/squelch 偏置。Linux 对
    //      所有 PCH 无条件写这一位，我们此前只定义了常量、一次没写过。
    //      它是模拟前端的基准偏置，漏掉的后果就是「能起 link、能发、收不好」。
    mmio_write32(ctx.regs, regs::IMC, 0xFFFFFFFFu);
    (void)mmio_read32(ctx.regs, regs::ICR);

    uint32_t kabgtxd = mmio_read32(ctx.regs, regs::KABGTXD);
    if ((kabgtxd & cbits::kabgtxd::BGSQLBIAS) == 0) {
        mmio_write32(ctx.regs, regs::KABGTXD,
                     kabgtxd | cbits::kabgtxd::BGSQLBIAS);
        (void)mmio_read32(ctx.regs, regs::STATUS);      // e1e_flush
    }
    const uint32_t kabgtxd_after = mmio_read32(ctx.regs, regs::KABGTXD);
    klog::printk(klog::level::INFO,
                 "[e1000e] pch: KABGTXD=0x%08x (BGSQLBIAS=%u)\n",
                 (unsigned)kabgtxd_after,
                 (unsigned)((kabgtxd_after & cbits::kabgtxd::BGSQLBIAS) != 0));

    // `CTRL_EXT.DPG_EN` 的清除只对 `>= pch_ptp` 生效（Linux 的枚举序里
    // pch_mtp 在 pch_ptp **之前**），本 profile（mtp）不碰。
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
 *   → advertise(MII_ADVERTISE / MII_CTRL1000) + BMCR ANENABLE|ANRESTART
 *
 * **不写 KMRNCTRLSTA**：MTP 的 `setup_copper_link_pch_lpt` 只做上面的
 * 82577 CRS/MDIX；KMRN 的 `TIMEOUTS/INBAND_PARAM` 是更老的
 * `e1000_setup_physical_interface_ich8lan`（ich8lan.c:5214）才写，按 Linux
 * 删除。全部经公开 `pch_read_reg/write_reg`（各自 acquire），不在持锁时调。
 */
loc_code_t pch_copper_setup(phy_ctx& ctx)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    klog::printk(klog::level::INFO, "[e1000e] pch: enter copper\n");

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

/**
 * H2c：link up 之后的 PCH post-link workaround。
 *
 * 逐条对拍 Linux `e1000_check_for_copper_link_ich8lan`（ich8lan.c:1521）
 * 的 `(hw->mac.type >= e1000_pch2lan) && link` 段落：
 *   ① TIPG.IPGT                （:1547-1565，保留 IPGR1/IPGR2）
 *   ② EMI `I217_RX_CONFIG`     （:1571-1578，经 0x10/0x11）
 *   ③ `I217_PLL_CLOCK_GATE`    （:1580-1591）
 *   ④ `HV_PM_CTRL.K1_CLK_REQ`  （:1593-1599，仅 1000M）
 *   ⑤ `PHY_REG(776,20)` 间隔   （:1603-1642，pch_spt+）
 *   ⑥ `FEXTNVM4` beacon 8 usec （:1655-1667，MAC 侧，无条件）
 *
 * ①②③④⑤ 在**同一次** SWFLAG acquire 内完成（对齐 Linux 的
 * `phy.ops.acquire` → 一段 locked 访问 → `release`），不逐项 acquire。
 * 返回值只在调用方记 WARNING 用：link 已经起来了，workaround 失败不阻断。
 */
loc_code_t pch_link_up(phy_ctx& ctx, uint32_t speed_mbps, bool full_duplex)
{
    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ① TIPG：只改 IPGT，保留 IPGR1/IPGR2 的上游值。
    uint32_t tipg = mmio_read32(ctx.regs, regs::TIPG);
    tipg &= ~cbits::tipg::IPGT_MASK;
    if (!full_duplex && speed_mbps == 10) {
        // 10M half：拉长 IPG，降低冲突，同时把 PHY Rx latency 调低（②）
        tipg |= kTipgIpgt10Half;
    } else if (full_duplex && speed_mbps != 1000) {
        // pch_spt+ 的 100/10 full 专用值
        tipg |= kTipgIpgtSptFdNonGig;
    } else {
        // 其它（含 1000M）回默认
        tipg |= kTipgIpgtDefault;
    }
    mmio_write32(ctx.regs, regs::TIPG, tipg);

    loc_code_t rc = 0;
    if (pch_swflag_acquire(ctx) == 0) {
        // ② EMI I217_RX_CONFIG：10M half → 0，其余 → 1
        const uint16_t emi_val =
            (!full_duplex && speed_mbps == 10) ? 0u : 1u;
        if (rc == 0)
            rc = pch_write_locked(ctx, kPage0, emi::ADDR, i217::RX_CONFIG);
        if (rc == 0)
            rc = pch_write_locked(ctx, kPage0, emi::DATA, emi_val);

        // ③ I217_PLL_CLOCK_GATE：清 11 位字段后按速率重填
        uint16_t pll = 0;
        if (rc == 0)
            rc = pch_read_locked(ctx, kPagePllClockGate, kRegPllClockGate, &pll);
        if (rc == 0) {
            pll &= ~i217::PLL_CLOCK_GATE_MASK;
            if (speed_mbps == 100 || speed_mbps == 10) {
                pll |= kPllGate100Or10;
            } else if (kMacType == e1000e_abi::device::mac_type::pch_mtp ||
                       kMacType == e1000e_abi::device::mac_type::pch_ptp) {
                pll |= kPllGate1000Mtp;
            } else {
                pll |= kPllGateDefault;
            }
            rc = pch_write_locked(ctx, kPagePllClockGate, kRegPllClockGate, pll);
        }

        // ④ 1000M：置 K1_CLK_REQ，并关闭 K1。
        //
        // K1_CLK_REQ 不站住，1G 链路会掉回 10M；但 **K1_ENABLE 必须同时关掉**：
        // 2026-11-29 的 A/B（kshell_log_GG30KFP0QMCEY8FBPNR7）在同一台
        // I219-LM 上给出：
        //   770.17=0xD304（K1 on） → rx 85 帧 / max 1514 / crcerrs 17
        //                            / 770.16 bit8=1（3 KB FIFO 溢出）
        //   770.17=0xB304（K1 off）→ rx 378 帧 / max 9014 / crcerrs 0
        //                            / 770.16 bit8=0
        // 平台 K1 退出延迟超过数据手册 §7.2 的 10 us 预算；>3 KB 的帧在
        // 唤醒窗口里把 3 KB FIFO 撑爆。1G 下禁用 K1 是 9K RX 的必要条件。
        if (rc == 0 && speed_mbps == 1000) {
            uint16_t pm_ctrl = 0;
            rc = pch_read_locked(ctx, kPageHvPmCtrl, kRegHvPmCtrl, &pm_ctrl);
            if (rc == 0) {
                pm_ctrl |= hv::PM_CTRL_K1_CLK_REQ;
                pm_ctrl &= static_cast<uint16_t>(~hv::PM_CTRL_K1_ENABLE);
                pm_ctrl |= hv::PM_CTRL_GIGA_K1_DISABLE;
                rc = pch_write_locked(ctx, kPageHvPmCtrl, kRegHvPmCtrl,
                                      pm_ctrl);
                if (rc == 0) {
                    klog::printk(klog::level::INFO,
                                 "[e1000e] pch: k1 off at 1g (770.17=0x%04x)\n",
                                 (unsigned)pm_ctrl);
                }
            }
        }

        // ⑤ pch_spt+：1000M 时保证 PTR 间隔 >= 0x18；非 1000M 写 0xC023。
        if (rc == 0) {
            if (speed_mbps == 1000) {
                uint16_t data = 0;
                rc = pch_read_locked(ctx, kPagePtrGap, kRegPtrGap, &data);
                if (rc == 0) {
                    const uint16_t ptr_gap =
                        static_cast<uint16_t>((data >> 2) & 0x3FFu);
                    if (ptr_gap < kPtrGapMin) {
                        data &= static_cast<uint16_t>(~(0x3FFu << 2));
                        data |= static_cast<uint16_t>(kPtrGapMin << 2);
                        rc = pch_write_locked(ctx, kPagePtrGap, kRegPtrGap,
                                              data);
                    }
                }
            } else {
                rc = pch_write_locked(ctx, kPagePtrGap, kRegPtrGap,
                                      kPtrGapNonGig);
            }
        }

        pch_swflag_release(ctx);
    } else {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: link-up workaround: swflag acquire failed\n");
        rc = SRC_LOC();
    }

    // ⑥ FEXTNVM4 beacon 8 usec（MAC 寄存器，与 SWFLAG 无关；Linux 在 PHY
    //    段落之后无条件执行）。
    uint32_t fextnvm4 = mmio_read32(ctx.regs, regs::FEXTNVM4);
    fextnvm4 &= ~cbits::fextnvm4::BEACON_DURATION_MASK;
    fextnvm4 |= cbits::fextnvm4::BEACON_DURATION_8USEC;
    mmio_write32(ctx.regs, regs::FEXTNVM4, fextnvm4);

    return rc;
}

// ════════════════════════════════════════════════════════════════
// H4：巨帧（MTU > 1500）的 TX workaround
// ════════════════════════════════════════════════════════════════

constexpr uint32_t phy_page(uint32_t offset)
{
    return offset >> paddr::PAGE_SHIFT;
}

constexpr uint32_t phy_num(uint32_t offset)
{
    return offset & paddr::MAX_REG_ADDRESS;
}

/**
 * Linux `e1000_lv_jumbo_workaround_ich8lan(hw, true)`（ich8lan.c:2705）
 * 里对 **TX** 生效的部分。
 *
 * 为什么必须有：PCH 的 PHY 在巨帧下要加大 Tx FIFO 的读写指针间隙，否则
 * 发出去的 9K 帧会带 CRC 错（Linux commit 493004d 把 776.20 的 gap 从
 * 0x1A 提到 0x1F 就是这个原因）。`pch_link_up` 为 1000M 只保证 gap >= 0x18，
 * 不够巨帧用，所以这里在 link 稳定后覆盖成 0x1F。
 *
 * 不做 Linux 的 RX 侧动作（RAR→PHY、FFLT_DBG、RCTL.SECRC、769.20 之外的
 * Rx 过滤）：本驱动没有 RX 环，那些只影响收包。
 *
 * 整段持 SWFLAG（与 Linux 在各 e1e_rphy 内各自 acquire 等价，且更原子）；
 * `Rx path disable` 只是为了写入期间隔离，最后无条件恢复。
 *
 * 失败只告警不阻断 online：Linux 这里也是 `e_dbg` 级别。巨帧发不出去时
 * 先看这条日志里的步骤号。
 */
/// 巨帧 workaround 的分组位（见 `family_ops::jumbo` 注释）。
constexpr uint32_t kJumboGrpKmrnCtrl = 1u << 0;
constexpr uint32_t kJumboGrpCvSmb    = 1u << 1;
constexpr uint32_t kJumboGrpKmrnMode = 1u << 2;
constexpr uint32_t kJumboGrpTxFifo   = 1u << 3;
constexpr uint32_t kJumboGrpMacFflt  = 1u << 4;

loc_code_t pch_jumbo_tx_config(phy_ctx& ctx, uint32_t mask)
{
    if (mask == 0)
        return 0;                       // 整块不跑（默认口径）

    if (ctx.regs == nullptr)
        return SRC_LOC();

    // ⓪ MAC 侧：`FFLT_DBG`（Linux `e1000_lv_jumbo_workaround_ich8lan` 里
    //    `mac_reg &= ~BIT(14); mac_reg |= (7 << 15);`）。与 PHY 访问无关，
    //    不需要 SWFLAG。本机实测 bit0/bit1 那两组 PHY 写会**直接切断**
    //    PHY→MAC（连坏帧都收不到，见 2026-11-29 第八轮 bisect），所以
    //    `online jumbo` 默认只开这 MAC 侧一组。
    if ((mask & kJumboGrpMacFflt) != 0) {
        // 2026-11-29 第九轮实测：这一组会让**每一帧**都被 MAC 判成 CRC 错
        // （数据与长度都对、FCS 也在缓冲里，但 `status` 的 CE 位置起）。
        // 也就是说 FFLT_DBG bits17:15 改变了 MAC 计算/比对 FCS 的口径。
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: jumbo-mac: 已被证实有害（全帧 CE），"
                     "仅供取证，不要当产品路径\n");
        const uint32_t fflt = mmio_read32(ctx.regs, regs::FFLT_DBG);
        mmio_write32(ctx.regs, regs::FFLT_DBG,
                     (fflt & ~0x00004000u) | 0x00038000u);
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: jumbo-mac: FFLT_DBG 0x%08x -> 0x%08x\n",
                     (unsigned)fflt,
                     (unsigned)mmio_read32(ctx.regs, regs::FFLT_DBG));
    }

    if (pch_swflag_acquire(ctx) != 0) {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: jumbo-tx: swflag acquire failed\n");
        return SRC_LOC();
    }

    loc_code_t rc = 0;
    uint32_t step = 0;
    uint16_t saved_rx_path = 0;
    bool rx_path_saved = false;

    // ① 关 PHY Rx 路径（BIT(14)）
    step = 1;
    if (rc == 0) {
        rc = pch_read_locked(ctx, phy_page(jumbo::RX_PATH_CTRL),
                             phy_num(jumbo::RX_PATH_CTRL), &saved_rx_path);
        if (rc == 0) {
            rx_path_saved = true;
            rc = pch_write_locked(ctx, phy_page(jumbo::RX_PATH_CTRL),
                                  phy_num(jumbo::RX_PATH_CTRL),
                                  static_cast<uint16_t>(saved_rx_path |
                                                        jumbo::RX_PATH_DISABLE));
        }
    }

    // ② KMRN CTRL：置 BIT(0)                    [bit0 组]
    uint16_t data = 0;
    step = 2;
    if (rc == 0 && (mask & kJumboGrpKmrnCtrl) != 0) {
        rc = pch_kmrn_read_locked(ctx, kmrn::CTRL_OFFSET, &data);
        if (rc == 0)
            rc = pch_kmrn_write_locked(ctx, kmrn::CTRL_OFFSET,
                                       static_cast<uint16_t>(data | 0x0001u));
    }

    // ③ KMRN HD_CTRL：bits 11:8 = 0xB
    step = 3;
    if (rc == 0) rc = pch_kmrn_read_locked(ctx, kmrn::HD_CTRL, &data);
    if (rc == 0)
        rc = pch_kmrn_write_locked(ctx, kmrn::HD_CTRL,
                                   static_cast<uint16_t>((data & ~0x0F00u) |
                                                         0x0B00u));

    // ④ PHY 769.23（CV_SMB_CTRL）：bits 11:5 = 0x37        [bit1 组]
    step = 4;
    if (rc == 0 && (mask & kJumboGrpCvSmb) != 0) {
        rc = pch_read_locked(ctx, phy_page(jumbo::CV_SMB_CFG),
                             phy_num(jumbo::CV_SMB_CFG), &data);
        if (rc == 0)
            rc = pch_write_locked(ctx, phy_page(jumbo::CV_SMB_CFG),
                                  phy_num(jumbo::CV_SMB_CFG),
                                  static_cast<uint16_t>(
                                      (data & ~jumbo::CV_SMB_CFG_MASK) |
                                      jumbo::CV_SMB_CFG_VALUE));
    }

    // ⑤ PHY 769.16（KMRN_MODE_CTRL）：清 BIT(13)           [bit2 组]
    step = 5;
    if (rc == 0 && (mask & kJumboGrpKmrnMode) != 0) {
        rc = pch_read_locked(ctx, phy_page(hv::KMRN_MODE_CTRL),
                             phy_num(hv::KMRN_MODE_CTRL), &data);
        if (rc == 0)
            rc = pch_write_locked(ctx, phy_page(hv::KMRN_MODE_CTRL),
                                  phy_num(hv::KMRN_MODE_CTRL),
                                  static_cast<uint16_t>(data &
                                                        ~jumbo::KMRN_MODE_BIT13));
    }

    // ⑥ PHY 776.20：Tx FIFO 读写指针间隙 = 0x1F           [bit3 组]
    step = 6;
    if (rc == 0 && (mask & kJumboGrpTxFifo) != 0) {
        rc = pch_read_locked(ctx, phy_page(jumbo::TX_FIFO_PTR_GAP),
                             phy_num(jumbo::TX_FIFO_PTR_GAP), &data);
        if (rc == 0)
            rc = pch_write_locked(ctx, phy_page(jumbo::TX_FIFO_PTR_GAP),
                                  phy_num(jumbo::TX_FIFO_PTR_GAP),
                                  static_cast<uint16_t>(
                                      (data & ~jumbo::TX_PTR_GAP_MASK) |
                                      jumbo::TX_PTR_GAP_VALUE));
    }

    // ⑦ PHY 776.23：固定值 0xF100                        [bit3 组]
    step = 7;
    if (rc == 0 && (mask & kJumboGrpTxFifo) != 0)
        rc = pch_write_locked(ctx, phy_page(jumbo::TX_CFG),
                              phy_num(jumbo::TX_CFG), jumbo::TX_CFG_VALUE);

    // ⑧ HV_PM_CTRL：置 BIT(10)
    step = 8;
    if (rc == 0)
        rc = pch_read_locked(ctx, phy_page(hv::PM_CTRL),
                             phy_num(hv::PM_CTRL), &data);
    if (rc == 0)
        rc = pch_write_locked(ctx, phy_page(hv::PM_CTRL),
                              phy_num(hv::PM_CTRL),
                              static_cast<uint16_t>(data | jumbo::PM_CTRL_BIT10));

    // ⑨ 恢复 Rx 路径（无论前面成败）
    if (rx_path_saved)
        (void)pch_write_locked(ctx, phy_page(jumbo::RX_PATH_CTRL),
                               phy_num(jumbo::RX_PATH_CTRL),
                               static_cast<uint16_t>(saved_rx_path &
                                                     ~jumbo::RX_PATH_DISABLE));

    pch_swflag_release(ctx);

    if (rc == 0)
        klog::printk(klog::level::INFO,
                     "[e1000e] pch: jumbo-tx ok (mask=0x%x tx_ptr_gap=0x%02x)\n",
                     (unsigned)mask,
                     (unsigned)(jumbo::TX_PTR_GAP_VALUE >> 2));
    else
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: jumbo-tx failed at step %u\n",
                     (unsigned)step);
    return rc;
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
    pch_link_up,
    pch_jumbo_tx_config,   // H4：巨帧 Tx FIFO 指针间隙 + KMRN 模式
    nullptr,   // tx_tipg_init：TIPG 只由 pch_link_up 按速率改 IPGT，
               // IPGR1/IPGR2 保留 NVM 缺省（实机 IPGR2=9，H3 实机证据）
    pch_nvm_read_words,   // R0.5：NVM 字读（flash 窗口，SPT+ 只有 32 位访问）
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
