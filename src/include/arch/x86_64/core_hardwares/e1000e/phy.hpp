#pragma once
/**
 * phy.hpp — Intel e1000e PHY 地址空间（硬件契约）
 *
 * 来源：Linux 7.3.5
 *   · `phy.h`      PHY 页/寄存器编码、BM/HV/KMRN/IFE/IGP 常量；
 *   · `defines.h`  PHY ID 表、M88E1000/BME1000/GG82563 寄存器与位、自协商
 *                  advertisement；
 *   · `ich8lan.h`  IGP3 / BM 唤醒页 / HV / I217 / I82579 EMI/EEE/LPI / ULP；
 *   · `80003es2lan.h` GG82563 与 KMRN 值；
 *   · `82571.h`    1000BASE-T / idle-error 统计寄存器。
 *
 * 为什么 PHY 单独一层：
 *   PHY 寄存器不占 BAR0 偏移，全部经 `MDIC`（或 `KMRNCTRLSTA`）间接窗口访问；
 *   寻址是「页 + 寄存器」两段编码，且同一“页内偏移”在不同 PHY 家族语义不同。
 *   把这些和 CSR 混在一起，会让下一个人误以为可以 `BAR0 + offset` 直接读。
 *
 * 分层：
 *   phy::addr      页/寄存器编码与上限（PHY_REG / BM_PHY_REG / GG82563_REG）
 *   phy::id        PHY ID 表
 *   phy::adv       自协商 advertisement 位
 *   phy::m88 / igp / igp3 / ife / bm / bm_wuc / hv / i82577 / i82578 /
 *   phy::i82579 / i217 / emi / eee / kmrn / gg82563 / bme1000 / stats / smb / ulp
 *
 * 边界：
 *   · 这里只放“寄存器编号、页号、位与字段编码”，不放 PHY 初始化脚本
 *     （那是驱动行为，见 Linux phy.c / ich8lan.c）；
 *   · 页编码函数参数是裸整数，不做位宽检查——越界是调用方的硬件访问错误，
 *     不是 ABI 能拦的；
 *   · MDIC 寄存器本身的字段（REG_MASK/PHY_SHIFT/OP_*）在 bits::mdic。
 */
#include "abi/base_types.h"

namespace e1000e_abi {
namespace phy {

// ════════════════════════════════════════════════════════════════
// 地址编码与上限（phy.h / ich8lan.h / defines.h）
// ════════════════════════════════════════════════════════════════
namespace addr {
inline constexpr u32 PAGE_SHIFT           = 5;          // PHY_PAGE_SHIFT / IGP_PAGE_SHIFT
inline constexpr u32 MAX_REG_ADDRESS      = 0x1F;       // MAX_PHY_REG_ADDRESS（5 位地址）
inline constexpr u32 MAX_MULTI_PAGE_REG   = 0xF;        // MAX_PHY_MULTI_PAGE_REG
inline constexpr u32 REG_MASK             = 0x1F;       // PHY_REG_MASK
inline constexpr u32 REVISION_MASK        = 0xFFFFFFF0; // PHY_REVISION_MASK
inline constexpr u32 MAX_PHY_ADDR         = 8;          // E1000_MAX_PHY_ADDR
inline constexpr u32 UPPER_SHIFT          = 21;         // PHY_UPPER_SHIFT
inline constexpr u32 BM_PHY_PAGE_SELECT   = 22;         // BM_PHY_PAGE_SELECT
inline constexpr u32 BM_PORT_CTRL_PAGE    = 769;        // BM_PORT_CTRL_PAGE
inline constexpr u32 BM_WUC_PAGE          = 800;        // BM_WUC_PAGE
inline constexpr u32 HV_INTC_FC_PAGE_START = 768;       // HV_INTC_FC_PAGE_START

// PHY_REG(page, reg)：page 左移 5 位与 5 位寄存器号拼成一个偏移。
// 同一编码也用于 GG82563（GG82563_REG）。
inline constexpr u32 phy_reg(u32 page, u32 reg)
{
    return (page << PAGE_SHIFT) | (reg & MAX_REG_ADDRESS);
}

inline constexpr u32 gg82563_reg(u32 page, u32 reg)
{
    return (page << 5) | (reg & MAX_REG_ADDRESS); // GG82563_REG / GG82563_PAGE_SHIFT = 5
}

// BM_PHY_REG(page, reg)：低 5 位寄存器号，页号在 bits 5..，高 5 位（寄存器
// 25..31）搬进 bits 21..。用于 BM/HV PHY 的多页访问。
inline constexpr u32 bm_phy_reg(u32 page, u32 reg)
{
    return (reg & MAX_REG_ADDRESS) |
           ((page & 0xFFFFu) << PAGE_SHIFT) |
           ((reg & ~MAX_REG_ADDRESS) << (UPPER_SHIFT - PAGE_SHIFT));
}

// 两个解码器（BM_PHY_REG_PAGE / BM_PHY_REG_NUM）。
inline constexpr u32 bm_phy_reg_page(u32 offset)
{
    return (offset >> PAGE_SHIFT) & 0xFFFFu;
}
inline constexpr u32 bm_phy_reg_num(u32 offset)
{
    return (offset & MAX_REG_ADDRESS) |
           ((offset >> (UPPER_SHIFT - PAGE_SHIFT)) & ~MAX_REG_ADDRESS);
}
} // namespace addr

// ════════════════════════════════════════════════════════════════
// PHY ID（defines.h）
// ════════════════════════════════════════════════════════════════
namespace id {
inline constexpr u32 M88E1000_E   = 0x01410C50; // M88E1000_E_PHY_ID
inline constexpr u32 M88E1000_I   = 0x01410C30; // M88E1000_I_PHY_ID
inline constexpr u32 M88E1011_I   = 0x01410C20; // M88E1011_I_PHY_ID
inline constexpr u32 IGP01E1000_I = 0x02A80380; // IGP01E1000_I_PHY_ID
inline constexpr u32 M88E1111_I   = 0x01410CC0; // M88E1111_I_PHY_ID
inline constexpr u32 GG82563_E    = 0x01410CA0; // GG82563_E_PHY_ID
inline constexpr u32 IGP03E1000_E = 0x02A80390; // IGP03E1000_E_PHY_ID
inline constexpr u32 IFE_E        = 0x02A80330; // IFE_E_PHY_ID
inline constexpr u32 IFE_PLUS_E   = 0x02A80320; // IFE_PLUS_E_PHY_ID
inline constexpr u32 IFE_C_E      = 0x02A80310; // IFE_C_E_PHY_ID
inline constexpr u32 BME1000_E    = 0x01410CB0; // BME1000_E_PHY_ID
inline constexpr u32 BME1000_E_R2 = 0x01410CB1; // BME1000_E_PHY_ID_R2
inline constexpr u32 I82577_E     = 0x01540050; // I82577_E_PHY_ID
inline constexpr u32 I82578_E     = 0x004DD040; // I82578_E_PHY_ID
inline constexpr u32 I82579_E     = 0x01540090; // I82579_E_PHY_ID
inline constexpr u32 I217_E       = 0x015400A0; // I217_E_PHY_ID
} // namespace id

// ════════════════════════════════════════════════════════════════
// 自协商 advertisement（defines.h）
// ════════════════════════════════════════════════════════════════
namespace adv {
inline constexpr u16 ADVERTISE_10_HALF   = 0x0001; // ADVERTISE_10_HALF
inline constexpr u16 ADVERTISE_10_FULL   = 0x0002; // ADVERTISE_10_FULL
inline constexpr u16 ADVERTISE_100_HALF  = 0x0004; // ADVERTISE_100_HALF
inline constexpr u16 ADVERTISE_100_FULL  = 0x0008; // ADVERTISE_100_FULL
inline constexpr u16 ADVERTISE_1000_HALF = 0x0010; // ADVERTISE_1000_HALF（未使用）
inline constexpr u16 ADVERTISE_1000_FULL = 0x0020; // ADVERTISE_1000_FULL
inline constexpr u16 ALL_SPEED_DUPLEX = // E1000_ALL_SPEED_DUPLEX
    ADVERTISE_10_HALF | ADVERTISE_10_FULL | ADVERTISE_100_HALF |
    ADVERTISE_100_FULL | ADVERTISE_1000_FULL;
inline constexpr u16 ALL_NOT_GIG = // E1000_ALL_NOT_GIG
    ADVERTISE_10_HALF | ADVERTISE_10_FULL | ADVERTISE_100_HALF | ADVERTISE_100_FULL;
inline constexpr u16 ALL_100_SPEED = ADVERTISE_100_HALF | ADVERTISE_100_FULL; // E1000_ALL_100_SPEED
inline constexpr u16 ALL_10_SPEED  = ADVERTISE_10_HALF | ADVERTISE_10_FULL;   // E1000_ALL_10_SPEED
inline constexpr u16 ALL_HALF_DUPLEX = ADVERTISE_10_HALF | ADVERTISE_100_HALF; // E1000_ALL_HALF_DUPLEX
inline constexpr u16 AUTONEG_ADVERTISE_SPEED_DEFAULT = ALL_SPEED_DUPLEX; // AUTONEG_ADVERTISE_SPEED_DEFAULT
} // namespace adv

// ════════════════════════════════════════════════════════════════
// clause 22 MII 寄存器号与寄存器位（Linux mii.h）
// ════════════════════════════════════════════════════════════════
// 与上面的 `adv::` 区分：`adv::` 是 e1000e `defines.h` 的**能力掩码**位，
// 写进 `autoneg_advertised` 变量；下面 `mii::ADVERTISE_*` 才是真正写进
// `MII_ADVERTISE` 寄存器的位。PCH 82577 copper 路径用这一组。
namespace mii {
inline constexpr u32 BMCR       = 0x00; // MII_BMCR
inline constexpr u32 BMSR       = 0x01; // MII_BMSR
inline constexpr u32 ADVERTISE  = 0x04; // MII_ADVERTISE
inline constexpr u32 CTRL1000   = 0x09; // MII_CTRL1000
// MII_BMCR
inline constexpr u16 BMCR_ANENABLE  = 0x1000; // BMCR_ANENABLE
inline constexpr u16 BMCR_ANRESTART = 0x0200; // BMCR_ANRESTART
// MII_ADVERTISE（寄存器口径）
inline constexpr u16 ADVERTISE_10HALF    = 0x0020; // ADVERTISE_10HALF
inline constexpr u16 ADVERTISE_10FULL    = 0x0040; // ADVERTISE_10FULL
inline constexpr u16 ADVERTISE_100HALF   = 0x0080; // ADVERTISE_100HALF
inline constexpr u16 ADVERTISE_100FULL   = 0x0100; // ADVERTISE_100FULL
inline constexpr u16 ADVERTISE_PAUSE_CAP = 0x0400; // ADVERTISE_PAUSE_CAP
inline constexpr u16 ADVERTISE_PAUSE_ASYM = 0x0800; // ADVERTISE_PAUSE_ASYM
// MII_CTRL1000
inline constexpr u16 ADVERTISE_1000HALF = 0x0100; // ADVERTISE_1000HALF
inline constexpr u16 ADVERTISE_1000FULL = 0x0200; // ADVERTISE_1000FULL
} // namespace mii

// ════════════════════════════════════════════════════════════════
// M88E1000 家族（defines.h）
// ════════════════════════════════════════════════════════════════
namespace m88 {
// 寄存器
inline constexpr u8 SPEC_CTRL        = 0x10; // M88E1000_PHY_SPEC_CTRL
inline constexpr u8 SPEC_STATUS      = 0x11; // M88E1000_PHY_SPEC_STATUS
inline constexpr u8 EXT_SPEC_CTRL    = 0x14; // M88E1000_EXT_PHY_SPEC_CTRL
inline constexpr u8 PAGE_SELECT      = 0x1D; // M88E1000_PHY_PAGE_SELECT（reg 29）
inline constexpr u8 GEN_CONTROL      = 0x1E; // M88E1000_PHY_GEN_CONTROL（含义随 reg 29）
// PSCR（SPEC_CTRL）
inline constexpr u16 PSCR_POLARITY_REVERSAL = 0x0002; // M88E1000_PSCR_POLARITY_REVERSAL
inline constexpr u16 PSCR_MDI_MANUAL_MODE   = 0x0000; // M88E1000_PSCR_MDI_MANUAL_MODE
inline constexpr u16 PSCR_MDIX_MANUAL_MODE  = 0x0020; // M88E1000_PSCR_MDIX_MANUAL_MODE
inline constexpr u16 PSCR_AUTO_X_1000T      = 0x0040; // M88E1000_PSCR_AUTO_X_1000T
inline constexpr u16 PSCR_AUTO_X_MODE       = 0x0060; // M88E1000_PSCR_AUTO_X_MODE
inline constexpr u16 PSCR_ASSERT_CRS_ON_TX  = 0x0800; // M88E1000_PSCR_ASSERT_CRS_ON_TX
// PSSR（SPEC_STATUS）
inline constexpr u16 PSSR_REV_POLARITY    = 0x0002; // M88E1000_PSSR_REV_POLARITY
inline constexpr u16 PSSR_DOWNSHIFT       = 0x0020; // M88E1000_PSSR_DOWNSHIFT
inline constexpr u16 PSSR_MDIX            = 0x0040; // M88E1000_PSSR_MDIX
inline constexpr u16 PSSR_CABLE_LENGTH    = 0x0380; // M88E1000_PSSR_CABLE_LENGTH
inline constexpr u16 PSSR_SPEED           = 0xC000; // M88E1000_PSSR_SPEED
inline constexpr u16 PSSR_1000MBS         = 0x8000; // M88E1000_PSSR_1000MBS
inline constexpr u8  PSSR_CABLE_LENGTH_SHIFT = 7;   // M88E1000_PSSR_CABLE_LENGTH_SHIFT
// 扩展 PSCR（downshift / TX_CLK）
inline constexpr u16 EPSCR_MASTER_DOWNSHIFT_MASK = 0x0C00; // M88E1000_EPSCR_MASTER_DOWNSHIFT_MASK
inline constexpr u16 EPSCR_MASTER_DOWNSHIFT_1X   = 0x0000; // M88E1000_EPSCR_MASTER_DOWNSHIFT_1X
inline constexpr u16 EPSCR_SLAVE_DOWNSHIFT_MASK  = 0x0300; // M88E1000_EPSCR_SLAVE_DOWNSHIFT_MASK
inline constexpr u16 EPSCR_SLAVE_DOWNSHIFT_1X    = 0x0100; // M88E1000_EPSCR_SLAVE_DOWNSHIFT_1X
inline constexpr u16 EPSCR_TX_CLK_25             = 0x0070; // M88E1000_EPSCR_TX_CLK_25
} // namespace m88

// M88EC018（M88 的变体，downshift 计数）
namespace m88ec018 {
inline constexpr u16 EPSCR_DOWNSHIFT_COUNTER_MASK = 0x0E00; // M88EC018_EPSCR_DOWNSHIFT_COUNTER_MASK
inline constexpr u16 EPSCR_DOWNSHIFT_COUNTER_5X   = 0x0800; // M88EC018_EPSCR_DOWNSHIFT_COUNTER_5X
} // namespace m88ec018

namespace i82578 {
inline constexpr u16 EPSCR_DOWNSHIFT_ENABLE       = 0x0020; // I82578_EPSCR_DOWNSHIFT_ENABLE
inline constexpr u16 EPSCR_DOWNSHIFT_COUNTER_MASK = 0x001C; // I82578_EPSCR_DOWNSHIFT_COUNTER_MASK
} // namespace i82578

namespace bme1000 {
inline constexpr u16 PSCR_ENABLE_DOWNSHIFT = 0x0800; // BME1000_PSCR_ENABLE_DOWNSHIFT
} // namespace bme1000

// ════════════════════════════════════════════════════════════════
// IGP（phy.h）
// ════════════════════════════════════════════════════════════════
namespace igp {
inline constexpr u8 PORT_CONFIG      = 0x10;   // IGP01E1000_PHY_PORT_CONFIG
inline constexpr u8 PORT_STATUS      = 0x11;   // IGP01E1000_PHY_PORT_STATUS
inline constexpr u8 PORT_CTRL        = 0x12;   // IGP01E1000_PHY_PORT_CTRL
inline constexpr u8 LINK_HEALTH      = 0x13;   // IGP01E1000_PHY_LINK_HEALTH
inline constexpr u8 POWER_MGMT       = 0x19;   // IGP02E1000_PHY_POWER_MGMT
inline constexpr u8 PAGE_SELECT      = 0x1F;   // IGP01E1000_PHY_PAGE_SELECT
inline constexpr u16 PCS_INIT_REG    = 0x00B4; // IGP01E1000_PHY_PCS_INIT_REG
inline constexpr u16 POLARITY_MASK   = 0x0078; // IGP01E1000_PHY_POLARITY_MASK
// PSCR / PSCFR
inline constexpr u16 PSCR_AUTO_MDIX        = 0x1000; // IGP01E1000_PSCR_AUTO_MDIX
inline constexpr u16 PSCR_FORCE_MDI_MDIX   = 0x2000; // IGP01E1000_PSCR_FORCE_MDI_MDIX
inline constexpr u16 PSCFR_SMART_SPEED     = 0x0080; // IGP01E1000_PSCFR_SMART_SPEED
inline constexpr u16 PM_SPD                = 0x0001; // IGP02E1000_PM_SPD
inline constexpr u16 PM_D0_LPLU            = 0x0002; // IGP02E1000_PM_D0_LPLU
inline constexpr u16 PM_D3_LPLU            = 0x0004; // IGP02E1000_PM_D3_LPLU
inline constexpr u16 PLHR_SS_DOWNGRADE     = 0x8000; // IGP01E1000_PLHR_SS_DOWNGRADE
// PSSR
inline constexpr u16 PSSR_POLARITY_REVERSED = 0x0002; // IGP01E1000_PSSR_POLARITY_REVERSED
inline constexpr u16 PSSR_MDIX              = 0x0800; // IGP01E1000_PSSR_MDIX
inline constexpr u16 PSSR_SPEED_MASK        = 0xC000; // IGP01E1000_PSSR_SPEED_MASK
inline constexpr u16 PSSR_SPEED_1000MBPS    = 0xC000; // IGP01E1000_PSSR_SPEED_1000MBPS
} // namespace igp

namespace igp2 {
inline constexpr u8  PHY_CHANNEL_NUM   = 4;      // IGP02E1000_PHY_CHANNEL_NUM
inline constexpr u16 PHY_AGC_A         = 0x11B1; // IGP02E1000_PHY_AGC_A
inline constexpr u16 PHY_AGC_B         = 0x12B1; // IGP02E1000_PHY_AGC_B
inline constexpr u16 PHY_AGC_C         = 0x14B1; // IGP02E1000_PHY_AGC_C
inline constexpr u16 PHY_AGC_D         = 0x18B1; // IGP02E1000_PHY_AGC_D
inline constexpr u8  AGC_LENGTH_SHIFT  = 9;      // IGP02E1000_AGC_LENGTH_SHIFT
inline constexpr u16 AGC_LENGTH_MASK   = 0x7F;   // IGP02E1000_AGC_LENGTH_MASK
inline constexpr u8  AGC_RANGE         = 15;     // IGP02E1000_AGC_RANGE
} // namespace igp2

// ════════════════════════════════════════════════════════════════
// IGP3（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace igp3 {
inline constexpr u32 KMRN_DIAG = addr::phy_reg(770, 19); // IGP3_KMRN_DIAG
inline constexpr u32 VR_CTRL   = addr::phy_reg(776, 18); // IGP3_VR_CTRL
inline constexpr u16 KMRN_DIAG_PCS_LOCK_LOSS = 0x0002;   // IGP3_KMRN_DIAG_PCS_LOCK_LOSS
inline constexpr u16 VR_CTRL_DEV_POWERDOWN_MODE_MASK = 0x0300; // IGP3_VR_CTRL_DEV_POWERDOWN_MODE_MASK
inline constexpr u16 VR_CTRL_MODE_SHUTDOWN = 0x0200;     // IGP3_VR_CTRL_MODE_SHUTDOWN
} // namespace igp3

// ════════════════════════════════════════════════════════════════
// IFE（phy.h）
// ════════════════════════════════════════════════════════════════
namespace ife {
inline constexpr u8 EXTENDED_STATUS_CONTROL = 0x10; // IFE_PHY_EXTENDED_STATUS_CONTROL
inline constexpr u8 SPECIAL_CONTROL         = 0x11; // IFE_PHY_SPECIAL_CONTROL
inline constexpr u8 SPECIAL_CONTROL_LED     = 0x1B; // IFE_PHY_SPECIAL_CONTROL_LED
inline constexpr u8 MDIX_CONTROL            = 0x1C; // IFE_PHY_MDIX_CONTROL
inline constexpr u16 PESC_POLARITY_REVERSED = 0x0100; // IFE_PESC_POLARITY_REVERSED
inline constexpr u16 PSC_AUTO_POLARITY_DISABLE = 0x0010; // IFE_PSC_AUTO_POLARITY_DISABLE
inline constexpr u16 PSC_FORCE_POLARITY     = 0x0020; // IFE_PSC_FORCE_POLARITY
inline constexpr u16 PSCL_PROBE_MODE        = 0x0020; // IFE_PSCL_PROBE_MODE
inline constexpr u16 PSCL_PROBE_LEDS_OFF    = 0x0006; // IFE_PSCL_PROBE_LEDS_OFF
inline constexpr u16 PSCL_PROBE_LEDS_ON     = 0x0007; // IFE_PSCL_PROBE_LEDS_ON
inline constexpr u16 PMC_MDIX_STATUS        = 0x0020; // IFE_PMC_MDIX_STATUS
inline constexpr u16 PMC_FORCE_MDIX         = 0x0040; // IFE_PMC_FORCE_MDIX
inline constexpr u16 PMC_AUTO_MDIX          = 0x0080; // IFE_PMC_AUTO_MDIX
} // namespace ife

// ════════════════════════════════════════════════════════════════
// BM（Copper Specific，phy.h）
// ════════════════════════════════════════════════════════════════
namespace bm {
inline constexpr u8 CS_CTRL1  = 16; // BM_CS_CTRL1
inline constexpr u8 CS_STATUS = 17; // BM_CS_STATUS
inline constexpr u16 CS_STATUS_LINK_UP  = 0x0400; // BM_CS_STATUS_LINK_UP
inline constexpr u16 CS_STATUS_RESOLVED = 0x0800; // BM_CS_STATUS_RESOLVED
inline constexpr u16 CS_STATUS_SPEED_MASK = 0xC000; // BM_CS_STATUS_SPEED_MASK
inline constexpr u16 CS_STATUS_SPEED_1000 = 0x8000; // BM_CS_STATUS_SPEED_1000
} // namespace bm

// BM/HV 唤醒页（ich8lan.h）
namespace bm_wuc {
inline constexpr u32 PORT_GEN_CFG = addr::phy_reg(addr::BM_PORT_CTRL_PAGE, 17); // BM_PORT_GEN_CFG
inline constexpr u32 RCTL = addr::phy_reg(addr::BM_WUC_PAGE, 0); // BM_RCTL
inline constexpr u32 WUC  = addr::phy_reg(addr::BM_WUC_PAGE, 1); // BM_WUC
inline constexpr u32 WUFC = addr::phy_reg(addr::BM_WUC_PAGE, 2); // BM_WUFC
inline constexpr u32 WUS  = addr::phy_reg(addr::BM_WUC_PAGE, 3); // BM_WUS
// 每个 RAR：L/M/H/CTRL 四个寄存器，i 从 0 起
inline constexpr u32 RAR_L(u32 i) { return addr::bm_phy_reg(addr::BM_WUC_PAGE, 16 + (i << 2)); }
inline constexpr u32 RAR_M(u32 i) { return addr::bm_phy_reg(addr::BM_WUC_PAGE, 17 + (i << 2)); }
inline constexpr u32 RAR_H(u32 i) { return addr::bm_phy_reg(addr::BM_WUC_PAGE, 18 + (i << 2)); }
inline constexpr u32 RAR_CTRL(u32 i) { return addr::bm_phy_reg(addr::BM_WUC_PAGE, 19 + (i << 2)); }
inline constexpr u32 MTA(u32 i) { return addr::bm_phy_reg(addr::BM_WUC_PAGE, 128 + (i << 1)); }
// RCTL 位
inline constexpr u16 RCTL_UPE     = 0x0001; // BM_RCTL_UPE
inline constexpr u16 RCTL_MPE     = 0x0002; // BM_RCTL_MPE
inline constexpr u8  RCTL_MO_SHIFT = 3;     // BM_RCTL_MO_SHIFT
inline constexpr u16 RCTL_MO_MASK = (3 << 3); // BM_RCTL_MO_MASK
inline constexpr u16 RCTL_BAM     = 0x0020; // BM_RCTL_BAM
inline constexpr u16 RCTL_PMCF    = 0x0040; // BM_RCTL_PMCF
inline constexpr u16 RCTL_RFCE    = 0x0080; // BM_RCTL_RFCE
// 唤醒访问窗口 opcode
inline constexpr u8 WUC_ADDRESS_OPCODE = 0x11; // BM_WUC_ADDRESS_OPCODE
inline constexpr u8 WUC_DATA_OPCODE    = 0x12; // BM_WUC_DATA_OPCODE
inline constexpr u32 WUC_ENABLE_PAGE = addr::BM_PORT_CTRL_PAGE; // BM_WUC_ENABLE_PAGE
inline constexpr u8 WUC_ENABLE_REG     = 17;   // BM_WUC_ENABLE_REG
inline constexpr u16 WUC_ENABLE_BIT    = (1 << 2); // BM_WUC_ENABLE_BIT
inline constexpr u16 WUC_HOST_WU_BIT   = (1 << 4); // BM_WUC_HOST_WU_BIT
inline constexpr u16 WUC_ME_WU_BIT     = (1 << 5); // BM_WUC_ME_WU_BIT
} // namespace bm_wuc

// ════════════════════════════════════════════════════════════════
// HV（82577/82578/82579 及 PCH 内部 PHY，phy.h + ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace hv {
inline constexpr u8 ADDR_REG_I82578 = 29; // I82578_ADDR_REG
inline constexpr u8 ADDR_REG_I82577 = 16; // I82577_ADDR_REG
// HV 页对应的 MDIO 地址（Linux phy.c:3020 `e1000_get_phy_addr_for_hv_page`）：
//   page 0 / IEEE 寄存器（含 BMCR/BMSR/PHYID）→ 2；
//   page >= HV_INTC_FC_PAGE_START(768) → 1。
inline constexpr u16 MDIO_ADDR_PAGE0 = 2;
inline constexpr u16 MDIO_ADDR_HV    = 1;
inline constexpr u8 CFG_REG_I82577  = 22; // I82577_CFG_REG
inline constexpr u16 CFG_ASSERT_CRS_ON_TX_I82577 = (1 << 15); // I82577_CFG_ASSERT_CRS_ON_TX
inline constexpr u16 CFG_ENABLE_DOWNSHIFT_I82577 = (3u << 10); // I82577_CFG_ENABLE_DOWNSHIFT
inline constexpr u8 CTRL_REG_I82577 = 23; // I82577_CTRL_REG
inline constexpr u8 M_STATUS = 26;        // HV_M_STATUS
inline constexpr u16 M_STATUS_AUTONEG_COMPLETE = 0x1000; // HV_M_STATUS_AUTONEG_COMPLETE
inline constexpr u16 M_STATUS_SPEED_MASK = 0x0300;      // HV_M_STATUS_SPEED_MASK
inline constexpr u16 M_STATUS_SPEED_1000 = 0x0200;      // HV_M_STATUS_SPEED_1000
inline constexpr u16 M_STATUS_SPEED_100  = 0x0100;      // HV_M_STATUS_SPEED_100
inline constexpr u16 M_STATUS_LINK_UP    = 0x0040;      // HV_M_STATUS_LINK_UP
inline constexpr u32 LED_CONFIG      = addr::phy_reg(768, 30); // HV_LED_CONFIG
inline constexpr u32 MUX_DATA_CTRL   = addr::phy_reg(776, 16); // HV_MUX_DATA_CTRL
inline constexpr u16 MUX_DATA_CTRL_GEN_TO_MAC   = 0x0400; // HV_MUX_DATA_CTRL_GEN_TO_MAC
inline constexpr u16 MUX_DATA_CTRL_FORCE_SPEED  = 0x0004; // HV_MUX_DATA_CTRL_FORCE_SPEED
inline constexpr u16 STATS_PAGE      = 778; // HV_STATS_PAGE
// 半双工冲突/延迟计数（HV_STATS_PAGE 内）
inline constexpr u32 SCC_UPPER    = addr::phy_reg(STATS_PAGE, 16); // HV_SCC_UPPER
inline constexpr u32 SCC_LOWER    = addr::phy_reg(STATS_PAGE, 17); // HV_SCC_LOWER
inline constexpr u32 ECOL_UPPER   = addr::phy_reg(STATS_PAGE, 18); // HV_ECOL_UPPER
inline constexpr u32 ECOL_LOWER   = addr::phy_reg(STATS_PAGE, 19); // HV_ECOL_LOWER
inline constexpr u32 MCC_UPPER    = addr::phy_reg(STATS_PAGE, 20); // HV_MCC_UPPER
inline constexpr u32 MCC_LOWER    = addr::phy_reg(STATS_PAGE, 21); // HV_MCC_LOWER
inline constexpr u32 LATECOL_UPPER = addr::phy_reg(STATS_PAGE, 23); // HV_LATECOL_UPPER
inline constexpr u32 LATECOL_LOWER = addr::phy_reg(STATS_PAGE, 24); // HV_LATECOL_LOWER
inline constexpr u32 COLC_UPPER   = addr::phy_reg(STATS_PAGE, 25); // HV_COLC_UPPER
inline constexpr u32 COLC_LOWER   = addr::phy_reg(STATS_PAGE, 26); // HV_COLC_LOWER
inline constexpr u32 DC_UPPER     = addr::phy_reg(STATS_PAGE, 27); // HV_DC_UPPER
inline constexpr u32 DC_LOWER     = addr::phy_reg(STATS_PAGE, 28); // HV_DC_LOWER
inline constexpr u32 TNCRS_UPPER  = addr::phy_reg(STATS_PAGE, 29); // HV_TNCRS_UPPER
inline constexpr u32 TNCRS_LOWER  = addr::phy_reg(STATS_PAGE, 30); // HV_TNCRS_LOWER
// OEM Bits / KMRN 模式 / PM（768/769/770 页）
inline constexpr u32 OEM_BITS     = addr::phy_reg(768, 25); // HV_OEM_BITS
inline constexpr u16 OEM_BITS_LPLU        = 0x0004; // HV_OEM_BITS_LPLU
inline constexpr u16 OEM_BITS_GBE_DIS     = 0x0040; // HV_OEM_BITS_GBE_DIS
inline constexpr u16 OEM_BITS_RESTART_AN  = 0x0400; // HV_OEM_BITS_RESTART_AN
inline constexpr u32 KMRN_MODE_CTRL = addr::phy_reg(769, 16); // HV_KMRN_MODE_CTRL
inline constexpr u16 KMRN_MDIO_SLOW = 0x0400; // HV_KMRN_MDIO_SLOW
inline constexpr u32 KMRN_FIFO_CTRLSTA = addr::phy_reg(770, 16); // HV_KMRN_FIFO_CTRLSTA
inline constexpr u16 KMRN_FIFO_CTRLSTA_PREAMBLE_MASK  = 0x7000; // HV_KMRN_FIFO_CTRLSTA_PREAMBLE_MASK
inline constexpr u8  KMRN_FIFO_CTRLSTA_PREAMBLE_SHIFT = 12;     // HV_KMRN_FIFO_CTRLSTA_PREAMBLE_SHIFT
inline constexpr u32 PM_CTRL      = addr::phy_reg(770, 17); // HV_PM_CTRL
inline constexpr u16 PM_CTRL_K1_CLK_REQ = 0x0200; // HV_PM_CTRL_K1_CLK_REQ
inline constexpr u16 PM_CTRL_K1_ENABLE  = 0x4000; // HV_PM_CTRL_K1_ENABLE
inline constexpr u16 PM_CTRL_GIGA_K1_DISABLE = 0x2000; // bit13: 1G 不进 K1
} // namespace hv

// ════════════════════════════════════════════════════════════════
// 巨帧 workaround（H4；Linux `e1000_lv_jumbo_workaround_ich8lan`,
// ich8lan.c:2705，只取对 TX 生效的部分）
// ════════════════════════════════════════════════════════════════
// 这些寄存器没有公开的 datasheet 名字，Linux 也是直接写 PHY_REG(page, reg)。
// 这里按用途命名，值原样照抄 Linux（enable=true 分支）。
// 参考提交：493004d "e1000e: Fix CRC errors with jumbo traffic"
// （0x1A → 0x1F：加大 Tx FIFO 读写指针间隙）。
namespace jumbo {
/// 临时关闭 PHY Rx 路径，避免 workaround 写入过程中 Rx 侧读到半更新状态。
inline constexpr u32 RX_PATH_CTRL    = addr::phy_reg(769, 20);
inline constexpr u16 RX_PATH_DISABLE = 0x4000; // BIT(14)
/// CV_SMB_CTRL（769.23）：jumbo workaround 里 bits 11:5 = 0x37
/// （Linux 没给字段名，注释只说明出处）。
inline constexpr u32 CV_SMB_CFG       = addr::phy_reg(769, 23);
inline constexpr u16 CV_SMB_CFG_MASK  = 0x0FE0; // 0x7F << 5
inline constexpr u16 CV_SMB_CFG_VALUE = 0x06E0; // 0x37 << 5
/// KMRN 模式（769.16，hv::KMRN_MODE_CTRL）：清 BIT(13)。
inline constexpr u16 KMRN_MODE_BIT13 = 0x2000;
/// Tx FIFO 读写指针间隙（776.20）：bits 11:2 = 0x1F。
inline constexpr u32 TX_FIFO_PTR_GAP    = addr::phy_reg(776, 20);
inline constexpr u16 TX_PTR_GAP_MASK    = 0x0FFC; // 0x3FF << 2
inline constexpr u16 TX_PTR_GAP_VALUE   = 0x007C; // 0x1F << 2
/// PHY 侧巨帧配置（776.23）固定值 0xF100。
inline constexpr u32 TX_CFG          = addr::phy_reg(776, 23);
inline constexpr u16 TX_CFG_VALUE    = 0xF100;
/// HV_PM_CTRL（770.17）置 BIT(10)。
inline constexpr u16 PM_CTRL_BIT10    = 0x0400;
} // namespace jumbo

// I82577 专用寄存器（phy.h）
namespace i82577 {
inline constexpr u8 PHY_CTRL_2     = 18; // I82577_PHY_CTRL_2
inline constexpr u8 PHY_LBK_CTRL   = 19; // I82577_PHY_LBK_CTRL
inline constexpr u8 PHY_STATUS_2   = 26; // I82577_PHY_STATUS_2
inline constexpr u8 PHY_DIAG_STATUS = 31; // I82577_PHY_DIAG_STATUS
inline constexpr u16 STATUS2_REV_POLARITY   = 0x0400; // I82577_PHY_STATUS2_REV_POLARITY
inline constexpr u16 STATUS2_MDIX           = 0x0800; // I82577_PHY_STATUS2_MDIX
inline constexpr u16 STATUS2_SPEED_MASK     = 0x0300; // I82577_PHY_STATUS2_SPEED_MASK
inline constexpr u16 STATUS2_SPEED_1000MBPS = 0x0200; // I82577_PHY_STATUS2_SPEED_1000MBPS
inline constexpr u16 CTRL2_MANUAL_MDIX      = 0x0200; // I82577_PHY_CTRL2_MANUAL_MDIX
inline constexpr u16 CTRL2_AUTO_MDI_MDIX    = 0x0400; // I82577_PHY_CTRL2_AUTO_MDI_MDIX
inline constexpr u16 CTRL2_MDIX_CFG_MASK    = 0x0600; // I82577_PHY_CTRL2_MDIX_CFG_MASK
inline constexpr u16 DSTATUS_CABLE_LENGTH   = 0x03FC; // I82577_DSTATUS_CABLE_LENGTH
inline constexpr u8  DSTATUS_CABLE_LENGTH_SHIFT = 2;  // I82577_DSTATUS_CABLE_LENGTH_SHIFT
} // namespace i82577

// SMBus 相关 PHY 寄存器（ich8lan.h）
namespace smb {
inline constexpr u32 CV_SMB_CTRL = addr::phy_reg(769, 23); // CV_SMB_CTRL
inline constexpr u16 CV_SMB_CTRL_FORCE_SMBUS = 0x0001;     // CV_SMB_CTRL_FORCE_SMBUS
inline constexpr u32 HV_SMB_ADDR = addr::phy_reg(768, 26); // HV_SMB_ADDR
inline constexpr u16 HV_SMB_ADDR_MASK      = 0x007F; // HV_SMB_ADDR_MASK
inline constexpr u16 HV_SMB_ADDR_PEC_EN    = 0x0200; // HV_SMB_ADDR_PEC_EN
inline constexpr u16 HV_SMB_ADDR_VALID     = 0x0080; // HV_SMB_ADDR_VALID
inline constexpr u16 HV_SMB_ADDR_FREQ_MASK = 0x1100; // HV_SMB_ADDR_FREQ_MASK
inline constexpr u8  HV_SMB_ADDR_FREQ_LOW_SHIFT  = 8;  // HV_SMB_ADDR_FREQ_LOW_SHIFT
inline constexpr u8  HV_SMB_ADDR_FREQ_HIGH_SHIFT = 12; // HV_SMB_ADDR_FREQ_HIGH_SHIFT
} // namespace smb

// ════════════════════════════════════════════════════════════════
// ULP（I218 Ultra Low Power，ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace ulp {
inline constexpr u32 I218_CONFIG1 = addr::phy_reg(779, 16); // I218_ULP_CONFIG1
inline constexpr u16 CONFIG1_START            = 0x0001; // I218_ULP_CONFIG1_START
inline constexpr u16 CONFIG1_IND              = 0x0004; // I218_ULP_CONFIG1_IND
inline constexpr u16 CONFIG1_STICKY_ULP       = 0x0010; // I218_ULP_CONFIG1_STICKY_ULP
inline constexpr u16 CONFIG1_INBAND_EXIT      = 0x0020; // I218_ULP_CONFIG1_INBAND_EXIT
inline constexpr u16 CONFIG1_WOL_HOST         = 0x0040; // I218_ULP_CONFIG1_WOL_HOST
inline constexpr u16 CONFIG1_RESET_TO_SMBUS   = 0x0100; // I218_ULP_CONFIG1_RESET_TO_SMBUS
inline constexpr u16 CONFIG1_EN_ULP_LANPHYPC  = 0x0400; // I218_ULP_CONFIG1_EN_ULP_LANPHYPC
inline constexpr u16 CONFIG1_DIS_CLR_STICKY_ON_PERST = 0x0800; // I218_ULP_CONFIG1_DIS_CLR_STICKY_ON_PERST
inline constexpr u16 CONFIG1_DISABLE_SMB_PERST = 0x1000; // I218_ULP_CONFIG1_DISABLE_SMB_PERST
} // namespace ulp

// ════════════════════════════════════════════════════════════════
// I217 / I82579（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace i217 {
inline constexpr u32 PLL_CLOCK_GATE_REG = addr::phy_reg(772, 28); // I217_PLL_CLOCK_GATE_REG
inline constexpr u16 PLL_CLOCK_GATE_MASK = 0x07FF;                // I217_PLL_CLOCK_GATE_MASK
inline constexpr u32 PHY_TIMEOUTS_REG = addr::phy_reg(770, 21);   // I217_PHY_TIMEOUTS_REG
inline constexpr u16 PHY_TIMEOUTS_K1_EXIT_TO_MASK = 0x0FC0;       // I217_PHY_TIMEOUTS_K1_EXIT_TO_MASK
inline constexpr u32 INBAND_CTRL = addr::phy_reg(770, 18);        // I217_INBAND_CTRL
inline constexpr u16 INBAND_CTRL_LINK_STAT_TX_TIMEOUT_MASK = 0x3F00; // I217_INBAND_CTRL_LINK_STAT_TX_TIMEOUT_MASK
inline constexpr u8  INBAND_CTRL_LINK_STAT_TX_TIMEOUT_SHIFT = 8;     // I217_INBAND_CTRL_LINK_STAT_TX_TIMEOUT_SHIFT
inline constexpr u32 LPI_GPIO_CTRL = addr::phy_reg(772, 18);      // I217_LPI_GPIO_CTRL
inline constexpr u16 LPI_GPIO_CTRL_AUTO_EN_LPI = 0x0800;          // I217_LPI_GPIO_CTRL_AUTO_EN_LPI
inline constexpr u32 PROXY_CTRL = addr::bm_phy_reg(addr::BM_WUC_PAGE, 70); // I217_PROXY_CTRL
inline constexpr u16 PROXY_CTRL_AUTO_DISABLE = 0x0080;            // I217_PROXY_CTRL_AUTO_DISABLE
inline constexpr u32 SxCTRL = addr::phy_reg(addr::BM_PORT_CTRL_PAGE, 28); // I217_SxCTRL
inline constexpr u16 SxCTRL_ENABLE_LPI_RESET = 0x1000;            // I217_SxCTRL_ENABLE_LPI_RESET
inline constexpr u32 CGFREG = addr::phy_reg(772, 29);             // I217_CGFREG
inline constexpr u16 CGFREG_ENABLE_MTA_RESET = 0x0002;            // I217_CGFREG_ENABLE_MTA_RESET
inline constexpr u32 MEMPWR = addr::phy_reg(772, 26);             // I217_MEMPWR
inline constexpr u16 MEMPWR_DISABLE_SMB_RELEASE = 0x0010;         // I217_MEMPWR_DISABLE_SMB_RELEASE
// EEE（MMD 寄存器映射到 EMI 地址空间）
inline constexpr u16 EEE_PCS_STATUS    = 0x9401; // I217_EEE_PCS_STATUS
inline constexpr u16 EEE_CAPABILITY    = 0x8000; // I217_EEE_CAPABILITY
inline constexpr u16 EEE_ADVERTISEMENT = 0x8001; // I217_EEE_ADVERTISEMENT
inline constexpr u16 EEE_LP_ABILITY    = 0x8002; // I217_EEE_LP_ABILITY
inline constexpr u16 RX_CONFIG         = 0xB20C; // I217_RX_CONFIG
} // namespace i217

namespace i82579 {
inline constexpr u32 DFT_CTRL = addr::phy_reg(769, 20); // I82579_DFT_CTRL（regs.h 里定义的 PHY 寄存器）
inline constexpr u32 LPI_CTRL = addr::phy_reg(772, 20); // I82579_LPI_CTRL
inline constexpr u16 LPI_CTRL_100_ENABLE   = 0x2000; // I82579_LPI_CTRL_100_ENABLE
inline constexpr u16 LPI_CTRL_1000_ENABLE  = 0x4000; // I82579_LPI_CTRL_1000_ENABLE
inline constexpr u16 LPI_CTRL_ENABLE_MASK  = 0x6000; // I82579_LPI_CTRL_ENABLE_MASK
inline constexpr u16 LPI_CTRL_FORCE_PLL_LOCK_COUNT = 0x0080; // I82579_LPI_CTRL_FORCE_PLL_LOCK_COUNT
} // namespace i82579

// EMI 地址空间（I82579/I217）
namespace emi {
inline constexpr u8  ADDR = 0x10; // I82579_EMI_ADDR
inline constexpr u8  DATA = 0x11; // I82579_EMI_DATA
inline constexpr u16 LPI_UPDATE_TIMER = 0x4805; // I82579_LPI_UPDATE_TIMER（40ns 单位）
inline constexpr u16 MSE_THRESHOLD    = 0x084F; // I82579_MSE_THRESHOLD
inline constexpr u16 MSE_THRESHOLD_82577 = 0x0887; // I82577_MSE_THRESHOLD
inline constexpr u16 MSE_LINK_DOWN    = 0x2411; // I82579_MSE_LINK_DOWN
inline constexpr u16 RX_CONFIG        = 0x3412; // I82579_RX_CONFIG
inline constexpr u16 LPI_PLL_SHUT     = 0x4412; // I82579_LPI_PLL_SHUT
inline constexpr u16 EEE_PCS_STATUS   = 0x182E; // I82579_EEE_PCS_STATUS
inline constexpr u16 EEE_CAPABILITY   = 0x0410; // I82579_EEE_CAPABILITY
inline constexpr u16 EEE_ADVERTISEMENT = 0x040E; // I82579_EEE_ADVERTISEMENT
inline constexpr u16 EEE_LP_ABILITY   = 0x040F; // I82579_EEE_LP_ABILITY
inline constexpr u16 EEE_100_SUPPORTED  = (1 << 1); // I82579_EEE_100_SUPPORTED
inline constexpr u16 EEE_1000_SUPPORTED = (1 << 2); // I82579_EEE_1000_SUPPORTED
inline constexpr u16 LPI_100_PLL_SHUT   = (1 << 2); // I82579_LPI_100_PLL_SHUT
} // namespace emi

namespace eee {
inline constexpr u16 RX_LPI_RCVD = 0x0400; // E1000_EEE_RX_LPI_RCVD
inline constexpr u16 TX_LPI_RCVD = 0x0800; // E1000_EEE_TX_LPI_RCVD
} // namespace eee

// ════════════════════════════════════════════════════════════════
// KMRN（Kumeran，MAC-PHY 内部接口；phy.h + 80003es2lan.h）
// ════════════════════════════════════════════════════════════════
namespace kmrn {
// KMRNCTRLSTA 寄存器字段
inline constexpr u32 OFFSET     = 0x001F0000; // E1000_KMRNCTRLSTA_OFFSET
inline constexpr u8  OFFSET_SHIFT = 16;       // E1000_KMRNCTRLSTA_OFFSET_SHIFT
inline constexpr u32 REN        = 0x00200000; // E1000_KMRNCTRLSTA_REN
// 子寄存器编号
inline constexpr u8 CTRL_OFFSET     = 0x1; // E1000_KMRNCTRLSTA_CTRL_OFFSET
inline constexpr u8 DIAG_OFFSET     = 0x3; // E1000_KMRNCTRLSTA_DIAG_OFFSET
inline constexpr u8 TIMEOUTS        = 0x4; // E1000_KMRNCTRLSTA_TIMEOUTS
inline constexpr u8 INBAND_PARAM    = 0x9; // E1000_KMRNCTRLSTA_INBAND_PARAM
inline constexpr u8 K1_CONFIG       = 0x7; // E1000_KMRNCTRLSTA_K1_CONFIG
inline constexpr u8 HD_CTRL         = 0x10; // E1000_KMRNCTRLSTA_HD_CTRL
// 位/值
inline constexpr u16 IBIST_DISABLE  = 0x0200; // E1000_KMRNCTRLSTA_IBIST_DISABLE
inline constexpr u16 DIAG_NELPBK    = 0x1000; // E1000_KMRNCTRLSTA_DIAG_NELPBK
inline constexpr u16 K1_ENABLE      = 0x0002; // E1000_KMRNCTRLSTA_K1_ENABLE
// 80003ES2LAN 子寄存器
inline constexpr u8 OFFSET_FIFO_CTRL        = 0x00; // E1000_KMRNCTRLSTA_OFFSET_FIFO_CTRL
inline constexpr u8 OFFSET_INB_CTRL         = 0x02; // E1000_KMRNCTRLSTA_OFFSET_INB_CTRL
inline constexpr u8 OFFSET_HD_CTRL          = 0x10; // E1000_KMRNCTRLSTA_OFFSET_HD_CTRL
inline constexpr u8 OFFSET_MAC2PHY_OPMODE   = 0x1F; // E1000_KMRNCTRLSTA_OFFSET_MAC2PHY_OPMODE
inline constexpr u16 FIFO_CTRL_RX_BYPASS    = 0x0008; // E1000_KMRNCTRLSTA_FIFO_CTRL_RX_BYPASS
inline constexpr u16 FIFO_CTRL_TX_BYPASS    = 0x0800; // E1000_KMRNCTRLSTA_FIFO_CTRL_TX_BYPASS
inline constexpr u16 INB_CTRL_DIS_PADDING   = 0x0010; // E1000_KMRNCTRLSTA_INB_CTRL_DIS_PADDING
inline constexpr u16 HD_CTRL_10_100_DEFAULT = 0x0004; // E1000_KMRNCTRLSTA_HD_CTRL_10_100_DEFAULT
inline constexpr u16 HD_CTRL_1000_DEFAULT   = 0x0000; // E1000_KMRNCTRLSTA_HD_CTRL_1000_DEFAULT
inline constexpr u16 OPMODE_E_IDLE          = 0x2000; // E1000_KMRNCTRLSTA_OPMODE_E_IDLE
inline constexpr u16 OPMODE_MASK            = 0x000C; // E1000_KMRNCTRLSTA_OPMODE_MASK
inline constexpr u16 OPMODE_INBAND_MDIO     = 0x0004; // E1000_KMRNCTRLSTA_OPMODE_INBAND_MDIO
} // namespace kmrn

// ════════════════════════════════════════════════════════════════
// GG82563（defines.h + 80003es2lan.h）
// ════════════════════════════════════════════════════════════════
namespace gg82563 {
inline constexpr u8 MIN_ALT_REG = 30; // GG82563_MIN_ALT_REG
// 页内寄存器（编码见 addr::gg82563_reg）
inline constexpr u32 SPEC_CTRL          = addr::gg82563_reg(0, 16);   // GG82563_PHY_SPEC_CTRL
inline constexpr u32 PAGE_SELECT        = addr::gg82563_reg(0, 22);   // GG82563_PHY_PAGE_SELECT
inline constexpr u32 SPEC_CTRL_2        = addr::gg82563_reg(0, 26);   // GG82563_PHY_SPEC_CTRL_2
inline constexpr u32 PAGE_SELECT_ALT    = addr::gg82563_reg(0, 29);   // GG82563_PHY_PAGE_SELECT_ALT
inline constexpr u32 MAC_SPEC_CTRL      = addr::gg82563_reg(2, 21);   // GG82563_PHY_MAC_SPEC_CTRL
inline constexpr u32 DSP_DISTANCE       = addr::gg82563_reg(5, 26);   // GG82563_PHY_DSP_DISTANCE
inline constexpr u32 KMRN_MODE_CTRL     = addr::gg82563_reg(193, 16); // GG82563_PHY_KMRN_MODE_CTRL
inline constexpr u32 PWR_MGMT_CTRL      = addr::gg82563_reg(193, 20); // GG82563_PHY_PWR_MGMT_CTRL
inline constexpr u32 INBAND_CTRL        = addr::gg82563_reg(194, 18); // GG82563_PHY_INBAND_CTRL
// PSCR
inline constexpr u16 PSCR_POLARITY_REVERSAL_DISABLE = 0x0002; // GG82563_PSCR_POLARITY_REVERSAL_DISABLE
inline constexpr u16 PSCR_CROSSOVER_MODE_MASK = 0x0060; // GG82563_PSCR_CROSSOVER_MODE_MASK
inline constexpr u16 PSCR_CROSSOVER_MODE_MDI  = 0x0000; // GG82563_PSCR_CROSSOVER_MODE_MDI
inline constexpr u16 PSCR_CROSSOVER_MODE_MDIX = 0x0020; // GG82563_PSCR_CROSSOVER_MODE_MDIX
inline constexpr u16 PSCR_CROSSOVER_MODE_AUTO = 0x0060; // GG82563_PSCR_CROSSOVER_MODE_AUTO
inline constexpr u16 PSCR2_REVERSE_AUTO_NEG   = 0x2000; // GG82563_PSCR2_REVERSE_AUTO_NEG
// MSCR
inline constexpr u16 MSCR_TX_CLK_MASK       = 0x0007; // GG82563_MSCR_TX_CLK_MASK
inline constexpr u16 MSCR_TX_CLK_10MBPS_2_5 = 0x0004; // GG82563_MSCR_TX_CLK_10MBPS_2_5
inline constexpr u16 MSCR_TX_CLK_100MBPS_25 = 0x0005; // GG82563_MSCR_TX_CLK_100MBPS_25
inline constexpr u16 MSCR_TX_CLK_1000MBPS_25 = 0x0007; // GG82563_MSCR_TX_CLK_1000MBPS_25
inline constexpr u16 MSCR_ASSERT_CRS_ON_TX  = 0x0010; // GG82563_MSCR_ASSERT_CRS_ON_TX
inline constexpr u16 DSPD_CABLE_LENGTH      = 0x0007; // GG82563_DSPD_CABLE_LENGTH
inline constexpr u16 KMCR_PASS_FALSE_CARRIER = 0x0800; // GG82563_KMCR_PASS_FALSE_CARRIER
inline constexpr u16 PMCR_ENABLE_ELECTRICAL_IDLE = 0x0001; // GG82563_PMCR_ENABLE_ELECTRICAL_IDLE
inline constexpr u16 ICR_DIS_PADDING        = 0x0010; // GG82563_ICR_DIS_PADDING
} // namespace gg82563

// ════════════════════════════════════════════════════════════════
// PHY 统计（82571.h）
// ════════════════════════════════════════════════════════════════
namespace stats {
inline constexpr u8  BASE1000T_STATUS       = 10;     // E1000_BASE1000T_STATUS
inline constexpr u16 IDLE_ERROR_COUNT_MASK  = 0xFF;   // E1000_IDLE_ERROR_COUNT_MASK
inline constexpr u8  RECEIVE_ERROR_COUNTER  = 21;     // E1000_RECEIVE_ERROR_COUNTER
inline constexpr u16 RECEIVE_ERROR_MAX      = 0xFFFF; // E1000_RECEIVE_ERROR_MAX
} // namespace stats

// 线缆长度未知（phy.h）
inline constexpr u8 CABLE_LENGTH_UNDEFINED = 0xFF; // E1000_CABLE_LENGTH_UNDEFINED

// ════════════════════════════════════════════════════════════════
// 编译期抽查
// ════════════════════════════════════════════════════════════════
static_assert(addr::phy_reg(0, 16) == 16);
static_assert(addr::phy_reg(1, 0) == 32);
static_assert(addr::bm_phy_reg(800, 1) == (800u << 5) + 1u);
static_assert(addr::bm_phy_reg_page(addr::bm_phy_reg(800, 1)) == 800u);
static_assert(addr::bm_phy_reg_num(addr::bm_phy_reg(800, 1)) == 1u);
static_assert(gg82563::SPEC_CTRL == 16u);
static_assert(gg82563::INBAND_CTRL == (194u << 5) + 18u);
static_assert(id::I217_E == 0x015400A0u);
static_assert(adv::ALL_SPEED_DUPLEX == 0x002Fu);

} // namespace phy
} // namespace e1000e_abi
