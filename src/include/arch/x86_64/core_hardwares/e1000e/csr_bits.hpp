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
#include <stdint.h>

namespace e1000e_abi {
namespace bits {

// ════════════════════════════════════════════════════════════════
// 唤醒（WUC / WUFC / WUS）
// ════════════════════════════════════════════════════════════════
namespace wuc {
inline constexpr uint32_t APME       = 0x00000001; // E1000_WUC_APME（APM Enable）
inline constexpr uint32_t PME_EN     = 0x00000002; // E1000_WUC_PME_EN
inline constexpr uint32_t PME_STATUS = 0x00000004; // E1000_WUC_PME_STATUS
inline constexpr uint32_t APMPME     = 0x00000008; // E1000_WUC_APMPME
inline constexpr uint32_t PHY_WAKE   = 0x00000100; // E1000_WUC_PHY_WAKE
} // namespace wuc

namespace wufc {
inline constexpr uint32_t LNKC = 0x00000001; // E1000_WUFC_LNKC
inline constexpr uint32_t MAG  = 0x00000002; // E1000_WUFC_MAG
inline constexpr uint32_t EX   = 0x00000004; // E1000_WUFC_EX
inline constexpr uint32_t MC   = 0x00000008; // E1000_WUFC_MC
inline constexpr uint32_t BC   = 0x00000010; // E1000_WUFC_BC
inline constexpr uint32_t ARP  = 0x00000020; // E1000_WUFC_ARP
} // namespace wufc

namespace wus {
inline constexpr uint32_t LNKC = wufc::LNKC; // E1000_WUS_LNKC
inline constexpr uint32_t MAG  = wufc::MAG;  // E1000_WUS_MAG
inline constexpr uint32_t EX   = wufc::EX;   // E1000_WUS_EX
inline constexpr uint32_t MC   = wufc::MC;   // E1000_WUS_MC
inline constexpr uint32_t BC   = wufc::BC;   // E1000_WUS_BC
} // namespace wus

// ════════════════════════════════════════════════════════════════
// CTRL_EXT
// ════════════════════════════════════════════════════════════════
namespace ctrl_ext {
inline constexpr uint32_t LPCD           = 0x00000004; // E1000_CTRL_EXT_LPCD
inline constexpr uint32_t DPG_EN         = 0x00000008; // E1000_CTRL_EXT_DPG_EN
inline constexpr uint32_t SDP3_DATA      = 0x00000080; // E1000_CTRL_EXT_SDP3_DATA
inline constexpr uint32_t FORCE_SMBUS    = 0x00000800; // E1000_CTRL_EXT_FORCE_SMBUS
inline constexpr uint32_t LSECCK         = 0x00001000; // E1000_CTRL_EXT_LSECCK
inline constexpr uint32_t EE_RST         = 0x00002000; // E1000_CTRL_EXT_EE_RST
inline constexpr uint32_t SPD_BYPS       = 0x00008000; // E1000_CTRL_EXT_SPD_BYPS
inline constexpr uint32_t RO_DIS         = 0x00020000; // E1000_CTRL_EXT_RO_DIS
inline constexpr uint32_t PHYPDEN        = 0x00100000; // E1000_CTRL_EXT_PHYPDEN
inline constexpr uint32_t DMA_DYN_CLK_EN = 0x00080000; // E1000_CTRL_EXT_DMA_DYN_CLK_EN
inline constexpr uint32_t LINK_MODE_MASK = 0x00C00000; // E1000_CTRL_EXT_LINK_MODE_MASK
inline constexpr uint32_t LINK_MODE_PCIE_SERDES = 0x00C00000; // E1000_CTRL_EXT_LINK_MODE_PCIE_SERDES
inline constexpr uint32_t EIAME          = 0x01000000; // E1000_CTRL_EXT_EIAME
inline constexpr uint32_t IAME           = 0x08000000; // E1000_CTRL_EXT_IAME
inline constexpr uint32_t DRV_LOAD       = 0x10000000; // E1000_CTRL_EXT_DRV_LOAD
inline constexpr uint32_t PBA_CLR        = 0x80000000; // E1000_CTRL_EXT_PBA_CLR
inline constexpr uint32_t NVMVS          = 0x00000003; // E1000_CTRL_EXT_NVMVS（ich8lan.h）
} // namespace ctrl_ext

// ════════════════════════════════════════════════════════════════
// MRQC（RSS）
// ════════════════════════════════════════════════════════════════
namespace mrqc {
inline constexpr uint32_t RSS_FIELD_MASK        = 0xFFFF0000; // E1000_MRQC_RSS_FIELD_MASK
inline constexpr uint32_t RSS_FIELD_IPV4_TCP    = 0x00010000; // E1000_MRQC_RSS_FIELD_IPV4_TCP
inline constexpr uint32_t RSS_FIELD_IPV4        = 0x00020000; // E1000_MRQC_RSS_FIELD_IPV4
inline constexpr uint32_t RSS_FIELD_IPV6_TCP_EX = 0x00040000; // E1000_MRQC_RSS_FIELD_IPV6_TCP_EX
inline constexpr uint32_t RSS_FIELD_IPV6        = 0x00100000; // E1000_MRQC_RSS_FIELD_IPV6
inline constexpr uint32_t RSS_FIELD_IPV6_TCP    = 0x00200000; // E1000_MRQC_RSS_FIELD_IPV6_TCP
} // namespace mrqc

// ════════════════════════════════════════════════════════════════
// 管理（MANC / MANC2H / MDEF）
// ════════════════════════════════════════════════════════════════
namespace manc {
inline constexpr uint32_t SMBUS_EN          = 0x00000001; // E1000_MANC_SMBUS_EN - RO
inline constexpr uint32_t ASF_EN            = 0x00000002; // E1000_MANC_ASF_EN - RO
inline constexpr uint32_t ARP_EN            = 0x00002000; // E1000_MANC_ARP_EN
inline constexpr uint32_t RCV_TCO_EN        = 0x00020000; // E1000_MANC_RCV_TCO_EN
inline constexpr uint32_t BLK_PHY_RST_ON_IDE = 0x00040000; // E1000_MANC_BLK_PHY_RST_ON_IDE
inline constexpr uint32_t EN_MAC_ADDR_FILTER = 0x00100000; // E1000_MANC_EN_MAC_ADDR_FILTER
inline constexpr uint32_t EN_MNG2HOST       = 0x00200000; // E1000_MANC_EN_MNG2HOST
} // namespace manc

namespace manc2h {
inline constexpr uint32_t PORT_623 = 0x00000020; // E1000_MANC2H_PORT_623（port 0x26f）
inline constexpr uint32_t PORT_664 = 0x00000040; // E1000_MANC2H_PORT_664（port 0x298）
} // namespace manc2h

namespace mdef {
inline constexpr uint32_t PORT_623 = 0x00000800; // E1000_MDEF_PORT_623
inline constexpr uint32_t PORT_664 = 0x00000400; // E1000_MDEF_PORT_664
} // namespace mdef

// ════════════════════════════════════════════════════════════════
// RCTL
// ════════════════════════════════════════════════════════════════
namespace rctl {
inline constexpr uint32_t EN        = 0x00000002; // E1000_RCTL_EN
inline constexpr uint32_t SBP       = 0x00000004; // E1000_RCTL_SBP（store bad packet）
inline constexpr uint32_t UPE       = 0x00000008; // E1000_RCTL_UPE
inline constexpr uint32_t MPE       = 0x00000010; // E1000_RCTL_MPE
inline constexpr uint32_t LPE       = 0x00000020; // E1000_RCTL_LPE
inline constexpr uint32_t LBM_NO    = 0x00000000; // E1000_RCTL_LBM_NO
inline constexpr uint32_t LBM_MAC   = 0x00000040; // E1000_RCTL_LBM_MAC
inline constexpr uint32_t LBM_TCVR  = 0x000000C0; // E1000_RCTL_LBM_TCVR
inline constexpr uint32_t DTYP_PS   = 0x00000400; // E1000_RCTL_DTYP_PS
inline constexpr uint32_t RDMTS_HALF = 0x00000000; // E1000_RCTL_RDMTS_HALF
inline constexpr uint32_t RDMTS_HEX  = 0x00010000; // E1000_RCTL_RDMTS_HEX
inline constexpr uint32_t MO_SHIFT  = 12;         // E1000_RCTL_MO_SHIFT
inline constexpr uint32_t MO_3      = 0x00003000; // E1000_RCTL_MO_3
inline constexpr uint32_t BAM       = 0x00008000; // E1000_RCTL_BAM
// BSEX = 0 时的缓冲尺寸编码
inline constexpr uint32_t SZ_2048   = 0x00000000; // E1000_RCTL_SZ_2048
inline constexpr uint32_t SZ_1024   = 0x00010000; // E1000_RCTL_SZ_1024
inline constexpr uint32_t SZ_512    = 0x00020000; // E1000_RCTL_SZ_512
inline constexpr uint32_t SZ_256    = 0x00030000; // E1000_RCTL_SZ_256
// BSEX = 1 时的缓冲尺寸编码
inline constexpr uint32_t SZ_16384  = 0x00010000; // E1000_RCTL_SZ_16384
inline constexpr uint32_t SZ_8192   = 0x00020000; // E1000_RCTL_SZ_8192
inline constexpr uint32_t SZ_4096   = 0x00030000; // E1000_RCTL_SZ_4096
inline constexpr uint32_t VFE       = 0x00040000; // E1000_RCTL_VFE
inline constexpr uint32_t CFIEN     = 0x00080000; // E1000_RCTL_CFIEN
inline constexpr uint32_t CFI       = 0x00100000; // E1000_RCTL_CFI
inline constexpr uint32_t DPF       = 0x00400000; // E1000_RCTL_DPF
inline constexpr uint32_t PMCF      = 0x00800000; // E1000_RCTL_PMCF
inline constexpr uint32_t BSEX      = 0x02000000; // E1000_RCTL_BSEX
inline constexpr uint32_t SECRC     = 0x04000000; // E1000_RCTL_SECRC
// LPE=1 时允许的最大帧长（E1000_MAX_JUMBO_FRAME_SIZE）。
inline constexpr uint32_t MAX_JUMBO_FRAME_SIZE = 0x3F00; // MAX_JUMBO_FRAME_SIZE
} // namespace rctl

// ════════════════════════════════════════════════════════════════
// PSRCTL（packet split 缓冲尺寸）
// ════════════════════════════════════════════════════════════════
namespace psrctl {
inline constexpr uint32_t BSIZE0_MASK  = 0x0000007F; // E1000_PSRCTL_BSIZE0_MASK
inline constexpr uint32_t BSIZE1_MASK  = 0x00003F00; // E1000_PSRCTL_BSIZE1_MASK
inline constexpr uint32_t BSIZE2_MASK  = 0x003F0000; // E1000_PSRCTL_BSIZE2_MASK
inline constexpr uint32_t BSIZE3_MASK  = 0x3F000000; // E1000_PSRCTL_BSIZE3_MASK
inline constexpr uint32_t BSIZE0_SHIFT = 7;          // E1000_PSRCTL_BSIZE0_SHIFT（右移）
inline constexpr uint32_t BSIZE1_SHIFT = 2;          // E1000_PSRCTL_BSIZE1_SHIFT（右移）
inline constexpr uint32_t BSIZE2_SHIFT = 6;          // E1000_PSRCTL_BSIZE2_SHIFT（左移）
inline constexpr uint32_t BSIZE3_SHIFT = 14;         // E1000_PSRCTL_BSIZE3_SHIFT（左移）
} // namespace psrctl

// ════════════════════════════════════════════════════════════════
// SW_FW_SYNC（软件/固件信号量位）
// ════════════════════════════════════════════════════════════════
namespace swfw {
inline constexpr uint32_t EEP_SM  = 0x1; // E1000_SWFW_EEP_SM
inline constexpr uint32_t PHY0_SM = 0x2; // E1000_SWFW_PHY0_SM
inline constexpr uint32_t PHY1_SM = 0x4; // E1000_SWFW_PHY1_SM
inline constexpr uint32_t CSR_SM  = 0x8; // E1000_SWFW_CSR_SM
} // namespace swfw

// ════════════════════════════════════════════════════════════════
// CTRL
// ════════════════════════════════════════════════════════════════
namespace ctrl {
inline constexpr uint32_t FD                 = 0x00000001; // E1000_CTRL_FD
inline constexpr uint32_t GIO_MASTER_DISABLE = 0x00000004; // E1000_CTRL_GIO_MASTER_DISABLE
inline constexpr uint32_t LRST               = 0x00000008; // E1000_CTRL_LRST
inline constexpr uint32_t ASDE               = 0x00000020; // E1000_CTRL_ASDE
inline constexpr uint32_t SLU                = 0x00000040; // E1000_CTRL_SLU
inline constexpr uint32_t ILOS               = 0x00000080; // E1000_CTRL_ILOS
inline constexpr uint32_t SPD_SEL            = 0x00000300; // E1000_CTRL_SPD_SEL
inline constexpr uint32_t SPD_10             = 0x00000000; // E1000_CTRL_SPD_10
inline constexpr uint32_t SPD_100            = 0x00000100; // E1000_CTRL_SPD_100
inline constexpr uint32_t SPD_1000           = 0x00000200; // E1000_CTRL_SPD_1000
inline constexpr uint32_t FRCSPD             = 0x00000800; // E1000_CTRL_FRCSPD
inline constexpr uint32_t FRCDPX             = 0x00001000; // E1000_CTRL_FRCDPX
inline constexpr uint32_t LANPHYPC_OVERRIDE  = 0x00010000; // E1000_CTRL_LANPHYPC_OVERRIDE
inline constexpr uint32_t LANPHYPC_VALUE     = 0x00020000; // E1000_CTRL_LANPHYPC_VALUE
inline constexpr uint32_t SWDPIN0            = 0x00040000; // E1000_CTRL_SWDPIN0
inline constexpr uint32_t MEHE               = 0x00080000; // E1000_CTRL_MEHE（与 SWDPIN1 同位）
inline constexpr uint32_t SWDPIN1            = 0x00080000; // E1000_CTRL_SWDPIN1
inline constexpr uint32_t ADVD3WUC           = 0x00100000; // E1000_CTRL_ADVD3WUC
inline constexpr uint32_t EN_PHY_PWR_MGMT    = 0x00200000; // E1000_CTRL_EN_PHY_PWR_MGMT
inline constexpr uint32_t SWDPIO0            = 0x00400000; // E1000_CTRL_SWDPIO0
inline constexpr uint32_t RST                = 0x04000000; // E1000_CTRL_RST
inline constexpr uint32_t RFCE               = 0x08000000; // E1000_CTRL_RFCE
inline constexpr uint32_t TFCE               = 0x10000000; // E1000_CTRL_TFCE
inline constexpr uint32_t VME                = 0x40000000; // E1000_CTRL_VME
inline constexpr uint32_t PHY_RST            = 0x80000000; // E1000_CTRL_PHY_RST
} // namespace ctrl

// ════════════════════════════════════════════════════════════════
// PCS（光纤/SerDes）
// ════════════════════════════════════════════════════════════════
namespace pcs_lctl {
inline constexpr uint32_t FORCE_FCTRL = 0x80; // E1000_PCS_LCTL_FORCE_FCTRL
} // namespace pcs_lctl

namespace pcs_lstat {
inline constexpr uint32_t AN_COMPLETE = 0x10000; // E1000_PCS_LSTS_AN_COMPLETE
} // namespace pcs_lstat

// ════════════════════════════════════════════════════════════════
// STATUS
// ════════════════════════════════════════════════════════════════
namespace status {
inline constexpr uint32_t FD           = 0x00000001; // E1000_STATUS_FD
inline constexpr uint32_t LU           = 0x00000002; // E1000_STATUS_LU
inline constexpr uint32_t FUNC_MASK    = 0x0000000C; // E1000_STATUS_FUNC_MASK
inline constexpr uint32_t FUNC_SHIFT   = 2;          // E1000_STATUS_FUNC_SHIFT
inline constexpr uint32_t FUNC_1       = 0x00000004; // E1000_STATUS_FUNC_1
inline constexpr uint32_t TXOFF        = 0x00000010; // E1000_STATUS_TXOFF
inline constexpr uint32_t SPEED_MASK   = 0x000000C0; // E1000_STATUS_SPEED_MASK
inline constexpr uint32_t SPEED_10     = 0x00000000; // E1000_STATUS_SPEED_10
inline constexpr uint32_t SPEED_100    = 0x00000040; // E1000_STATUS_SPEED_100
inline constexpr uint32_t SPEED_1000   = 0x00000080; // E1000_STATUS_SPEED_1000
inline constexpr uint32_t LAN_INIT_DONE = 0x00000200; // E1000_STATUS_LAN_INIT_DONE
inline constexpr uint32_t PHYRA        = 0x00000400; // E1000_STATUS_PHYRA
inline constexpr uint32_t GIO_MASTER_ENABLE = 0x00080000; // E1000_STATUS_GIO_MASTER_ENABLE
inline constexpr uint32_t PCIM_STATE   = 0x40000000; // E1000_STATUS_PCIM_STATE
} // namespace status

// ════════════════════════════════════════════════════════════════
// LEDCTL / PHY_CTRL
// ════════════════════════════════════════════════════════════════
namespace ledctl {
inline constexpr uint32_t LED0_MODE_MASK = 0x0000000F; // E1000_LEDCTL_LED0_MODE_MASK
inline constexpr uint32_t LED0_MODE_SHIFT = 0;         // E1000_LEDCTL_LED0_MODE_SHIFT
inline constexpr uint32_t LED0_IVRT      = 0x00000040; // E1000_LEDCTL_LED0_IVRT
inline constexpr uint32_t LED0_BLINK     = 0x00000080; // E1000_LEDCTL_LED0_BLINK
inline constexpr uint32_t MODE_LINK_UP   = 0x2;        // E1000_LEDCTL_MODE_LINK_UP
inline constexpr uint32_t MODE_LED_ON    = 0xE;        // E1000_LEDCTL_MODE_LED_ON
inline constexpr uint32_t MODE_LED_OFF   = 0xF;        // E1000_LEDCTL_MODE_LED_OFF
} // namespace ledctl

namespace phy_ctrl {
inline constexpr uint32_t LED0_MODE_MASK = 0x00000007; // E1000_PHY_LED0_MODE_MASK
inline constexpr uint32_t LED0_IVRT      = 0x00000008; // E1000_PHY_LED0_IVRT
inline constexpr uint32_t LED0_MASK      = 0x0000001F; // E1000_PHY_LED0_MASK
inline constexpr uint32_t D0A_LPLU       = 0x00000002; // E1000_PHY_CTRL_D0A_LPLU
inline constexpr uint32_t NOND0A_LPLU    = 0x00000004; // E1000_PHY_CTRL_NOND0A_LPLU
inline constexpr uint32_t NOND0A_GBE_DISABLE = 0x00000008; // E1000_PHY_CTRL_NOND0A_GBE_DISABLE
inline constexpr uint32_t GBE_DISABLE    = 0x00000040; // E1000_PHY_CTRL_GBE_DISABLE
} // namespace phy_ctrl

// ════════════════════════════════════════════════════════════════
// TCTL / TCTL_EXT / TIPG
// ════════════════════════════════════════════════════════════════
namespace tctl {
inline constexpr uint32_t EN      = 0x00000002; // E1000_TCTL_EN
inline constexpr uint32_t PSP     = 0x00000008; // E1000_TCTL_PSP
inline constexpr uint32_t CT      = 0x00000FF0; // E1000_TCTL_CT
inline constexpr uint32_t COLD    = 0x003FF000; // E1000_TCTL_COLD
inline constexpr uint32_t RTLC    = 0x01000000; // E1000_TCTL_RTLC
inline constexpr uint32_t MULR    = 0x10000000; // E1000_TCTL_MULR
// 字段取值（写 CT/COLD 时的推荐值）
inline constexpr uint32_t COLLISION_THRESHOLD = 15; // E1000_COLLISION_THRESHOLD
inline constexpr uint32_t CT_SHIFT           = 4;  // E1000_CT_SHIFT
inline constexpr uint32_t COLLISION_DISTANCE = 63; // E1000_COLLISION_DISTANCE
inline constexpr uint32_t COLD_SHIFT         = 12; // E1000_COLD_SHIFT
} // namespace tctl

namespace tctl_ext {
// 80003ES2LAN 的 GCEX（Gig Carry Extend Padding）字段
inline constexpr uint32_t GCEX_MASK = 0x000FFC00; // E1000_TCTL_EXT_GCEX_MASK
inline constexpr uint32_t GCEX_80003ES2LAN_DEFAULT = 0x00010000; // DEFAULT_TCTL_EXT_GCEX_80003ES2LAN
} // namespace tctl_ext

namespace tipg {
inline constexpr uint32_t IPGT_MASK   = 0x000003FF; // E1000_TIPG_IPGT_MASK
inline constexpr uint32_t IPGR1_SHIFT = 10;         // E1000_TIPG_IPGR1_SHIFT
inline constexpr uint32_t IPGR2_SHIFT = 20;         // E1000_TIPG_IPGR2_SHIFT
// 字段默认值
inline constexpr uint32_t IPGT_COPPER_82543_DEFAULT = 8; // DEFAULT_82543_TIPG_IPGT_COPPER
inline constexpr uint32_t IPGR1_82543_DEFAULT       = 8; // DEFAULT_82543_TIPG_IPGR1
inline constexpr uint32_t IPGR2_82543_DEFAULT       = 6; // DEFAULT_82543_TIPG_IPGR2
inline constexpr uint32_t IPGR2_80003ES2LAN_DEFAULT = 7; // DEFAULT_80003ES2LAN_TIPG_IPGR2
inline constexpr uint32_t IPGT_1000_80003ES2LAN     = 0x8; // DEFAULT_TIPG_IPGT_1000_80003ES2LAN
inline constexpr uint32_t IPGT_10_100_80003ES2LAN   = 0x9; // DEFAULT_TIPG_IPGT_10_100_80003ES2LAN
} // namespace tipg

// ════════════════════════════════════════════════════════════════
// SCTL / RXCSUM / RFCTL
// ════════════════════════════════════════════════════════════════
namespace sctl {
inline constexpr uint32_t DISABLE_SERDES_LOOPBACK = 0x0400; // E1000_SCTL_DISABLE_SERDES_LOOPBACK
inline constexpr uint32_t ENABLE_SERDES_LOOPBACK  = 0x0410; // E1000_SCTL_ENABLE_SERDES_LOOPBACK
} // namespace sctl

namespace rxcsum {
inline constexpr uint32_t TUOFL  = 0x00000200; // E1000_RXCSUM_TUOFL
inline constexpr uint32_t IPPCSE = 0x00001000; // E1000_RXCSUM_IPPCSE
inline constexpr uint32_t PCSD   = 0x00002000; // E1000_RXCSUM_PCSD
} // namespace rxcsum

namespace rfctl {
inline constexpr uint32_t NFSW_DIS        = 0x00000040; // E1000_RFCTL_NFSW_DIS
inline constexpr uint32_t NFSR_DIS        = 0x00000080; // E1000_RFCTL_NFSR_DIS
inline constexpr uint32_t ACK_DIS         = 0x00001000; // E1000_RFCTL_ACK_DIS
inline constexpr uint32_t EXTEN           = 0x00008000; // E1000_RFCTL_EXTEN
inline constexpr uint32_t IPV6_EX_DIS     = 0x00010000; // E1000_RFCTL_IPV6_EX_DIS
inline constexpr uint32_t NEW_IPV6_EXT_DIS = 0x00020000; // E1000_RFCTL_NEW_IPV6_EXT_DIS
} // namespace rfctl

// ════════════════════════════════════════════════════════════════
// 扩展配置（EXTCNF_CTRL / EXTCNF_SIZE）
// ════════════════════════════════════════════════════════════════
namespace extcnf_ctrl {
inline constexpr uint32_t LCD_WRITE_ENABLE  = 0x00000001; // E1000_EXTCNF_CTRL_LCD_WRITE_ENABLE
inline constexpr uint32_t OEM_WRITE_ENABLE  = 0x00000008; // E1000_EXTCNF_CTRL_OEM_WRITE_ENABLE
inline constexpr uint32_t MDIO_SW_OWNERSHIP = 0x00000020; // E1000_EXTCNF_CTRL_MDIO_SW_OWNERSHIP
inline constexpr uint32_t SWFLAG            = 0x00000020; // E1000_EXTCNF_CTRL_SWFLAG（同 MDIO_SW_OWNERSHIP）
inline constexpr uint32_t GATE_PHY_CFG      = 0x00000080; // E1000_EXTCNF_CTRL_GATE_PHY_CFG
inline constexpr uint32_t EXT_CNF_POINTER_MASK  = 0x0FFF0000; // E1000_EXTCNF_CTRL_EXT_CNF_POINTER_MASK
inline constexpr uint32_t EXT_CNF_POINTER_SHIFT = 16;         // E1000_EXTCNF_CTRL_EXT_CNF_POINTER_SHIFT
} // namespace extcnf_ctrl

namespace extcnf_size {
inline constexpr uint32_t EXT_PCIE_LENGTH_MASK  = 0x00FF0000; // E1000_EXTCNF_SIZE_EXT_PCIE_LENGTH_MASK
inline constexpr uint32_t EXT_PCIE_LENGTH_SHIFT = 16;         // E1000_EXTCNF_SIZE_EXT_PCIE_LENGTH_SHIFT
} // namespace extcnf_size

// ════════════════════════════════════════════════════════════════
// 杂项寄存器
// ════════════════════════════════════════════════════════════════
namespace kabgtxd {
inline constexpr uint32_t BGSQLBIAS = 0x00050000; // E1000_KABGTXD_BGSQLBIAS
} // namespace kabgtxd

namespace lpic {
inline constexpr uint32_t LPIET_SHIFT = 24; // E1000_LPIC_LPIET_SHIFT（Low Power Idle Entry Time）
} // namespace lpic

namespace fflt_dbg {
inline constexpr uint32_t DONT_GATE_WAKE_DMA_CLK = 0x1000; // E1000_FFLT_DBG_DONT_GATE_WAKE_DMA_CLK
} // namespace fflt_dbg

namespace fextnvm12 {
inline constexpr uint32_t PHYPD_CTRL_MASK = 0x00C00000; // E1000_FEXTNVM12_PHYPD_CTRL_MASK
inline constexpr uint32_t PHYPD_CTRL_P1   = 0x00800000; // E1000_FEXTNVM12_PHYPD_CTRL_P1
} // namespace fextnvm12

// ════════════════════════════════════════════════════════════════
// PBA / PBS / ECC
// ════════════════════════════════════════════════════════════════
namespace pba {
inline constexpr uint32_t RXA_MASK = 0x0000FFFF; // E1000_PBA_RXA_MASK
inline constexpr uint32_t PBA_8K   = 0x0008;     // E1000_PBA_8K（8 KB）
inline constexpr uint32_t PBA_16K  = 0x0010;     // E1000_PBA_16K（16 KB）
inline constexpr uint32_t PBS_16K  = PBA_16K;    // E1000_PBS_16K
} // namespace pba

namespace pba_ecc {
inline constexpr uint32_t COUNTER_MASK  = 0xFFF00000; // E1000_PBA_ECC_COUNTER_MASK
inline constexpr uint32_t COUNTER_SHIFT = 20;         // E1000_PBA_ECC_COUNTER_SHIFT
inline constexpr uint32_t CORR_EN       = 0x00000001; // E1000_PBA_ECC_CORR_EN
inline constexpr uint32_t STAT_CLR      = 0x00000002; // E1000_PBA_ECC_STAT_CLR
inline constexpr uint32_t INT_EN        = 0x00000004; // E1000_PBA_ECC_INT_EN
} // namespace pba_ecc

namespace pbeccsts {
inline constexpr uint32_t CORR_ERR_CNT_MASK   = 0x000000FF; // E1000_PBECCSTS_CORR_ERR_CNT_MASK
inline constexpr uint32_t UNCORR_ERR_CNT_MASK = 0x0000FF00; // E1000_PBECCSTS_UNCORR_ERR_CNT_MASK
inline constexpr uint32_t UNCORR_ERR_CNT_SHIFT = 8;         // E1000_PBECCSTS_UNCORR_ERR_CNT_SHIFT
inline constexpr uint32_t ECC_ENABLE          = 0x00010000; // E1000_PBECCSTS_ECC_ENABLE
} // namespace pbeccsts

// ════════════════════════════════════════════════════════════════
// 信号量（SWSM / SWSM2）
// ════════════════════════════════════════════════════════════════
namespace swsm {
inline constexpr uint32_t SMBI     = 0x00000001; // E1000_SWSM_SMBI
inline constexpr uint32_t SWESMBI  = 0x00000002; // E1000_SWSM_SWESMBI
inline constexpr uint32_t DRV_LOAD = 0x00000008; // E1000_SWSM_DRV_LOAD
inline constexpr uint32_t SWSM2_LOCK = 0x00000002; // E1000_SWSM2_LOCK
} // namespace swsm

// ════════════════════════════════════════════════════════════════
// 中断（ICR / IMS / ICS）
// ════════════════════════════════════════════════════════════════
namespace icr {
inline constexpr uint32_t TXDW        = 0x00000001; // E1000_ICR_TXDW
inline constexpr uint32_t LSC         = 0x00000004; // E1000_ICR_LSC
inline constexpr uint32_t RXSEQ       = 0x00000008; // E1000_ICR_RXSEQ
inline constexpr uint32_t RXDMT0      = 0x00000010; // E1000_ICR_RXDMT0
inline constexpr uint32_t RXO         = 0x00000040; // E1000_ICR_RXO
inline constexpr uint32_t RXT0        = 0x00000080; // E1000_ICR_RXT0
inline constexpr uint32_t MDAC        = 0x00000200; // E1000_ICR_MDAC
inline constexpr uint32_t ECCER       = 0x00400000; // E1000_ICR_ECCER（与 TXQ0 同位）
inline constexpr uint32_t SRPD        = 0x00010000; // E1000_ICR_SRPD
inline constexpr uint32_t ACK         = 0x00020000; // E1000_ICR_ACK
inline constexpr uint32_t MNG         = 0x00040000; // E1000_ICR_MNG
inline constexpr uint32_t RXQ0        = 0x00100000; // E1000_ICR_RXQ0
inline constexpr uint32_t RXQ1        = 0x00200000; // E1000_ICR_RXQ1
inline constexpr uint32_t TXQ0        = 0x00400000; // E1000_ICR_TXQ0
inline constexpr uint32_t TXQ1        = 0x00800000; // E1000_ICR_TXQ1
inline constexpr uint32_t OTHER       = 0x01000000; // E1000_ICR_OTHER
inline constexpr uint32_t INT_ASSERTED = 0x80000000; // E1000_ICR_INT_ASSERTED
} // namespace icr

namespace ims {
inline constexpr uint32_t TXDW   = icr::TXDW;   // E1000_IMS_TXDW
inline constexpr uint32_t LSC    = icr::LSC;    // E1000_IMS_LSC
inline constexpr uint32_t RXSEQ  = icr::RXSEQ;  // E1000_IMS_RXSEQ
inline constexpr uint32_t RXDMT0 = icr::RXDMT0; // E1000_IMS_RXDMT0
inline constexpr uint32_t RXO    = icr::RXO;    // E1000_IMS_RXO
inline constexpr uint32_t RXT0   = icr::RXT0;   // E1000_IMS_RXT0
inline constexpr uint32_t MDAC   = icr::MDAC;   // E1000_IMS_MDAC
inline constexpr uint32_t ECCER  = icr::ECCER;  // E1000_IMS_ECCER
inline constexpr uint32_t SRPD   = icr::SRPD;   // E1000_IMS_SRPD
inline constexpr uint32_t ACK    = icr::ACK;    // E1000_IMS_ACK
inline constexpr uint32_t MNG    = icr::MNG;    // E1000_IMS_MNG
inline constexpr uint32_t RXQ0   = icr::RXQ0;   // E1000_IMS_RXQ0
inline constexpr uint32_t RXQ1   = icr::RXQ1;   // E1000_IMS_RXQ1
inline constexpr uint32_t TXQ0   = icr::TXQ0;   // E1000_IMS_TXQ0
inline constexpr uint32_t TXQ1   = icr::TXQ1;   // E1000_IMS_TXQ1
inline constexpr uint32_t OTHER  = icr::OTHER;  // E1000_IMS_OTHER
// 组合掩码
inline constexpr uint32_t ENABLE_MASK = RXT0 | TXDW | RXDMT0 | RXSEQ | LSC; // E1000_IMS_ENABLE_MASK
inline constexpr uint32_t OTHER_MASK  = LSC | RXO | MDAC | SRPD | ACK | MNG; // E1000_IMS_OTHER_MASK
} // namespace ims

namespace ics {
inline constexpr uint32_t LSC    = icr::LSC;    // E1000_ICS_LSC
inline constexpr uint32_t RXSEQ  = icr::RXSEQ;  // E1000_ICS_RXSEQ
inline constexpr uint32_t RXDMT0 = icr::RXDMT0; // E1000_ICS_RXDMT0
inline constexpr uint32_t OTHER  = icr::OTHER;  // E1000_ICS_OTHER
} // namespace ics

// ════════════════════════════════════════════════════════════════
// TXDCTL / RXDCTL
// ════════════════════════════════════════════════════════════════
namespace txdctl {
inline constexpr uint32_t PTHRESH = 0x0000003F; // E1000_TXDCTL_PTHRESH
inline constexpr uint32_t HTHRESH = 0x00003F00; // E1000_TXDCTL_HTHRESH
inline constexpr uint32_t WTHRESH = 0x003F0000; // E1000_TXDCTL_WTHRESH
inline constexpr uint32_t GRAN    = 0x01000000; // E1000_TXDCTL_GRAN
inline constexpr uint32_t COUNT_DESC = 0x00400000; // E1000_TXDCTL_COUNT_DESC
inline constexpr uint32_t FULL_TX_DESC_WB = 0x01010000; // E1000_TXDCTL_FULL_TX_DESC_WB
inline constexpr uint32_t MAX_TX_DESC_PREFETCH = 0x0100001F; // E1000_TXDCTL_MAX_TX_DESC_PREFETCH
} // namespace txdctl

namespace rxdctl {
// bit24：阈值粒度 0 = cache line，1 = descriptor（ich8lan.h）
inline constexpr uint32_t THRESH_UNIT_DESC = 0x01000000; // E1000_RXDCTL_THRESH_UNIT_DESC
} // namespace rxdctl

// ════════════════════════════════════════════════════════════════
// 流控（FCAL/FCAH/FCT、FCRTL/FCRTH、TXCW/RXCW）
// ════════════════════════════════════════════════════════════════
namespace fc {
inline constexpr uint32_t ADDRESS_LOW  = 0x00C28001; // FLOW_CONTROL_ADDRESS_LOW
inline constexpr uint32_t ADDRESS_HIGH = 0x00000100; // FLOW_CONTROL_ADDRESS_HIGH
inline constexpr uint32_t TYPE         = 0x8808;     // FLOW_CONTROL_TYPE
} // namespace fc

namespace fcrtl {
inline constexpr uint32_t RTL  = 0x0000FFF8; // E1000_FCRTL_RTL
inline constexpr uint32_t XONE = 0x80000000; // E1000_FCRTL_XONE
} // namespace fcrtl

namespace fcrth {
inline constexpr uint32_t RTH = 0x0000FFF8; // E1000_FCRTH_RTH
} // namespace fcrth

namespace txcw {
inline constexpr uint32_t FD        = 0x00000020; // E1000_TXCW_FD
inline constexpr uint32_t PAUSE     = 0x00000080; // E1000_TXCW_PAUSE
inline constexpr uint32_t ASM_DIR   = 0x00000100; // E1000_TXCW_ASM_DIR
inline constexpr uint32_t PAUSE_MASK = 0x00000180; // E1000_TXCW_PAUSE_MASK
inline constexpr uint32_t ANE       = 0x80000000; // E1000_TXCW_ANE
} // namespace txcw

namespace rxcw {
inline constexpr uint32_t CW    = 0x0000FFFF; // E1000_RXCW_CW
inline constexpr uint32_t IV    = 0x08000000; // E1000_RXCW_IV
inline constexpr uint32_t C     = 0x20000000; // E1000_RXCW_C
inline constexpr uint32_t SYNCH = 0x40000000; // E1000_RXCW_SYNCH
} // namespace rxcw

// ════════════════════════════════════════════════════════════════
// 时间同步
// ════════════════════════════════════════════════════════════════
namespace tsynctxctl {
inline constexpr uint32_t MAX_ALLOWED_DLY_MASK = 0x0000F000; // E1000_TSYNCTXCTL_MAX_ALLOWED_DLY_MASK
inline constexpr uint32_t SYNC_COMP  = 0x40000000; // E1000_TSYNCTXCTL_SYNC_COMP
inline constexpr uint32_t START_SYNC = 0x80000000; // E1000_TSYNCTXCTL_START_SYNC
inline constexpr uint32_t VALID      = 0x00000001; // E1000_TSYNCTXCTL_VALID
inline constexpr uint32_t ENABLED    = 0x00000010; // E1000_TSYNCTXCTL_ENABLED
} // namespace tsynctxctl

namespace tsyncrxctl {
inline constexpr uint32_t VALID    = 0x00000001; // E1000_TSYNCRXCTL_VALID
inline constexpr uint32_t TYPE_MASK = 0x0000000E; // E1000_TSYNCRXCTL_TYPE_MASK
inline constexpr uint32_t TYPE_L2_V2    = 0x00; // E1000_TSYNCRXCTL_TYPE_L2_V2
inline constexpr uint32_t TYPE_L4_V1    = 0x02; // E1000_TSYNCRXCTL_TYPE_L4_V1
inline constexpr uint32_t TYPE_L2_L4_V2 = 0x04; // E1000_TSYNCRXCTL_TYPE_L2_L4_V2
inline constexpr uint32_t TYPE_ALL      = 0x08; // E1000_TSYNCRXCTL_TYPE_ALL
inline constexpr uint32_t TYPE_EVENT_V2 = 0x0A; // E1000_TSYNCRXCTL_TYPE_EVENT_V2
inline constexpr uint32_t ENABLED  = 0x00000010; // E1000_TSYNCRXCTL_ENABLED
inline constexpr uint32_t SYSCFI   = 0x00000020; // E1000_TSYNCRXCTL_SYSCFI
} // namespace tsyncrxctl

namespace rxmtrl {
inline constexpr uint32_t PTP_V1_SYNC_MESSAGE      = 0x00000000; // E1000_RXMTRL_PTP_V1_SYNC_MESSAGE
inline constexpr uint32_t PTP_V1_DELAY_REQ_MESSAGE = 0x00010000; // E1000_RXMTRL_PTP_V1_DELAY_REQ_MESSAGE
inline constexpr uint32_t PTP_V2_SYNC_MESSAGE      = 0x00000000; // E1000_RXMTRL_PTP_V2_SYNC_MESSAGE
inline constexpr uint32_t PTP_V2_DELAY_REQ_MESSAGE = 0x01000000; // E1000_RXMTRL_PTP_V2_DELAY_REQ_MESSAGE
} // namespace rxmtrl

namespace timinca {
inline constexpr uint32_t INCPERIOD_SHIFT = 24;       // E1000_TIMINCA_INCPERIOD_SHIFT
inline constexpr uint32_t INCVALUE_MASK   = 0x00FFFFFF; // E1000_TIMINCA_INCVALUE_MASK
} // namespace timinca

// ════════════════════════════════════════════════════════════════
// GCR（PCIe 控制）
// ════════════════════════════════════════════════════════════════
namespace gcr {
inline constexpr uint32_t RXD_NO_SNOOP    = 0x00000001; // E1000_GCR_RXD_NO_SNOOP
inline constexpr uint32_t RXDSCW_NO_SNOOP = 0x00000002; // E1000_GCR_RXDSCW_NO_SNOOP
inline constexpr uint32_t RXDSCR_NO_SNOOP = 0x00000004; // E1000_GCR_RXDSCR_NO_SNOOP
inline constexpr uint32_t TXD_NO_SNOOP    = 0x00000008; // E1000_GCR_TXD_NO_SNOOP
inline constexpr uint32_t TXDSCW_NO_SNOOP = 0x00000010; // E1000_GCR_TXDSCW_NO_SNOOP
inline constexpr uint32_t TXDSCR_NO_SNOOP = 0x00000020; // E1000_GCR_TXDSCR_NO_SNOOP
inline constexpr uint32_t L1_ACT_WITHOUT_L0S_RX = 0x08000000; // E1000_GCR_L1_ACT_WITHOUT_L0S_RX
// 组合值
inline constexpr uint32_t SNOOP_ALL = // PCIE_NO_SNOOP_ALL
    RXD_NO_SNOOP | RXDSCW_NO_SNOOP | RXDSCR_NO_SNOOP |
    TXD_NO_SNOOP | TXDSCW_NO_SNOOP | TXDSCR_NO_SNOOP;
inline constexpr uint32_t SNOOP_ALL_ICH8 = SNOOP_ALL; // PCIE_ICH8_SNOOP_ALL
} // namespace gcr

// ════════════════════════════════════════════════════════════════
// EECD / MDIC
// ════════════════════════════════════════════════════════════════
namespace eecd {
inline constexpr uint32_t SK     = 0x00000001; // E1000_EECD_SK（NVM Clock）
inline constexpr uint32_t CS     = 0x00000002; // E1000_EECD_CS（Chip Select）
inline constexpr uint32_t DI     = 0x00000004; // E1000_EECD_DI（Data In）
inline constexpr uint32_t DO     = 0x00000008; // E1000_EECD_DO（Data Out）
inline constexpr uint32_t REQ    = 0x00000040; // E1000_EECD_REQ
inline constexpr uint32_t GNT    = 0x00000080; // E1000_EECD_GNT
inline constexpr uint32_t PRES   = 0x00000100; // E1000_EECD_PRES
inline constexpr uint32_t SIZE   = 0x00000200; // E1000_EECD_SIZE（0=64 word / 1=256 word）
inline constexpr uint32_t ADDR_BITS = 0x00000400; // E1000_EECD_ADDR_BITS
inline constexpr uint32_t AUTO_RD = 0x00000200; // E1000_EECD_AUTO_RD（NVM Auto Read done）
inline constexpr uint32_t SIZE_EX_MASK = 0x00007800; // E1000_EECD_SIZE_EX_MASK
inline constexpr uint32_t SIZE_EX_SHIFT = 11;        // E1000_EECD_SIZE_EX_SHIFT
inline constexpr uint32_t FLUPD   = 0x00080000; // E1000_EECD_FLUPD
inline constexpr uint32_t AUPDEN  = 0x00100000; // E1000_EECD_AUPDEN
inline constexpr uint32_t SEC1VAL = 0x00400000; // E1000_EECD_SEC1VAL
inline constexpr uint32_t SEC1VAL_VALID_MASK = // E1000_EECD_SEC1VAL_VALID_MASK
    AUTO_RD | PRES;
} // namespace eecd

namespace mdic {
inline constexpr uint32_t REG_MASK  = 0x001F0000; // E1000_MDIC_REG_MASK
inline constexpr uint32_t REG_SHIFT = 16;         // E1000_MDIC_REG_SHIFT
inline constexpr uint32_t PHY_SHIFT = 21;         // E1000_MDIC_PHY_SHIFT
inline constexpr uint32_t OP_WRITE  = 0x04000000; // E1000_MDIC_OP_WRITE
inline constexpr uint32_t OP_READ   = 0x08000000; // E1000_MDIC_OP_READ
inline constexpr uint32_t READY     = 0x10000000; // E1000_MDIC_READY
inline constexpr uint32_t ERROR     = 0x40000000; // E1000_MDIC_ERROR
} // namespace mdic

// ════════════════════════════════════════════════════════════════
// 管理引擎 / 固件邮箱
// ════════════════════════════════════════════════════════════════
namespace factps {
inline constexpr uint32_t MNGCG = 0x20000000; // E1000_FACTPS_MNGCG
} // namespace factps

namespace fwsm {
inline constexpr uint32_t MODE_MASK  = 0x0000000E; // E1000_FWSM_MODE_MASK
inline constexpr uint32_t MODE_SHIFT = 1;          // E1000_FWSM_MODE_SHIFT
inline constexpr uint32_t IAMT_MODE  = 0x00000003; // E1000_MNG_IAMT_MODE
inline constexpr uint32_t IAMT_MODE_ICH = 0x00000002; // E1000_ICH_MNG_IAMT_MODE
inline constexpr uint32_t RSPCIPHY   = 0x00000040; // E1000_ICH_FWSM_RSPCIPHY
inline constexpr uint32_t FW_VALID   = 0x00008000; // E1000_ICH_FWSM_FW_VALID
inline constexpr uint32_t PCIM2PCI   = 0x01000000; // E1000_ICH_FWSM_PCIM2PCI
inline constexpr uint32_t WLOCK_MAC_MASK  = 0x00000380; // E1000_FWSM_WLOCK_MAC_MASK
inline constexpr uint32_t WLOCK_MAC_SHIFT = 7;          // E1000_FWSM_WLOCK_MAC_SHIFT
inline constexpr uint32_t ULP_CFG_DONE = 0x00000400;    // E1000_FWSM_ULP_CFG_DONE
} // namespace fwsm

namespace exfwsm {
inline constexpr uint32_t DPG_EXIT_DONE = 0x00000001; // E1000_EXFWSM_DPG_EXIT_DONE
} // namespace exfwsm

namespace hicr {
inline constexpr uint32_t EN              = 0x01; // E1000_HICR_EN（RO）
inline constexpr uint32_t C               = 0x02; // E1000_HICR_C
inline constexpr uint32_t SV              = 0x04; // E1000_HICR_SV
inline constexpr uint32_t FW_RESET_ENABLE = 0x40; // E1000_HICR_FW_RESET_ENABLE
inline constexpr uint32_t FW_RESET        = 0x80; // E1000_HICR_FW_RESET
} // namespace hicr

// ════════════════════════════════════════════════════════════════
// VFTA（VLAN 过滤表编码）
// ════════════════════════════════════════════════════════════════
namespace vfta {
inline constexpr uint32_t TABLE_SIZE = 128; // E1000_VLAN_FILTER_TBL_SIZE（4096 bits）
inline constexpr uint32_t ENTRY_SHIFT = 5;  // E1000_VFTA_ENTRY_SHIFT
inline constexpr uint32_t ENTRY_MASK  = 0x7F; // E1000_VFTA_ENTRY_MASK
inline constexpr uint32_t ENTRY_BIT_SHIFT_MASK = 0x1F; // E1000_VFTA_ENTRY_BIT_SHIFT_MASK
} // namespace vfta

// ════════════════════════════════════════════════════════════════
// 接收地址（RA / RAR）
// ════════════════════════════════════════════════════════════════
namespace ra {
inline constexpr uint32_t RAR_ENTRIES      = 15;         // E1000_RAR_ENTRIES
inline constexpr uint32_t RAH_AV           = 0x80000000; // E1000_RAH_AV
inline constexpr uint32_t RAL_MAC_ADDR_LEN = 4;          // E1000_RAL_MAC_ADDR_LEN
inline constexpr uint32_t RAH_MAC_ADDR_LEN = 2;          // E1000_RAH_MAC_ADDR_LEN
// 家族专属 RAR 数量（ich8lan.h）
inline constexpr uint32_t ICH_RAR_ENTRIES     = 7;  // E1000_ICH_RAR_ENTRIES
inline constexpr uint32_t PCH2_RAR_ENTRIES    = 5;  // E1000_PCH2_RAR_ENTRIES（RAR[0], SHRA[0-3]）
inline constexpr uint32_t PCH_LPT_RAR_ENTRIES = 12; // E1000_PCH_LPT_RAR_ENTRIES（RAR[0], SHRA[0-10]）
} // namespace ra

// ════════════════════════════════════════════════════════════════
// 家族专属：82571 / ich8lan
// ════════════════════════════════════════════════════════════════
namespace eiac {
inline constexpr uint32_t MASK_82574 = 0x01F00000; // E1000_EIAC_MASK_82574
} // namespace eiac

namespace ivar {
inline constexpr uint32_t INT_ALLOC_VALID = 0x8; // E1000_IVAR_INT_ALLOC_VALID
} // namespace ivar

namespace tarc {
inline constexpr uint32_t CB_MULTIQ_3_REQ = 0x30000000; // E1000_TARC0_CB_MULTIQ_3_REQ
inline constexpr uint32_t CB_MULTIQ_2_REQ = 0x20000000; // E1000_TARC0_CB_MULTIQ_2_REQ
} // namespace tarc

namespace h2me {
inline constexpr uint32_t START_DPG        = 0x00000001; // E1000_H2ME_START_DPG
inline constexpr uint32_t EXIT_DPG         = 0x00000002; // E1000_H2ME_EXIT_DPG
inline constexpr uint32_t ULP              = 0x00000800; // E1000_H2ME_ULP
inline constexpr uint32_t ENFORCE_SETTINGS = 0x00001000; // E1000_H2ME_ENFORCE_SETTINGS
} // namespace h2me

namespace strap {
inline constexpr uint32_t SMBUS_ADDRESS_MASK  = 0x00FE0000; // E1000_STRAP_SMBUS_ADDRESS_MASK
inline constexpr uint32_t SMBUS_ADDRESS_SHIFT = 17;         // E1000_STRAP_SMBUS_ADDRESS_SHIFT
inline constexpr uint32_t SMT_FREQ_MASK       = 0x00003000; // E1000_STRAP_SMT_FREQ_MASK
inline constexpr uint32_t SMT_FREQ_SHIFT      = 12;         // E1000_STRAP_SMT_FREQ_SHIFT
} // namespace strap

// FEXT / FEXTNVM 系列（ICH/PCH）
namespace fext {
inline constexpr uint32_t PHY_CABLE_DISCONNECTED = 0x00000004; // E1000_FEXT_PHY_CABLE_DISCONNECTED
} // namespace fext

namespace fextnvm {
inline constexpr uint32_t SW_CONFIG       = 1;          // E1000_FEXTNVM_SW_CONFIG
inline constexpr uint32_t SW_CONFIG_ICH8M = (1u << 27); // E1000_FEXTNVM_SW_CONFIG_ICH8M
} // namespace fextnvm

namespace fextnvm3 {
inline constexpr uint32_t PHY_CFG_COUNTER_MASK  = 0x0C000000; // E1000_FEXTNVM3_PHY_CFG_COUNTER_MASK
inline constexpr uint32_t PHY_CFG_COUNTER_50MSEC = 0x08000000; // E1000_FEXTNVM3_PHY_CFG_COUNTER_50MSEC
} // namespace fextnvm3

namespace fextnvm4 {
inline constexpr uint32_t BEACON_DURATION_MASK   = 0x7; // E1000_FEXTNVM4_BEACON_DURATION_MASK
inline constexpr uint32_t BEACON_DURATION_8USEC  = 0x7; // E1000_FEXTNVM4_BEACON_DURATION_8USEC
inline constexpr uint32_t BEACON_DURATION_16USEC = 0x3; // E1000_FEXTNVM4_BEACON_DURATION_16USEC
} // namespace fextnvm4

namespace fextnvm6 {
inline constexpr uint32_t REQ_PLL_CLK = 0x00000100; // E1000_FEXTNVM6_REQ_PLL_CLK
inline constexpr uint32_t ENABLE_K1_ENTRY_CONDITION = 0x00000200; // E1000_FEXTNVM6_ENABLE_K1_ENTRY_CONDITION
inline constexpr uint32_t K1_OFF_ENABLE = 0x80000000; // E1000_FEXTNVM6_K1_OFF_ENABLE
} // namespace fextnvm6

namespace fextnvm7 {
inline constexpr uint32_t DISABLE_PB_READ  = 0x00040000; // E1000_FEXTNVM7_DISABLE_PB_READ
inline constexpr uint32_t SIDE_CLK_UNGATE  = 0x00000004; // E1000_FEXTNVM7_SIDE_CLK_UNGATE
inline constexpr uint32_t DISABLE_SMB_PERST = 0x00000020; // E1000_FEXTNVM7_DISABLE_SMB_PERST
} // namespace fextnvm7

namespace fextnvm9 {
inline constexpr uint32_t IOSFSB_CLKGATE_DIS = 0x00000800; // E1000_FEXTNVM9_IOSFSB_CLKGATE_DIS
inline constexpr uint32_t IOSFSB_CLKREQ_DIS  = 0x00001000; // E1000_FEXTNVM9_IOSFSB_CLKREQ_DIS
} // namespace fextnvm9

namespace fextnvm11 {
inline constexpr uint32_t DISABLE_PB_READ  = 0x00000200; // E1000_FEXTNVM11_DISABLE_PB_READ
inline constexpr uint32_t DISABLE_MULR_FIX = 0x00002000; // E1000_FEXTNVM11_DISABLE_MULR_FIX
} // namespace fextnvm11

// ════════════════════════════════════════════════════════════════
// LTR（Latency Tolerance Reporting，PCH）
// ════════════════════════════════════════════════════════════════
namespace ltrv {
inline constexpr uint32_t VALUE_MASK     = 0x000003FF; // E1000_LTRV_VALUE_MASK
inline constexpr uint32_t SCALE_MAX      = 5;          // E1000_LTRV_SCALE_MAX
inline constexpr uint32_t SCALE_FACTOR   = 5;          // E1000_LTRV_SCALE_FACTOR
inline constexpr uint32_t SCALE_SHIFT    = 10;         // E1000_LTRV_SCALE_SHIFT
inline constexpr uint32_t SCALE_MASK     = 0x00001C00; // E1000_LTRV_SCALE_MASK
inline constexpr uint32_t REQ_SHIFT      = 15;         // E1000_LTRV_REQ_SHIFT
inline constexpr uint32_t NOSNOOP_SHIFT  = 16;         // E1000_LTRV_NOSNOOP_SHIFT
inline constexpr uint32_t SEND           = (1u << 30); // E1000_LTRV_SEND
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
