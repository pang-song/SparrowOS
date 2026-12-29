#pragma once
/**
 * csr_bits.hpp — Intel e1000e BAR0 寄存器位语义（硬件契约）
 *
 * 来源：Linux 7.3.5
 *   · `defines.h`（全量位定义、字段取值、写进寄存器的常量）；
 *   · `manage.h`  HICR / FACTPS / FWSM / VFTA 编码；
 *   · `ich8lan.h` FWSM/EXFWSM/H2ME/STRAP/FEXTNVM 系列/LTRV/RXDCTL 等；
 *   · `82571.h`   GCR/EIAC/IVAR 位；
 *   · `80003es2lan.h` TCTL_EXT/TIPG 与 KMRN 值（PHY 侧见 phy.hpp）。
 *
 * 分层：
 *   `e1000e_abi::bits::<register>::<FIELD>`，第三层是寄存器本身：
 *       bits::ctrl::RST、bits::rctl::EN、bits::icr::LSC
 *   同一条 Linux 定义只出现一次；行尾保留 Linux 全名便于 grep 对拍。
 *
 * 收录口径：
 *   · 位掩码、移位量、字段的合法编码值（例如 RCTL.SZ_1024、TIPG 默认值、
 *     COLLISION_THRESHOLD）都算“写进这个寄存器的东西”，收在对应寄存器下；
 *   · 描述符位在 desc.hpp（RXD_ 系列 / TXD_ 系列 / RXDEXT_ 系列），本文件不重复；
 *   · PHY 侧寄存器/PHY ID/MDIC 之外的 PHY 常量在 phy.hpp；
 *   · NVM 字布局 / SPI opcode 在 nvm.hpp。
 *
 * 明确不收（不是硬件 ABI）：
 *   · `E1000_ERR_*`（Linux errno 风格；本项目内核错误统一用标准负 errno）；
 *   · 等待次数/毫秒超时（FIBER_LINK_UP_LIMIT、PHY_CFG_TIMEOUT、
 *     MASTER_DISABLE_TIMEOUT、AN_RETRY_COUNT、SW_FLAG_TIMEOUT…）；
 *   · IFS 自适应算法的步长（IFS_MAX/MIN/RATIO/STEP/MIN_NUM_XMITS）；
 *   · 环默认深度、TXDCTL/RXDCTL 的推荐组合值、HALF_DUPLEX/FULL_DUPLEX
 *     ——这些是驱动策略，不是硅片事实。
 */
#include "abi/base_types.h"

namespace e1000e_abi {
namespace bits {

// ════════════════════════════════════════════════════════════════
// 唤醒（WUC / WUFC / WUS）
// ════════════════════════════════════════════════════════════════
namespace wuc {
inline constexpr u32 APME       = 0x00000001; // E1000_WUC_APME（APM Enable）
inline constexpr u32 PME_EN     = 0x00000002; // E1000_WUC_PME_EN
inline constexpr u32 PME_STATUS = 0x00000004; // E1000_WUC_PME_STATUS
inline constexpr u32 APMPME     = 0x00000008; // E1000_WUC_APMPME
inline constexpr u32 PHY_WAKE   = 0x00000100; // E1000_WUC_PHY_WAKE
} // namespace wuc

namespace wufc {
inline constexpr u32 LNKC = 0x00000001; // E1000_WUFC_LNKC
inline constexpr u32 MAG  = 0x00000002; // E1000_WUFC_MAG
inline constexpr u32 EX   = 0x00000004; // E1000_WUFC_EX
inline constexpr u32 MC   = 0x00000008; // E1000_WUFC_MC
inline constexpr u32 BC   = 0x00000010; // E1000_WUFC_BC
inline constexpr u32 ARP  = 0x00000020; // E1000_WUFC_ARP
} // namespace wufc

namespace wus {
inline constexpr u32 LNKC = wufc::LNKC; // E1000_WUS_LNKC
inline constexpr u32 MAG  = wufc::MAG;  // E1000_WUS_MAG
inline constexpr u32 EX   = wufc::EX;   // E1000_WUS_EX
inline constexpr u32 MC   = wufc::MC;   // E1000_WUS_MC
inline constexpr u32 BC   = wufc::BC;   // E1000_WUS_BC
} // namespace wus

// ════════════════════════════════════════════════════════════════
// CTRL_EXT
// ════════════════════════════════════════════════════════════════
namespace ctrl_ext {
inline constexpr u32 LPCD           = 0x00000004; // E1000_CTRL_EXT_LPCD
inline constexpr u32 DPG_EN         = 0x00000008; // E1000_CTRL_EXT_DPG_EN
inline constexpr u32 SDP3_DATA      = 0x00000080; // E1000_CTRL_EXT_SDP3_DATA
inline constexpr u32 FORCE_SMBUS    = 0x00000800; // E1000_CTRL_EXT_FORCE_SMBUS
inline constexpr u32 LSECCK         = 0x00001000; // E1000_CTRL_EXT_LSECCK
inline constexpr u32 EE_RST         = 0x00002000; // E1000_CTRL_EXT_EE_RST
inline constexpr u32 SPD_BYPS       = 0x00008000; // E1000_CTRL_EXT_SPD_BYPS
inline constexpr u32 RO_DIS         = 0x00020000; // E1000_CTRL_EXT_RO_DIS
inline constexpr u32 PHYPDEN        = 0x00100000; // E1000_CTRL_EXT_PHYPDEN
inline constexpr u32 DMA_DYN_CLK_EN = 0x00080000; // E1000_CTRL_EXT_DMA_DYN_CLK_EN
inline constexpr u32 LINK_MODE_MASK = 0x00C00000; // E1000_CTRL_EXT_LINK_MODE_MASK
inline constexpr u32 LINK_MODE_PCIE_SERDES = 0x00C00000; // E1000_CTRL_EXT_LINK_MODE_PCIE_SERDES
inline constexpr u32 EIAME          = 0x01000000; // E1000_CTRL_EXT_EIAME
inline constexpr u32 IAME           = 0x08000000; // E1000_CTRL_EXT_IAME
inline constexpr u32 DRV_LOAD       = 0x10000000; // E1000_CTRL_EXT_DRV_LOAD
inline constexpr u32 PBA_CLR        = 0x80000000; // E1000_CTRL_EXT_PBA_CLR
inline constexpr u32 NVMVS          = 0x00000003; // E1000_CTRL_EXT_NVMVS（ich8lan.h）
} // namespace ctrl_ext

// ════════════════════════════════════════════════════════════════
// MRQC（RSS）
// ════════════════════════════════════════════════════════════════
namespace mrqc {
inline constexpr u32 RSS_FIELD_MASK        = 0xFFFF0000; // E1000_MRQC_RSS_FIELD_MASK
inline constexpr u32 RSS_FIELD_IPV4_TCP    = 0x00010000; // E1000_MRQC_RSS_FIELD_IPV4_TCP
inline constexpr u32 RSS_FIELD_IPV4        = 0x00020000; // E1000_MRQC_RSS_FIELD_IPV4
inline constexpr u32 RSS_FIELD_IPV6_TCP_EX = 0x00040000; // E1000_MRQC_RSS_FIELD_IPV6_TCP_EX
inline constexpr u32 RSS_FIELD_IPV6        = 0x00100000; // E1000_MRQC_RSS_FIELD_IPV6
inline constexpr u32 RSS_FIELD_IPV6_TCP    = 0x00200000; // E1000_MRQC_RSS_FIELD_IPV6_TCP
} // namespace mrqc

// ════════════════════════════════════════════════════════════════
// 管理（MANC / MANC2H / MDEF）
// ════════════════════════════════════════════════════════════════
namespace manc {
inline constexpr u32 SMBUS_EN          = 0x00000001; // E1000_MANC_SMBUS_EN - RO
inline constexpr u32 ASF_EN            = 0x00000002; // E1000_MANC_ASF_EN - RO
inline constexpr u32 ARP_EN            = 0x00002000; // E1000_MANC_ARP_EN
inline constexpr u32 RCV_TCO_EN        = 0x00020000; // E1000_MANC_RCV_TCO_EN
inline constexpr u32 BLK_PHY_RST_ON_IDE = 0x00040000; // E1000_MANC_BLK_PHY_RST_ON_IDE
inline constexpr u32 EN_MAC_ADDR_FILTER = 0x00100000; // E1000_MANC_EN_MAC_ADDR_FILTER
inline constexpr u32 EN_MNG2HOST       = 0x00200000; // E1000_MANC_EN_MNG2HOST
} // namespace manc

namespace manc2h {
inline constexpr u32 PORT_623 = 0x00000020; // E1000_MANC2H_PORT_623（port 0x26f）
inline constexpr u32 PORT_664 = 0x00000040; // E1000_MANC2H_PORT_664（port 0x298）
} // namespace manc2h

namespace mdef {
inline constexpr u32 PORT_623 = 0x00000800; // E1000_MDEF_PORT_623
inline constexpr u32 PORT_664 = 0x00000400; // E1000_MDEF_PORT_664
} // namespace mdef

// ════════════════════════════════════════════════════════════════
// RCTL
// ════════════════════════════════════════════════════════════════
namespace rctl {
inline constexpr u32 EN        = 0x00000002; // E1000_RCTL_EN
inline constexpr u32 SBP       = 0x00000004; // E1000_RCTL_SBP（store bad packet）
inline constexpr u32 UPE       = 0x00000008; // E1000_RCTL_UPE
inline constexpr u32 MPE       = 0x00000010; // E1000_RCTL_MPE
inline constexpr u32 LPE       = 0x00000020; // E1000_RCTL_LPE
inline constexpr u32 LBM_NO    = 0x00000000; // E1000_RCTL_LBM_NO
inline constexpr u32 LBM_MAC   = 0x00000040; // E1000_RCTL_LBM_MAC
inline constexpr u32 LBM_TCVR  = 0x000000C0; // E1000_RCTL_LBM_TCVR
inline constexpr u32 DTYP_PS   = 0x00000400; // E1000_RCTL_DTYP_PS
inline constexpr u32 RDMTS_HALF = 0x00000000; // E1000_RCTL_RDMTS_HALF
inline constexpr u32 RDMTS_HEX  = 0x00010000; // E1000_RCTL_RDMTS_HEX
inline constexpr u32 MO_SHIFT  = 12;         // E1000_RCTL_MO_SHIFT
inline constexpr u32 MO_3      = 0x00003000; // E1000_RCTL_MO_3
inline constexpr u32 BAM       = 0x00008000; // E1000_RCTL_BAM
// BSEX = 0 时的缓冲尺寸编码
inline constexpr u32 SZ_2048   = 0x00000000; // E1000_RCTL_SZ_2048
inline constexpr u32 SZ_1024   = 0x00010000; // E1000_RCTL_SZ_1024
inline constexpr u32 SZ_512    = 0x00020000; // E1000_RCTL_SZ_512
inline constexpr u32 SZ_256    = 0x00030000; // E1000_RCTL_SZ_256
// BSEX = 1 时的缓冲尺寸编码
inline constexpr u32 SZ_16384  = 0x00010000; // E1000_RCTL_SZ_16384
inline constexpr u32 SZ_8192   = 0x00020000; // E1000_RCTL_SZ_8192
inline constexpr u32 SZ_4096   = 0x00030000; // E1000_RCTL_SZ_4096
inline constexpr u32 VFE       = 0x00040000; // E1000_RCTL_VFE
inline constexpr u32 CFIEN     = 0x00080000; // E1000_RCTL_CFIEN
inline constexpr u32 CFI       = 0x00100000; // E1000_RCTL_CFI
inline constexpr u32 DPF       = 0x00400000; // E1000_RCTL_DPF
inline constexpr u32 PMCF      = 0x00800000; // E1000_RCTL_PMCF
inline constexpr u32 BSEX      = 0x02000000; // E1000_RCTL_BSEX
inline constexpr u32 SECRC     = 0x04000000; // E1000_RCTL_SECRC
// LPE=1 时允许的最大帧长（E1000_MAX_JUMBO_FRAME_SIZE）。
inline constexpr u32 MAX_JUMBO_FRAME_SIZE = 0x3F00; // MAX_JUMBO_FRAME_SIZE
} // namespace rctl

// ════════════════════════════════════════════════════════════════
// PSRCTL（packet split 缓冲尺寸）
// ════════════════════════════════════════════════════════════════
namespace psrctl {
inline constexpr u32 BSIZE0_MASK  = 0x0000007F; // E1000_PSRCTL_BSIZE0_MASK
inline constexpr u32 BSIZE1_MASK  = 0x00003F00; // E1000_PSRCTL_BSIZE1_MASK
inline constexpr u32 BSIZE2_MASK  = 0x003F0000; // E1000_PSRCTL_BSIZE2_MASK
inline constexpr u32 BSIZE3_MASK  = 0x3F000000; // E1000_PSRCTL_BSIZE3_MASK
inline constexpr u32 BSIZE0_SHIFT = 7;          // E1000_PSRCTL_BSIZE0_SHIFT（右移）
inline constexpr u32 BSIZE1_SHIFT = 2;          // E1000_PSRCTL_BSIZE1_SHIFT（右移）
inline constexpr u32 BSIZE2_SHIFT = 6;          // E1000_PSRCTL_BSIZE2_SHIFT（左移）
inline constexpr u32 BSIZE3_SHIFT = 14;         // E1000_PSRCTL_BSIZE3_SHIFT（左移）
} // namespace psrctl

// ════════════════════════════════════════════════════════════════
// SW_FW_SYNC（软件/固件信号量位）
// ════════════════════════════════════════════════════════════════
namespace swfw {
inline constexpr u32 EEP_SM  = 0x1; // E1000_SWFW_EEP_SM
inline constexpr u32 PHY0_SM = 0x2; // E1000_SWFW_PHY0_SM
inline constexpr u32 PHY1_SM = 0x4; // E1000_SWFW_PHY1_SM
inline constexpr u32 CSR_SM  = 0x8; // E1000_SWFW_CSR_SM
} // namespace swfw

// ════════════════════════════════════════════════════════════════
// CTRL
// ════════════════════════════════════════════════════════════════
namespace ctrl {
inline constexpr u32 FD                 = 0x00000001; // E1000_CTRL_FD
inline constexpr u32 GIO_MASTER_DISABLE = 0x00000004; // E1000_CTRL_GIO_MASTER_DISABLE
inline constexpr u32 LRST               = 0x00000008; // E1000_CTRL_LRST
inline constexpr u32 ASDE               = 0x00000020; // E1000_CTRL_ASDE
inline constexpr u32 SLU                = 0x00000040; // E1000_CTRL_SLU
inline constexpr u32 ILOS               = 0x00000080; // E1000_CTRL_ILOS
inline constexpr u32 SPD_SEL            = 0x00000300; // E1000_CTRL_SPD_SEL
inline constexpr u32 SPD_10             = 0x00000000; // E1000_CTRL_SPD_10
inline constexpr u32 SPD_100            = 0x00000100; // E1000_CTRL_SPD_100
inline constexpr u32 SPD_1000           = 0x00000200; // E1000_CTRL_SPD_1000
inline constexpr u32 FRCSPD             = 0x00000800; // E1000_CTRL_FRCSPD
inline constexpr u32 FRCDPX             = 0x00001000; // E1000_CTRL_FRCDPX
inline constexpr u32 LANPHYPC_OVERRIDE  = 0x00010000; // E1000_CTRL_LANPHYPC_OVERRIDE
inline constexpr u32 LANPHYPC_VALUE     = 0x00020000; // E1000_CTRL_LANPHYPC_VALUE
inline constexpr u32 SWDPIN0            = 0x00040000; // E1000_CTRL_SWDPIN0
inline constexpr u32 MEHE               = 0x00080000; // E1000_CTRL_MEHE（与 SWDPIN1 同位）
inline constexpr u32 SWDPIN1            = 0x00080000; // E1000_CTRL_SWDPIN1
inline constexpr u32 ADVD3WUC           = 0x00100000; // E1000_CTRL_ADVD3WUC
inline constexpr u32 EN_PHY_PWR_MGMT    = 0x00200000; // E1000_CTRL_EN_PHY_PWR_MGMT
inline constexpr u32 SWDPIO0            = 0x00400000; // E1000_CTRL_SWDPIO0
inline constexpr u32 RST                = 0x04000000; // E1000_CTRL_RST
inline constexpr u32 RFCE               = 0x08000000; // E1000_CTRL_RFCE
inline constexpr u32 TFCE               = 0x10000000; // E1000_CTRL_TFCE
inline constexpr u32 VME                = 0x40000000; // E1000_CTRL_VME
inline constexpr u32 PHY_RST            = 0x80000000; // E1000_CTRL_PHY_RST
} // namespace ctrl

// ════════════════════════════════════════════════════════════════
// PCS（光纤/SerDes）
// ════════════════════════════════════════════════════════════════
namespace pcs_lctl {
inline constexpr u32 FORCE_FCTRL = 0x80; // E1000_PCS_LCTL_FORCE_FCTRL
} // namespace pcs_lctl

namespace pcs_lstat {
inline constexpr u32 AN_COMPLETE = 0x10000; // E1000_PCS_LSTS_AN_COMPLETE
} // namespace pcs_lstat

// ════════════════════════════════════════════════════════════════
// STATUS
// ════════════════════════════════════════════════════════════════
namespace status {
inline constexpr u32 FD           = 0x00000001; // E1000_STATUS_FD
inline constexpr u32 LU           = 0x00000002; // E1000_STATUS_LU
inline constexpr u32 FUNC_MASK    = 0x0000000C; // E1000_STATUS_FUNC_MASK
inline constexpr u32 FUNC_SHIFT   = 2;          // E1000_STATUS_FUNC_SHIFT
inline constexpr u32 FUNC_1       = 0x00000004; // E1000_STATUS_FUNC_1
inline constexpr u32 TXOFF        = 0x00000010; // E1000_STATUS_TXOFF
inline constexpr u32 SPEED_MASK   = 0x000000C0; // E1000_STATUS_SPEED_MASK
inline constexpr u32 SPEED_10     = 0x00000000; // E1000_STATUS_SPEED_10
inline constexpr u32 SPEED_100    = 0x00000040; // E1000_STATUS_SPEED_100
inline constexpr u32 SPEED_1000   = 0x00000080; // E1000_STATUS_SPEED_1000
inline constexpr u32 LAN_INIT_DONE = 0x00000200; // E1000_STATUS_LAN_INIT_DONE
inline constexpr u32 PHYRA        = 0x00000400; // E1000_STATUS_PHYRA
inline constexpr u32 GIO_MASTER_ENABLE = 0x00080000; // E1000_STATUS_GIO_MASTER_ENABLE
inline constexpr u32 PCIM_STATE   = 0x40000000; // E1000_STATUS_PCIM_STATE
} // namespace status

// ════════════════════════════════════════════════════════════════
// LEDCTL / PHY_CTRL
// ════════════════════════════════════════════════════════════════
namespace ledctl {
inline constexpr u32 LED0_MODE_MASK = 0x0000000F; // E1000_LEDCTL_LED0_MODE_MASK
inline constexpr u32 LED0_MODE_SHIFT = 0;         // E1000_LEDCTL_LED0_MODE_SHIFT
inline constexpr u32 LED0_IVRT      = 0x00000040; // E1000_LEDCTL_LED0_IVRT
inline constexpr u32 LED0_BLINK     = 0x00000080; // E1000_LEDCTL_LED0_BLINK
inline constexpr u32 MODE_LINK_UP   = 0x2;        // E1000_LEDCTL_MODE_LINK_UP
inline constexpr u32 MODE_LED_ON    = 0xE;        // E1000_LEDCTL_MODE_LED_ON
inline constexpr u32 MODE_LED_OFF   = 0xF;        // E1000_LEDCTL_MODE_LED_OFF
} // namespace ledctl

namespace phy_ctrl {
inline constexpr u32 LED0_MODE_MASK = 0x00000007; // E1000_PHY_LED0_MODE_MASK
inline constexpr u32 LED0_IVRT      = 0x00000008; // E1000_PHY_LED0_IVRT
inline constexpr u32 LED0_MASK      = 0x0000001F; // E1000_PHY_LED0_MASK
inline constexpr u32 D0A_LPLU       = 0x00000002; // E1000_PHY_CTRL_D0A_LPLU
inline constexpr u32 NOND0A_LPLU    = 0x00000004; // E1000_PHY_CTRL_NOND0A_LPLU
inline constexpr u32 NOND0A_GBE_DISABLE = 0x00000008; // E1000_PHY_CTRL_NOND0A_GBE_DISABLE
inline constexpr u32 GBE_DISABLE    = 0x00000040; // E1000_PHY_CTRL_GBE_DISABLE
} // namespace phy_ctrl

// ════════════════════════════════════════════════════════════════
// TCTL / TCTL_EXT / TIPG
// ════════════════════════════════════════════════════════════════
namespace tctl {
inline constexpr u32 EN      = 0x00000002; // E1000_TCTL_EN
inline constexpr u32 PSP     = 0x00000008; // E1000_TCTL_PSP
inline constexpr u32 CT      = 0x00000FF0; // E1000_TCTL_CT
inline constexpr u32 COLD    = 0x003FF000; // E1000_TCTL_COLD
inline constexpr u32 RTLC    = 0x01000000; // E1000_TCTL_RTLC
inline constexpr u32 MULR    = 0x10000000; // E1000_TCTL_MULR
// 字段取值（写 CT/COLD 时的推荐值）
inline constexpr u32 COLLISION_THRESHOLD = 15; // E1000_COLLISION_THRESHOLD
inline constexpr u32 CT_SHIFT           = 4;  // E1000_CT_SHIFT
inline constexpr u32 COLLISION_DISTANCE = 63; // E1000_COLLISION_DISTANCE
inline constexpr u32 COLD_SHIFT         = 12; // E1000_COLD_SHIFT
} // namespace tctl

namespace tctl_ext {
// 80003ES2LAN 的 GCEX（Gig Carry Extend Padding）字段
inline constexpr u32 GCEX_MASK = 0x000FFC00; // E1000_TCTL_EXT_GCEX_MASK
inline constexpr u32 GCEX_80003ES2LAN_DEFAULT = 0x00010000; // DEFAULT_TCTL_EXT_GCEX_80003ES2LAN
} // namespace tctl_ext

namespace tipg {
inline constexpr u32 IPGT_MASK   = 0x000003FF; // E1000_TIPG_IPGT_MASK
inline constexpr u32 IPGR1_SHIFT = 10;         // E1000_TIPG_IPGR1_SHIFT
inline constexpr u32 IPGR2_SHIFT = 20;         // E1000_TIPG_IPGR2_SHIFT
// 字段默认值
inline constexpr u32 IPGT_COPPER_82543_DEFAULT = 8; // DEFAULT_82543_TIPG_IPGT_COPPER
inline constexpr u32 IPGR1_82543_DEFAULT       = 8; // DEFAULT_82543_TIPG_IPGR1
inline constexpr u32 IPGR2_82543_DEFAULT       = 6; // DEFAULT_82543_TIPG_IPGR2
inline constexpr u32 IPGR2_80003ES2LAN_DEFAULT = 7; // DEFAULT_80003ES2LAN_TIPG_IPGR2
inline constexpr u32 IPGT_1000_80003ES2LAN     = 0x8; // DEFAULT_TIPG_IPGT_1000_80003ES2LAN
inline constexpr u32 IPGT_10_100_80003ES2LAN   = 0x9; // DEFAULT_TIPG_IPGT_10_100_80003ES2LAN
} // namespace tipg

// ════════════════════════════════════════════════════════════════
// SCTL / RXCSUM / RFCTL
// ════════════════════════════════════════════════════════════════
namespace sctl {
inline constexpr u32 DISABLE_SERDES_LOOPBACK = 0x0400; // E1000_SCTL_DISABLE_SERDES_LOOPBACK
inline constexpr u32 ENABLE_SERDES_LOOPBACK  = 0x0410; // E1000_SCTL_ENABLE_SERDES_LOOPBACK
} // namespace sctl

namespace rxcsum {
inline constexpr u32 TUOFL  = 0x00000200; // E1000_RXCSUM_TUOFL
inline constexpr u32 IPPCSE = 0x00001000; // E1000_RXCSUM_IPPCSE
inline constexpr u32 PCSD   = 0x00002000; // E1000_RXCSUM_PCSD
} // namespace rxcsum

namespace rfctl {
inline constexpr u32 NFSW_DIS        = 0x00000040; // E1000_RFCTL_NFSW_DIS
inline constexpr u32 NFSR_DIS        = 0x00000080; // E1000_RFCTL_NFSR_DIS
inline constexpr u32 ACK_DIS         = 0x00001000; // E1000_RFCTL_ACK_DIS
inline constexpr u32 EXTEN           = 0x00008000; // E1000_RFCTL_EXTEN
inline constexpr u32 IPV6_EX_DIS     = 0x00010000; // E1000_RFCTL_IPV6_EX_DIS
inline constexpr u32 NEW_IPV6_EXT_DIS = 0x00020000; // E1000_RFCTL_NEW_IPV6_EXT_DIS
} // namespace rfctl

// ════════════════════════════════════════════════════════════════
// 扩展配置（EXTCNF_CTRL / EXTCNF_SIZE）
// ════════════════════════════════════════════════════════════════
namespace extcnf_ctrl {
inline constexpr u32 LCD_WRITE_ENABLE  = 0x00000001; // E1000_EXTCNF_CTRL_LCD_WRITE_ENABLE
inline constexpr u32 OEM_WRITE_ENABLE  = 0x00000008; // E1000_EXTCNF_CTRL_OEM_WRITE_ENABLE
inline constexpr u32 MDIO_SW_OWNERSHIP = 0x00000020; // E1000_EXTCNF_CTRL_MDIO_SW_OWNERSHIP
inline constexpr u32 SWFLAG            = 0x00000020; // E1000_EXTCNF_CTRL_SWFLAG（同 MDIO_SW_OWNERSHIP）
inline constexpr u32 GATE_PHY_CFG      = 0x00000080; // E1000_EXTCNF_CTRL_GATE_PHY_CFG
inline constexpr u32 EXT_CNF_POINTER_MASK  = 0x0FFF0000; // E1000_EXTCNF_CTRL_EXT_CNF_POINTER_MASK
inline constexpr u32 EXT_CNF_POINTER_SHIFT = 16;         // E1000_EXTCNF_CTRL_EXT_CNF_POINTER_SHIFT
} // namespace extcnf_ctrl

namespace extcnf_size {
inline constexpr u32 EXT_PCIE_LENGTH_MASK  = 0x00FF0000; // E1000_EXTCNF_SIZE_EXT_PCIE_LENGTH_MASK
inline constexpr u32 EXT_PCIE_LENGTH_SHIFT = 16;         // E1000_EXTCNF_SIZE_EXT_PCIE_LENGTH_SHIFT
} // namespace extcnf_size

// ════════════════════════════════════════════════════════════════
// 杂项寄存器
// ════════════════════════════════════════════════════════════════
namespace kabgtxd {
inline constexpr u32 BGSQLBIAS = 0x00050000; // E1000_KABGTXD_BGSQLBIAS
} // namespace kabgtxd

namespace lpic {
inline constexpr u32 LPIET_SHIFT = 24; // E1000_LPIC_LPIET_SHIFT（Low Power Idle Entry Time）
} // namespace lpic

namespace fflt_dbg {
inline constexpr u32 DONT_GATE_WAKE_DMA_CLK = 0x1000; // E1000_FFLT_DBG_DONT_GATE_WAKE_DMA_CLK
} // namespace fflt_dbg

namespace fextnvm12 {
inline constexpr u32 PHYPD_CTRL_MASK = 0x00C00000; // E1000_FEXTNVM12_PHYPD_CTRL_MASK
inline constexpr u32 PHYPD_CTRL_P1   = 0x00800000; // E1000_FEXTNVM12_PHYPD_CTRL_P1
} // namespace fextnvm12

// ════════════════════════════════════════════════════════════════
// PBA / PBS / ECC
// ════════════════════════════════════════════════════════════════
namespace pba {
inline constexpr u32 RXA_MASK = 0x0000FFFF; // E1000_PBA_RXA_MASK
inline constexpr u32 PBA_8K   = 0x0008;     // E1000_PBA_8K（8 KB）
inline constexpr u32 PBA_16K  = 0x0010;     // E1000_PBA_16K（16 KB）
inline constexpr u32 PBS_16K  = PBA_16K;    // E1000_PBS_16K
} // namespace pba

namespace pba_ecc {
inline constexpr u32 COUNTER_MASK  = 0xFFF00000; // E1000_PBA_ECC_COUNTER_MASK
inline constexpr u32 COUNTER_SHIFT = 20;         // E1000_PBA_ECC_COUNTER_SHIFT
inline constexpr u32 CORR_EN       = 0x00000001; // E1000_PBA_ECC_CORR_EN
inline constexpr u32 STAT_CLR      = 0x00000002; // E1000_PBA_ECC_STAT_CLR
inline constexpr u32 INT_EN        = 0x00000004; // E1000_PBA_ECC_INT_EN
} // namespace pba_ecc

namespace pbeccsts {
inline constexpr u32 CORR_ERR_CNT_MASK   = 0x000000FF; // E1000_PBECCSTS_CORR_ERR_CNT_MASK
inline constexpr u32 UNCORR_ERR_CNT_MASK = 0x0000FF00; // E1000_PBECCSTS_UNCORR_ERR_CNT_MASK
inline constexpr u32 UNCORR_ERR_CNT_SHIFT = 8;         // E1000_PBECCSTS_UNCORR_ERR_CNT_SHIFT
inline constexpr u32 ECC_ENABLE          = 0x00010000; // E1000_PBECCSTS_ECC_ENABLE
} // namespace pbeccsts

// ════════════════════════════════════════════════════════════════
// 信号量（SWSM / SWSM2）
// ════════════════════════════════════════════════════════════════
namespace swsm {
inline constexpr u32 SMBI     = 0x00000001; // E1000_SWSM_SMBI
inline constexpr u32 SWESMBI  = 0x00000002; // E1000_SWSM_SWESMBI
inline constexpr u32 DRV_LOAD = 0x00000008; // E1000_SWSM_DRV_LOAD
inline constexpr u32 SWSM2_LOCK = 0x00000002; // E1000_SWSM2_LOCK
} // namespace swsm

// ════════════════════════════════════════════════════════════════
// 中断（ICR / IMS / ICS）
// ════════════════════════════════════════════════════════════════
namespace icr {
inline constexpr u32 TXDW        = 0x00000001; // E1000_ICR_TXDW
inline constexpr u32 LSC         = 0x00000004; // E1000_ICR_LSC
inline constexpr u32 RXSEQ       = 0x00000008; // E1000_ICR_RXSEQ
inline constexpr u32 RXDMT0      = 0x00000010; // E1000_ICR_RXDMT0
inline constexpr u32 RXO         = 0x00000040; // E1000_ICR_RXO
inline constexpr u32 RXT0        = 0x00000080; // E1000_ICR_RXT0
inline constexpr u32 MDAC        = 0x00000200; // E1000_ICR_MDAC
inline constexpr u32 ECCER       = 0x00400000; // E1000_ICR_ECCER（与 TXQ0 同位）
inline constexpr u32 SRPD        = 0x00010000; // E1000_ICR_SRPD
inline constexpr u32 ACK         = 0x00020000; // E1000_ICR_ACK
inline constexpr u32 MNG         = 0x00040000; // E1000_ICR_MNG
inline constexpr u32 RXQ0        = 0x00100000; // E1000_ICR_RXQ0
inline constexpr u32 RXQ1        = 0x00200000; // E1000_ICR_RXQ1
inline constexpr u32 TXQ0        = 0x00400000; // E1000_ICR_TXQ0
inline constexpr u32 TXQ1        = 0x00800000; // E1000_ICR_TXQ1
inline constexpr u32 OTHER       = 0x01000000; // E1000_ICR_OTHER
inline constexpr u32 INT_ASSERTED = 0x80000000; // E1000_ICR_INT_ASSERTED
} // namespace icr

namespace ims {
inline constexpr u32 TXDW   = icr::TXDW;   // E1000_IMS_TXDW
inline constexpr u32 LSC    = icr::LSC;    // E1000_IMS_LSC
inline constexpr u32 RXSEQ  = icr::RXSEQ;  // E1000_IMS_RXSEQ
inline constexpr u32 RXDMT0 = icr::RXDMT0; // E1000_IMS_RXDMT0
inline constexpr u32 RXO    = icr::RXO;    // E1000_IMS_RXO
inline constexpr u32 RXT0   = icr::RXT0;   // E1000_IMS_RXT0
inline constexpr u32 MDAC   = icr::MDAC;   // E1000_IMS_MDAC
inline constexpr u32 ECCER  = icr::ECCER;  // E1000_IMS_ECCER
inline constexpr u32 SRPD   = icr::SRPD;   // E1000_IMS_SRPD
inline constexpr u32 ACK    = icr::ACK;    // E1000_IMS_ACK
inline constexpr u32 MNG    = icr::MNG;    // E1000_IMS_MNG
inline constexpr u32 RXQ0   = icr::RXQ0;   // E1000_IMS_RXQ0
inline constexpr u32 RXQ1   = icr::RXQ1;   // E1000_IMS_RXQ1
inline constexpr u32 TXQ0   = icr::TXQ0;   // E1000_IMS_TXQ0
inline constexpr u32 TXQ1   = icr::TXQ1;   // E1000_IMS_TXQ1
inline constexpr u32 OTHER  = icr::OTHER;  // E1000_IMS_OTHER
// 组合掩码
inline constexpr u32 ENABLE_MASK = RXT0 | TXDW | RXDMT0 | RXSEQ | LSC; // E1000_IMS_ENABLE_MASK
inline constexpr u32 OTHER_MASK  = LSC | RXO | MDAC | SRPD | ACK | MNG; // E1000_IMS_OTHER_MASK
} // namespace ims

namespace ics {
inline constexpr u32 LSC    = icr::LSC;    // E1000_ICS_LSC
inline constexpr u32 RXSEQ  = icr::RXSEQ;  // E1000_ICS_RXSEQ
inline constexpr u32 RXDMT0 = icr::RXDMT0; // E1000_ICS_RXDMT0
inline constexpr u32 OTHER  = icr::OTHER;  // E1000_ICS_OTHER
} // namespace ics

// ════════════════════════════════════════════════════════════════
// TXDCTL / RXDCTL
// ════════════════════════════════════════════════════════════════
namespace txdctl {
inline constexpr u32 PTHRESH = 0x0000003F; // E1000_TXDCTL_PTHRESH
inline constexpr u32 HTHRESH = 0x00003F00; // E1000_TXDCTL_HTHRESH
inline constexpr u32 WTHRESH = 0x003F0000; // E1000_TXDCTL_WTHRESH
inline constexpr u32 GRAN    = 0x01000000; // E1000_TXDCTL_GRAN
inline constexpr u32 COUNT_DESC = 0x00400000; // E1000_TXDCTL_COUNT_DESC
inline constexpr u32 FULL_TX_DESC_WB = 0x01010000; // E1000_TXDCTL_FULL_TX_DESC_WB
inline constexpr u32 MAX_TX_DESC_PREFETCH = 0x0100001F; // E1000_TXDCTL_MAX_TX_DESC_PREFETCH
} // namespace txdctl

namespace rxdctl {
// bit24：阈值粒度 0 = cache line，1 = descriptor（ich8lan.h）
inline constexpr u32 THRESH_UNIT_DESC = 0x01000000; // E1000_RXDCTL_THRESH_UNIT_DESC
} // namespace rxdctl

// ════════════════════════════════════════════════════════════════
// 流控（FCAL/FCAH/FCT、FCRTL/FCRTH、TXCW/RXCW）
// ════════════════════════════════════════════════════════════════
namespace fc {
inline constexpr u32 ADDRESS_LOW  = 0x00C28001; // FLOW_CONTROL_ADDRESS_LOW
inline constexpr u32 ADDRESS_HIGH = 0x00000100; // FLOW_CONTROL_ADDRESS_HIGH
inline constexpr u32 TYPE         = 0x8808;     // FLOW_CONTROL_TYPE
} // namespace fc

namespace fcrtl {
inline constexpr u32 RTL  = 0x0000FFF8; // E1000_FCRTL_RTL
inline constexpr u32 XONE = 0x80000000; // E1000_FCRTL_XONE
} // namespace fcrtl

namespace fcrth {
inline constexpr u32 RTH = 0x0000FFF8; // E1000_FCRTH_RTH
} // namespace fcrth

namespace txcw {
inline constexpr u32 FD        = 0x00000020; // E1000_TXCW_FD
inline constexpr u32 PAUSE     = 0x00000080; // E1000_TXCW_PAUSE
inline constexpr u32 ASM_DIR   = 0x00000100; // E1000_TXCW_ASM_DIR
inline constexpr u32 PAUSE_MASK = 0x00000180; // E1000_TXCW_PAUSE_MASK
inline constexpr u32 ANE       = 0x80000000; // E1000_TXCW_ANE
} // namespace txcw

namespace rxcw {
inline constexpr u32 CW    = 0x0000FFFF; // E1000_RXCW_CW
inline constexpr u32 IV    = 0x08000000; // E1000_RXCW_IV
inline constexpr u32 C     = 0x20000000; // E1000_RXCW_C
inline constexpr u32 SYNCH = 0x40000000; // E1000_RXCW_SYNCH
} // namespace rxcw

// ════════════════════════════════════════════════════════════════
// 时间同步
// ════════════════════════════════════════════════════════════════
namespace tsynctxctl {
inline constexpr u32 MAX_ALLOWED_DLY_MASK = 0x0000F000; // E1000_TSYNCTXCTL_MAX_ALLOWED_DLY_MASK
inline constexpr u32 SYNC_COMP  = 0x40000000; // E1000_TSYNCTXCTL_SYNC_COMP
inline constexpr u32 START_SYNC = 0x80000000; // E1000_TSYNCTXCTL_START_SYNC
inline constexpr u32 VALID      = 0x00000001; // E1000_TSYNCTXCTL_VALID
inline constexpr u32 ENABLED    = 0x00000010; // E1000_TSYNCTXCTL_ENABLED
} // namespace tsynctxctl

namespace tsyncrxctl {
inline constexpr u32 VALID    = 0x00000001; // E1000_TSYNCRXCTL_VALID
inline constexpr u32 TYPE_MASK = 0x0000000E; // E1000_TSYNCRXCTL_TYPE_MASK
inline constexpr u32 TYPE_L2_V2    = 0x00; // E1000_TSYNCRXCTL_TYPE_L2_V2
inline constexpr u32 TYPE_L4_V1    = 0x02; // E1000_TSYNCRXCTL_TYPE_L4_V1
inline constexpr u32 TYPE_L2_L4_V2 = 0x04; // E1000_TSYNCRXCTL_TYPE_L2_L4_V2
inline constexpr u32 TYPE_ALL      = 0x08; // E1000_TSYNCRXCTL_TYPE_ALL
inline constexpr u32 TYPE_EVENT_V2 = 0x0A; // E1000_TSYNCRXCTL_TYPE_EVENT_V2
inline constexpr u32 ENABLED  = 0x00000010; // E1000_TSYNCRXCTL_ENABLED
inline constexpr u32 SYSCFI   = 0x00000020; // E1000_TSYNCRXCTL_SYSCFI
} // namespace tsyncrxctl

namespace rxmtrl {
inline constexpr u32 PTP_V1_SYNC_MESSAGE      = 0x00000000; // E1000_RXMTRL_PTP_V1_SYNC_MESSAGE
inline constexpr u32 PTP_V1_DELAY_REQ_MESSAGE = 0x00010000; // E1000_RXMTRL_PTP_V1_DELAY_REQ_MESSAGE
inline constexpr u32 PTP_V2_SYNC_MESSAGE      = 0x00000000; // E1000_RXMTRL_PTP_V2_SYNC_MESSAGE
inline constexpr u32 PTP_V2_DELAY_REQ_MESSAGE = 0x01000000; // E1000_RXMTRL_PTP_V2_DELAY_REQ_MESSAGE
} // namespace rxmtrl

namespace timinca {
inline constexpr u32 INCPERIOD_SHIFT = 24;       // E1000_TIMINCA_INCPERIOD_SHIFT
inline constexpr u32 INCVALUE_MASK   = 0x00FFFFFF; // E1000_TIMINCA_INCVALUE_MASK
} // namespace timinca

// ════════════════════════════════════════════════════════════════
// GCR（PCIe 控制）
// ════════════════════════════════════════════════════════════════
namespace gcr {
inline constexpr u32 RXD_NO_SNOOP    = 0x00000001; // E1000_GCR_RXD_NO_SNOOP
inline constexpr u32 RXDSCW_NO_SNOOP = 0x00000002; // E1000_GCR_RXDSCW_NO_SNOOP
inline constexpr u32 RXDSCR_NO_SNOOP = 0x00000004; // E1000_GCR_RXDSCR_NO_SNOOP
inline constexpr u32 TXD_NO_SNOOP    = 0x00000008; // E1000_GCR_TXD_NO_SNOOP
inline constexpr u32 TXDSCW_NO_SNOOP = 0x00000010; // E1000_GCR_TXDSCW_NO_SNOOP
inline constexpr u32 TXDSCR_NO_SNOOP = 0x00000020; // E1000_GCR_TXDSCR_NO_SNOOP
inline constexpr u32 L1_ACT_WITHOUT_L0S_RX = 0x08000000; // E1000_GCR_L1_ACT_WITHOUT_L0S_RX
// 组合值
inline constexpr u32 SNOOP_ALL = // PCIE_NO_SNOOP_ALL
    RXD_NO_SNOOP | RXDSCW_NO_SNOOP | RXDSCR_NO_SNOOP |
    TXD_NO_SNOOP | TXDSCW_NO_SNOOP | TXDSCR_NO_SNOOP;
inline constexpr u32 SNOOP_ALL_ICH8 = SNOOP_ALL; // PCIE_ICH8_SNOOP_ALL
} // namespace gcr

// ════════════════════════════════════════════════════════════════
// EECD / MDIC
// ════════════════════════════════════════════════════════════════
namespace eecd {
inline constexpr u32 SK     = 0x00000001; // E1000_EECD_SK（NVM Clock）
inline constexpr u32 CS     = 0x00000002; // E1000_EECD_CS（Chip Select）
inline constexpr u32 DI     = 0x00000004; // E1000_EECD_DI（Data In）
inline constexpr u32 DO     = 0x00000008; // E1000_EECD_DO（Data Out）
inline constexpr u32 REQ    = 0x00000040; // E1000_EECD_REQ
inline constexpr u32 GNT    = 0x00000080; // E1000_EECD_GNT
inline constexpr u32 PRES   = 0x00000100; // E1000_EECD_PRES
inline constexpr u32 SIZE   = 0x00000200; // E1000_EECD_SIZE（0=64 word / 1=256 word）
inline constexpr u32 ADDR_BITS = 0x00000400; // E1000_EECD_ADDR_BITS
inline constexpr u32 AUTO_RD = 0x00000200; // E1000_EECD_AUTO_RD（NVM Auto Read done）
inline constexpr u32 SIZE_EX_MASK = 0x00007800; // E1000_EECD_SIZE_EX_MASK
inline constexpr u32 SIZE_EX_SHIFT = 11;        // E1000_EECD_SIZE_EX_SHIFT
inline constexpr u32 FLUPD   = 0x00080000; // E1000_EECD_FLUPD
inline constexpr u32 AUPDEN  = 0x00100000; // E1000_EECD_AUPDEN
inline constexpr u32 SEC1VAL = 0x00400000; // E1000_EECD_SEC1VAL
inline constexpr u32 SEC1VAL_VALID_MASK = // E1000_EECD_SEC1VAL_VALID_MASK
    AUTO_RD | PRES;
} // namespace eecd

namespace mdic {
inline constexpr u32 REG_MASK  = 0x001F0000; // E1000_MDIC_REG_MASK
inline constexpr u32 REG_SHIFT = 16;         // E1000_MDIC_REG_SHIFT
inline constexpr u32 PHY_SHIFT = 21;         // E1000_MDIC_PHY_SHIFT
inline constexpr u32 OP_WRITE  = 0x04000000; // E1000_MDIC_OP_WRITE
inline constexpr u32 OP_READ   = 0x08000000; // E1000_MDIC_OP_READ
inline constexpr u32 READY     = 0x10000000; // E1000_MDIC_READY
inline constexpr u32 ERROR     = 0x40000000; // E1000_MDIC_ERROR
} // namespace mdic

// ════════════════════════════════════════════════════════════════
// 管理引擎 / 固件邮箱
// ════════════════════════════════════════════════════════════════
namespace factps {
inline constexpr u32 MNGCG = 0x20000000; // E1000_FACTPS_MNGCG
} // namespace factps

namespace fwsm {
inline constexpr u32 MODE_MASK  = 0x0000000E; // E1000_FWSM_MODE_MASK
inline constexpr u32 MODE_SHIFT = 1;          // E1000_FWSM_MODE_SHIFT
inline constexpr u32 IAMT_MODE  = 0x00000003; // E1000_MNG_IAMT_MODE
inline constexpr u32 IAMT_MODE_ICH = 0x00000002; // E1000_ICH_MNG_IAMT_MODE
inline constexpr u32 RSPCIPHY   = 0x00000040; // E1000_ICH_FWSM_RSPCIPHY
inline constexpr u32 FW_VALID   = 0x00008000; // E1000_ICH_FWSM_FW_VALID
inline constexpr u32 PCIM2PCI   = 0x01000000; // E1000_ICH_FWSM_PCIM2PCI
inline constexpr u32 WLOCK_MAC_MASK  = 0x00000380; // E1000_FWSM_WLOCK_MAC_MASK
inline constexpr u32 WLOCK_MAC_SHIFT = 7;          // E1000_FWSM_WLOCK_MAC_SHIFT
inline constexpr u32 ULP_CFG_DONE = 0x00000400;    // E1000_FWSM_ULP_CFG_DONE
} // namespace fwsm

namespace exfwsm {
inline constexpr u32 DPG_EXIT_DONE = 0x00000001; // E1000_EXFWSM_DPG_EXIT_DONE
} // namespace exfwsm

namespace hicr {
inline constexpr u32 EN              = 0x01; // E1000_HICR_EN（RO）
inline constexpr u32 C               = 0x02; // E1000_HICR_C
inline constexpr u32 SV              = 0x04; // E1000_HICR_SV
inline constexpr u32 FW_RESET_ENABLE = 0x40; // E1000_HICR_FW_RESET_ENABLE
inline constexpr u32 FW_RESET        = 0x80; // E1000_HICR_FW_RESET
} // namespace hicr

// ════════════════════════════════════════════════════════════════
// VFTA（VLAN 过滤表编码）
// ════════════════════════════════════════════════════════════════
namespace vfta {
inline constexpr u32 TABLE_SIZE = 128; // E1000_VLAN_FILTER_TBL_SIZE（4096 bits）
inline constexpr u32 ENTRY_SHIFT = 5;  // E1000_VFTA_ENTRY_SHIFT
inline constexpr u32 ENTRY_MASK  = 0x7F; // E1000_VFTA_ENTRY_MASK
inline constexpr u32 ENTRY_BIT_SHIFT_MASK = 0x1F; // E1000_VFTA_ENTRY_BIT_SHIFT_MASK
} // namespace vfta

// ════════════════════════════════════════════════════════════════
// 接收地址（RA / RAR）
// ════════════════════════════════════════════════════════════════
namespace ra {
inline constexpr u32 RAR_ENTRIES      = 15;         // E1000_RAR_ENTRIES
inline constexpr u32 RAH_AV           = 0x80000000; // E1000_RAH_AV
inline constexpr u32 RAL_MAC_ADDR_LEN = 4;          // E1000_RAL_MAC_ADDR_LEN
inline constexpr u32 RAH_MAC_ADDR_LEN = 2;          // E1000_RAH_MAC_ADDR_LEN
// 家族专属 RAR 数量（ich8lan.h）
inline constexpr u32 ICH_RAR_ENTRIES     = 7;  // E1000_ICH_RAR_ENTRIES
inline constexpr u32 PCH2_RAR_ENTRIES    = 5;  // E1000_PCH2_RAR_ENTRIES（RAR[0], SHRA[0-3]）
inline constexpr u32 PCH_LPT_RAR_ENTRIES = 12; // E1000_PCH_LPT_RAR_ENTRIES（RAR[0], SHRA[0-10]）
} // namespace ra

// ════════════════════════════════════════════════════════════════
// 家族专属：82571 / ich8lan
// ════════════════════════════════════════════════════════════════
namespace eiac {
inline constexpr u32 MASK_82574 = 0x01F00000; // E1000_EIAC_MASK_82574
} // namespace eiac

namespace ivar {
inline constexpr u32 INT_ALLOC_VALID = 0x8; // E1000_IVAR_INT_ALLOC_VALID
} // namespace ivar

namespace tarc {
inline constexpr u32 CB_MULTIQ_3_REQ = 0x30000000; // E1000_TARC0_CB_MULTIQ_3_REQ
inline constexpr u32 CB_MULTIQ_2_REQ = 0x20000000; // E1000_TARC0_CB_MULTIQ_2_REQ
} // namespace tarc

namespace h2me {
inline constexpr u32 START_DPG        = 0x00000001; // E1000_H2ME_START_DPG
inline constexpr u32 EXIT_DPG         = 0x00000002; // E1000_H2ME_EXIT_DPG
inline constexpr u32 ULP              = 0x00000800; // E1000_H2ME_ULP
inline constexpr u32 ENFORCE_SETTINGS = 0x00001000; // E1000_H2ME_ENFORCE_SETTINGS
} // namespace h2me

namespace strap {
inline constexpr u32 SMBUS_ADDRESS_MASK  = 0x00FE0000; // E1000_STRAP_SMBUS_ADDRESS_MASK
inline constexpr u32 SMBUS_ADDRESS_SHIFT = 17;         // E1000_STRAP_SMBUS_ADDRESS_SHIFT
inline constexpr u32 SMT_FREQ_MASK       = 0x00003000; // E1000_STRAP_SMT_FREQ_MASK
inline constexpr u32 SMT_FREQ_SHIFT      = 12;         // E1000_STRAP_SMT_FREQ_SHIFT
} // namespace strap

// FEXT / FEXTNVM 系列（ICH/PCH）
namespace fext {
inline constexpr u32 PHY_CABLE_DISCONNECTED = 0x00000004; // E1000_FEXT_PHY_CABLE_DISCONNECTED
} // namespace fext

namespace fextnvm {
inline constexpr u32 SW_CONFIG       = 1;          // E1000_FEXTNVM_SW_CONFIG
inline constexpr u32 SW_CONFIG_ICH8M = (1u << 27); // E1000_FEXTNVM_SW_CONFIG_ICH8M
} // namespace fextnvm

namespace fextnvm3 {
inline constexpr u32 PHY_CFG_COUNTER_MASK  = 0x0C000000; // E1000_FEXTNVM3_PHY_CFG_COUNTER_MASK
inline constexpr u32 PHY_CFG_COUNTER_50MSEC = 0x08000000; // E1000_FEXTNVM3_PHY_CFG_COUNTER_50MSEC
} // namespace fextnvm3

namespace fextnvm4 {
inline constexpr u32 BEACON_DURATION_MASK   = 0x7; // E1000_FEXTNVM4_BEACON_DURATION_MASK
inline constexpr u32 BEACON_DURATION_8USEC  = 0x7; // E1000_FEXTNVM4_BEACON_DURATION_8USEC
inline constexpr u32 BEACON_DURATION_16USEC = 0x3; // E1000_FEXTNVM4_BEACON_DURATION_16USEC
} // namespace fextnvm4

namespace fextnvm6 {
inline constexpr u32 REQ_PLL_CLK = 0x00000100; // E1000_FEXTNVM6_REQ_PLL_CLK
inline constexpr u32 ENABLE_K1_ENTRY_CONDITION = 0x00000200; // E1000_FEXTNVM6_ENABLE_K1_ENTRY_CONDITION
inline constexpr u32 K1_OFF_ENABLE = 0x80000000; // E1000_FEXTNVM6_K1_OFF_ENABLE
} // namespace fextnvm6

namespace fextnvm7 {
inline constexpr u32 DISABLE_PB_READ  = 0x00040000; // E1000_FEXTNVM7_DISABLE_PB_READ
inline constexpr u32 SIDE_CLK_UNGATE  = 0x00000004; // E1000_FEXTNVM7_SIDE_CLK_UNGATE
inline constexpr u32 DISABLE_SMB_PERST = 0x00000020; // E1000_FEXTNVM7_DISABLE_SMB_PERST
} // namespace fextnvm7

namespace fextnvm9 {
inline constexpr u32 IOSFSB_CLKGATE_DIS = 0x00000800; // E1000_FEXTNVM9_IOSFSB_CLKGATE_DIS
inline constexpr u32 IOSFSB_CLKREQ_DIS  = 0x00001000; // E1000_FEXTNVM9_IOSFSB_CLKREQ_DIS
} // namespace fextnvm9

namespace fextnvm11 {
inline constexpr u32 DISABLE_PB_READ  = 0x00000200; // E1000_FEXTNVM11_DISABLE_PB_READ
inline constexpr u32 DISABLE_MULR_FIX = 0x00002000; // E1000_FEXTNVM11_DISABLE_MULR_FIX
} // namespace fextnvm11

// ════════════════════════════════════════════════════════════════
// LTR（Latency Tolerance Reporting，PCH）
// ════════════════════════════════════════════════════════════════
namespace ltrv {
inline constexpr u32 VALUE_MASK     = 0x000003FF; // E1000_LTRV_VALUE_MASK
inline constexpr u32 SCALE_MAX      = 5;          // E1000_LTRV_SCALE_MAX
inline constexpr u32 SCALE_FACTOR   = 5;          // E1000_LTRV_SCALE_FACTOR
inline constexpr u32 SCALE_SHIFT    = 10;         // E1000_LTRV_SCALE_SHIFT
inline constexpr u32 SCALE_MASK     = 0x00001C00; // E1000_LTRV_SCALE_MASK
inline constexpr u32 REQ_SHIFT      = 15;         // E1000_LTRV_REQ_SHIFT
inline constexpr u32 NOSNOOP_SHIFT  = 16;         // E1000_LTRV_NOSNOOP_SHIFT
inline constexpr u32 SEND           = (1u << 30); // E1000_LTRV_SEND
} // namespace ltrv

// ════════════════════════════════════════════════════════════════
// 编译期抽查（位位置与 Linux 一致）
// ════════════════════════════════════════════════════════════════
static_assert(ctrl::RST == 0x04000000u);
static_assert(ctrl::SLU == 0x00000040u);
static_assert(ctrl::PHY_RST == 0x80000000u);
static_assert(status::LU == 0x2u);
static_assert(rctl::EN == 0x2u);
static_assert(rctl::BAM == 0x8000u);
static_assert(tctl::EN == 0x2u);
static_assert(icr::LSC == 0x4u);
static_assert(icr::INT_ASSERTED == 0x80000000u);
static_assert(ims::ENABLE_MASK == (0x80u | 0x1u | 0x10u | 0x8u | 0x4u));
static_assert(gcr::SNOOP_ALL == 0x3Fu);
static_assert(eecd::PRES == 0x100u);
static_assert(mdic::READY == 0x10000000u);
static_assert(fwsm::MODE_MASK == 0xEu);
static_assert(ra::RAH_AV == 0x80000000u);
static_assert(ltrv::SEND == 0x40000000u);

} // namespace bits
} // namespace e1000e_abi
