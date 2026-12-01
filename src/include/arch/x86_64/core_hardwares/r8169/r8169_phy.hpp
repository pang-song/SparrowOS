#pragma once
/**
 * r8169_phy.hpp — Realtek RTL8168 内置 PHY 的地址空间与 MII 契约（硬件契约）
 *
 * 定位
 * ----
 *   r8169_abi 的 PHY 地址空间层。叶子头只 include <stdint.h>。
 *   寄存器**窗口编码**（PHYAR / GPHY_OCP / OCPDR / OCPAR）在
 *   r8169_csr_bits.hpp；本文件只给 MII 寄存器号、MII 位、OCP 地址换算。
 *
 * 来源
 * ----
 *   · Linux 7.3.5 `r8169_main.c`：
 *       `OCP_STD_PHY_BASE`（L81 = 0xa400）；
 *       `r8168g_mdio_write/read()`（L1249/L1265，分页 PHY 地址换算）；
 *       `mac_mcu_write/read()`（L1276/L1285，MAC OCP 地址换算）；
 *       `r8169_mdio_write/read()`（L1291，老 PHYAR 通道）；
 *   · Linux 7.3.5 `include/uapi/linux/mii.h`：MII 寄存器号与 BMCR/BMSR/
 *     ADVERTISE/LPA/CTRL1000/STAT1000 位（cline 22 标准）。
 *
 * 两条访问通道，别混
 * ----------------
 *   1. **GPHY_OCP（0xb8）**：8168G/H 及以后的分页 PHY 通道。
 *        标准 MII 寄存器：addr = OCP_STD_PHY_BASE + reg * 2
 *        分页 PHY 寄存器：先写 0x1f 建立页基址 page（raw 值，如 0x0a42），
 *          addr = (page << 4) + (reg - 0x10) * 2
 *      写 0x1f 不落到硬件，只改软件页状态（Linux 行为，必须照做：
 *      否则把页选择器当成真实寄存器写出去）。
 *   2. **OCPDR（0xb0）/ OCPAR（0xb4）**：MAC MCU 通道，用于厂商固件里的
 *      MAC 段。addr = (page << 4) + reg（**不减 0x10、不乘 2**）。
 *      OCPDR 单次写完成，无 FLAG 轮询；OCPAR 带 FLAG。
 *
 * 真机教训（2026-11-04，日志与报告在 real_mechain_test）
 * ---------------------------------------------------
 *   · 8168H（XID 0x541 / VER_46）的 PHY 必须走 GPHY_OCP，**不能**照抄老
 *     8169 的 PHYAR(0x60) 配方；
 *   · 不能靠 page 值猜通道：固件第一条 MAC 侧访问的 page 是 0xf80，不是
 *     0xfc2；通道只能由固件 opcode `PHY_MDIO_CHG` 显式给出
 *     （见 r8169_firmware.hpp）；
 *   · 链路未起时 MAC 会攥住 TX 描述符不放 —— PHY bring-up 不是可选项。
 */
#include <stdint.h>

namespace r8169_abi {
namespace phy {

// ════════════════════════════════════════════════════════════════
// MII 寄存器号（clause 22，include/uapi/linux/mii.h）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t MII_BMCR        = 0x00; // Basic Mode Control
inline constexpr uint32_t MII_BMSR        = 0x01; // Basic Mode Status
inline constexpr uint32_t MII_PHYSID1     = 0x02; // PHY Identifier 1
inline constexpr uint32_t MII_PHYSID2     = 0x03; // PHY Identifier 2
inline constexpr uint32_t MII_ADVERTISE   = 0x04; // Auto-Negotiation Advertisement
inline constexpr uint32_t MII_LPA         = 0x05; // Link Partner Ability
inline constexpr uint32_t MII_EXPANSION   = 0x06; // Auto-Neg Expansion
inline constexpr uint32_t MII_CTRL1000    = 0x09; // 1000BASE-T Control
inline constexpr uint32_t MII_STAT1000    = 0x0a; // 1000BASE-T Status
inline constexpr uint32_t MII_ESTATUS     = 0x0f; // Extended Status
inline constexpr uint32_t MII_PAGE_SELECT = 0x1f; // 页选择器（写它只改软件页状态）

// ════════════════════════════════════════════════════════════════
// BMCR（MII_BMCR）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t BMCR_RESV      = 0x003f;
inline constexpr uint16_t BMCR_SPEED1000 = 0x0040;
inline constexpr uint16_t BMCR_CTST      = 0x0080;
inline constexpr uint16_t BMCR_FULLDPLX  = 0x0100;
inline constexpr uint16_t BMCR_ANRESTART = 0x0200;
inline constexpr uint16_t BMCR_ISOLATE   = 0x0400;
inline constexpr uint16_t BMCR_PDOWN     = 0x0800;
inline constexpr uint16_t BMCR_ANENABLE  = 0x1000;
inline constexpr uint16_t BMCR_SPEED100  = 0x2000;
inline constexpr uint16_t BMCR_LOOPBACK  = 0x4000;
inline constexpr uint16_t BMCR_RESET     = 0x8000;
inline constexpr uint16_t BMCR_SPEED10   = 0x0000;

// ════════════════════════════════════════════════════════════════
// BMSR（MII_BMSR）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t BMSR_ERCAP      = 0x0001;
inline constexpr uint16_t BMSR_JCD        = 0x0002;
inline constexpr uint16_t BMSR_LSTATUS    = 0x0004; // 链路 up
inline constexpr uint16_t BMSR_ANEGCAPABLE = 0x0008;
inline constexpr uint16_t BMSR_RFAULT     = 0x0010;
inline constexpr uint16_t BMSR_ANEGCOMPLETE = 0x0020; // 自协商完成
inline constexpr uint16_t BMSR_ESTATEN    = 0x0100;
inline constexpr uint16_t BMSR_10HALF     = 0x0800;
inline constexpr uint16_t BMSR_10FULL     = 0x1000;
inline constexpr uint16_t BMSR_100HALF    = 0x2000;
inline constexpr uint16_t BMSR_100FULL    = 0x4000;
inline constexpr uint16_t BMSR_100BASE4   = 0x8000;

// ════════════════════════════════════════════════════════════════
// ADVERTISE（MII_ADVERTISE）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t ADVERTISE_CSMA       = 0x0001;
inline constexpr uint16_t ADVERTISE_10HALF     = 0x0020;
inline constexpr uint16_t ADVERTISE_10FULL     = 0x0040;
inline constexpr uint16_t ADVERTISE_100HALF    = 0x0080;
inline constexpr uint16_t ADVERTISE_100FULL    = 0x0100;
inline constexpr uint16_t ADVERTISE_100BASE4   = 0x0200;
inline constexpr uint16_t ADVERTISE_PAUSE_CAP  = 0x0400;
inline constexpr uint16_t ADVERTISE_PAUSE_ASYM = 0x0800;
inline constexpr uint16_t ADVERTISE_RFAULT     = 0x2000;
inline constexpr uint16_t ADVERTISE_LPACK      = 0x4000;
inline constexpr uint16_t ADVERTISE_NPAGE      = 0x8000;
inline constexpr uint16_t ADVERTISE_FULL       =
    (ADVERTISE_100FULL | ADVERTISE_10FULL | ADVERTISE_CSMA);
inline constexpr uint16_t ADVERTISE_ALL        =
    (ADVERTISE_10HALF | ADVERTISE_10FULL | ADVERTISE_100HALF | ADVERTISE_100FULL);

// ════════════════════════════════════════════════════════════════
// LPA（MII_LPA）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t LPA_10HALF     = 0x0020;
inline constexpr uint16_t LPA_10FULL     = 0x0040;
inline constexpr uint16_t LPA_100HALF    = 0x0080;
inline constexpr uint16_t LPA_100FULL    = 0x0100;
inline constexpr uint16_t LPA_100BASE4   = 0x0200;
inline constexpr uint16_t LPA_PAUSE_CAP  = 0x0400;
inline constexpr uint16_t LPA_PAUSE_ASYM = 0x0800;
inline constexpr uint16_t LPA_RFAULT     = 0x2000;
inline constexpr uint16_t LPA_LPACK      = 0x4000;
inline constexpr uint16_t LPA_NPAGE      = 0x8000;
inline constexpr uint16_t LPA_DUPLEX     = (LPA_10FULL | LPA_100FULL);
inline constexpr uint16_t LPA_100        = (LPA_100FULL | LPA_100HALF | LPA_100BASE4);

// ════════════════════════════════════════════════════════════════
// CTRL1000 / STAT1000
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t ADVERTISE_1000FULL = 0x0200;
inline constexpr uint16_t ADVERTISE_1000HALF = 0x0100;
inline constexpr uint16_t LPA_1000FULL       = 0x0800;
inline constexpr uint16_t LPA_1000HALF       = 0x0400;

// ESTATUS 位
inline constexpr uint16_t ESTATUS_1000_TFULL = 0x2000;
inline constexpr uint16_t ESTATUS_1000_THALF = 0x1000;

// ════════════════════════════════════════════════════════════════
// OCP 地址空间
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t OCP_STD_PHY_BASE = 0xa400; // 标准 MII 的第 0 号寄存器基址

/// 标准 MII 寄存器（0x00..0x1f）的 OCP 地址。
constexpr uint32_t std_mii_addr(uint32_t reg)
{
    return OCP_STD_PHY_BASE + reg * 2u;
}

/// 分页 PHY 寄存器（0x10..0x1f）的 OCP 地址。
/// @param page  写进 MII_PAGE_SELECT(0x1f) 的**原始值**（如 0x0a42）
/// @param reg   页内寄存器号（0x10..0x1f）
constexpr uint32_t paged_phy_addr(uint32_t page, uint32_t reg)
{
    return (page << 4) + (reg - 0x10u) * 2u;
}

/// MAC MCU 寄存器（任意 reg）的 OCP 地址（OCPDR/OCPAR 通道）。
/// 与分页 PHY 的差别：不减 0x10、不乘 2。
constexpr uint32_t mac_mcu_addr(uint32_t page, uint32_t reg)
{
    return (page << 4) + reg;
}

/// 写 MII_PAGE_SELECT 时的页基址换算（value==0 回标准空间）。
constexpr uint32_t page_base_from_select(uint32_t value)
{
    return value ? (value << 4) : OCP_STD_PHY_BASE;
}

// ── 软复位预算（Linux genphy_soft_reset 的经验值，不是硅片承诺）──────
inline constexpr uint32_t soft_reset_poll_count       = 12;
inline constexpr uint32_t soft_reset_poll_interval_ms = 50;

// ════════════════════════════════════════════════════════════════
// 编译期钉死
// ════════════════════════════════════════════════════════════════
static_assert(OCP_STD_PHY_BASE == 0xa400u, "OCP_STD_PHY_BASE");
static_assert(std_mii_addr(MII_BMCR) == 0xa400u, "std MII BMCR");
static_assert(std_mii_addr(MII_PHYSID2) == 0xa406u, "std MII PHYSID2");
static_assert(paged_phy_addr(0x0a42u, 0x10u) == 0xa420u, "paged addr start");
static_assert(paged_phy_addr(0x0a42u, 0x1fu) == 0xa43eu, "paged addr end");
static_assert(mac_mcu_addr(0x0f80u, 0x10u) == 0xf810u, "mac mcu addr");
static_assert(BMCR_RESET == 0x8000u, "BMCR_RESET");
static_assert(BMSR_LSTATUS == 0x0004u, "BMSR_LSTATUS");
static_assert((ADVERTISE_ALL | ADVERTISE_PAUSE_CAP) == 0x05e0u, "常用通告");

} // namespace phy
} // namespace r8169_abi
