/**
 * family_pch.cpp — I219（PCH MTP）家族 profile（H2a：只读取证）
 *
 * 本跳只做 PCH 的 **HV 只读地址规则**，用来复核 H0 在 addr 1 上读到的
 * 全 0 PHY ID：Linux 对 PCH 的 page 0（IEEE 0..15，含 BMCR/BMSR/PHYID）
 * 走 MDIO **addr 2**，不是 addr 1。`prepare` 故意返回失败，让
 * `e1000e online` 在 PHY reset / PHY 写之前停下——H2a 只做只读取证。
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
 *      不实现：记一行日志并返回失败（H2b）。
 *
 *   注意页选择寄存器（reg 31，IGP01E1000_PHY_PAGE_SELECT）本身由
 *   `e1000_set_page_igp` 固定用 **addr 1** 写；写完再按 page 规则恢复
 *   最终访问地址（Linux 注释："sets phy.addr to 1 so the caller must set
 *   it appropriately after this function returns"）。
 *
 * SWFLAG
 * ------
 *   PCH 的每次 HV 访问在 Linux 里都先 `hw->phy.ops.acquire`（=
 *   `e1000_acquire_swflag_ich8lan`，ich8lan.c:1883）再 `release`
 *   （ich8lan.c:1946）：先等 `EXTCNF_CTRL.SWFLAG` 为 0（100 × 1 ms），
 *   置 1 后等站住（1000 × 1 ms）。这是**硬件信号量**，不是 OS 锁，
 *   不参与 `Docs/LockDiscipline.md` 的锁序。失败只记日志，不刷屏。
 *
 * 本文件不认设备 ID；`family_pch_lookup` 是唯一入口。
 */
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // EXTCNF_CTRL / STATUS
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // bits::extcnf_ctrl
#include "arch/x86_64/core_hardwares/e1000e/phy.hpp"        // hv / igp / addr
#include "ktime.h"                                          // microsecond_polling
#include "log/printk.h"                                     // klog::printk

namespace e1000e_phy {

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace paddr = e1000e_abi::phy::addr;
namespace hv    = e1000e_abi::phy::hv;
namespace igp   = e1000e_abi::phy::igp;

// ── SWFLAG 等待参数（驱动策略，不是硅片 ABI）─────────────────────────
constexpr uint32_t kSwflagReleaseTimeoutMs = 100;  // PHY_CFG_TIMEOUT（defines.h:513）
constexpr uint32_t kSwflagAcquireTimeoutMs = 1000; // SW_FLAG_TIMEOUT（ich8lan.h:226）
constexpr uint64_t kSwflagPollIntervalUs   = 1'000; // Linux mdelay(1)

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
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
 * read/write 的共同骨架。`out` 非空 = 读、`value` 有效 = 写。
 * 顺序严格照 Linux：
 *   选页（仅 reg > 15）→ 按 page 定最终 addr → MDIC 访问；
 *   SWFLAG 包住整段（含选页）。
 */
loc_code_t pch_access(phy_ctx& ctx, uint32_t page, uint32_t reg,
                      bool write, uint16_t* out, uint16_t value)
{
    if (ctx.regs == nullptr || page > 0xFFFFu)
        return SRC_LOC();

    const uint32_t reg_num = reg & paddr::MAX_REG_ADDRESS;

    // ④ page 800（WUC）与 1..767（debug 端口）留到 H2b。
    if (page == paddr::BM_WUC_PAGE ||
        (page > 0 && page < paddr::HV_INTC_FC_PAGE_START)) {
        klog::printk(klog::level::WARNING,
                     "[e1000e] pch: hv page %u reg %u not implemented "
                     "(H2a read-only)\n",
                     (unsigned)page, (unsigned)reg_num);
        return SRC_LOC();
    }

    if (pch_swflag_acquire(ctx) != 0)
        return SRC_LOC();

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
// 生命周期（H2a 只读：prepare 故意失败，reset/copper 留给 H2b）
// ════════════════════════════════════════════════════════════════

/**
 * H2a 刻意不实现：gate / ULP / SMBus / LANPHYPC / K1 都会写 PHY 或 MAC
 * 状态。返回失败让 `e1000e online` 停在 PHY reset / PHY 写之前；只读命令
 * （`e1000e phy` / `phyrd`）不经过这里，仍然可以取证。
 */
loc_code_t pch_prepare(phy_ctx& /*ctx*/)
{
    klog::printk(klog::level::WARNING,
                 "[e1000e] pch: prepare not implemented (H2a read-only)\n");
    return SRC_LOC();
}

/// H2b 实现：check_reset_block → CTRL.PHY_RST 脉冲 → LAN_INIT_DONE + 清 PHYRA。
loc_code_t pch_reset(phy_ctx& /*ctx*/)
{
    return SRC_LOC();
}

/// H2b 实现：82577 copper setup（ASSERT_CRS_ON_TX/DOWNSHIFT、MDIX、KMRN）。
loc_code_t pch_copper_setup(phy_ctx& /*ctx*/)
{
    return SRC_LOC();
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
