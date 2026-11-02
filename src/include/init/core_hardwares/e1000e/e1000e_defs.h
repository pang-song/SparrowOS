#pragma once
/**
 * e1000e_defs.h — Intel e1000e 位定义 / 器件 ID / NVM 常量（硬件契约）
 *
 * 来源：Linux 7.2.10 `drivers/net/ethernet/intel/e1000e/defines.h` +
 *       `hw.h` 的 `E1000_DEV_ID_*` 表，逐条机械移植。
 *
 * 命名：
 *   · Linux 的 `E1000_RCTL_BAM` → `e1000e::defs::RCTL_BAM`（只去掉 `E1000_`）；
 *   · 这样任何一条都能直接在 Linux 源里 grep 到，移植错误可审计；
 *   · 不按寄存器再拆子命名空间：525 条位/NVM 常量拆组只会增加“该放哪”的判断成本。
 *
 * 语法改造：
 *   · `#define` → `inline constexpr uint32_t`；
 *   · 函数式宏 `GG82563_REG(page, reg)` → constexpr 函数；
 *   · 所有表达式按原样保留（包括别名、掩码、移位），不做数值化简。
 *
 * 纪律：
 *   · 本文件是**位语义**的唯一来源；e1000e_regs.h 只给偏移；
 *   · 新增位定义必须同时给出 Linux 源行号/名字，不接受“凭记忆写”；
 *   · 不在这里落任何驱动策略（例如“默认打开 BAM”）——策略在 driver/probe。
 */
#include <stdint.h>

namespace e1000e {
namespace defs {
inline constexpr uint32_t REQ_TX_DESCRIPTOR_MULTIPLE = 8;
inline constexpr uint32_t REQ_RX_DESCRIPTOR_MULTIPLE = 8;
inline constexpr uint32_t WUC_APME = 0x00000001;  // APM Enable
inline constexpr uint32_t WUC_PME_EN = 0x00000002;  // PME Enable
inline constexpr uint32_t WUC_PME_STATUS = 0x00000004;  // PME Status
inline constexpr uint32_t WUC_APMPME = 0x00000008;  // Assert PME on APM Wakeup
inline constexpr uint32_t WUC_PHY_WAKE = 0x00000100;  // if PHY supports wakeup
inline constexpr uint32_t WUFC_LNKC = 0x00000001;  // Link Status Change Wakeup Enable
inline constexpr uint32_t WUFC_MAG = 0x00000002;  // Magic Packet Wakeup Enable
inline constexpr uint32_t WUFC_EX = 0x00000004;  // Directed Exact Wakeup Enable
inline constexpr uint32_t WUFC_MC = 0x00000008;  // Directed Multicast Wakeup Enable
inline constexpr uint32_t WUFC_BC = 0x00000010;  // Broadcast Wakeup Enable
inline constexpr uint32_t WUFC_ARP = 0x00000020;  // ARP Request Packet Wakeup Enable
inline constexpr uint32_t WUS_LNKC = WUFC_LNKC;
inline constexpr uint32_t WUS_MAG = WUFC_MAG;
inline constexpr uint32_t WUS_EX = WUFC_EX;
inline constexpr uint32_t WUS_MC = WUFC_MC;
inline constexpr uint32_t WUS_BC = WUFC_BC;
inline constexpr uint32_t CTRL_EXT_LPCD = 0x00000004;  // LCD Power Cycle Done
inline constexpr uint32_t CTRL_EXT_DPG_EN = 0x00000008;  // Dynamic Power Gating Enable
inline constexpr uint32_t CTRL_EXT_SDP3_DATA = 0x00000080;  // Value of SW Definable Pin 3
inline constexpr uint32_t CTRL_EXT_FORCE_SMBUS = 0x00000800;  // Force SMBus mode
inline constexpr uint32_t CTRL_EXT_EE_RST = 0x00002000;  // Reinitialize from EEPROM
inline constexpr uint32_t CTRL_EXT_SPD_BYPS = 0x00008000;  // Speed Select Bypass
inline constexpr uint32_t CTRL_EXT_RO_DIS = 0x00020000;  // Relaxed Ordering disable
inline constexpr uint32_t CTRL_EXT_DMA_DYN_CLK_EN = 0x00080000;  // DMA Dynamic Clock Gating
inline constexpr uint32_t CTRL_EXT_LINK_MODE_MASK = 0x00C00000;
inline constexpr uint32_t CTRL_EXT_LINK_MODE_PCIE_SERDES = 0x00C00000;
inline constexpr uint32_t CTRL_EXT_EIAME = 0x01000000;
inline constexpr uint32_t CTRL_EXT_DRV_LOAD = 0x10000000;  // Driver loaded bit for FW
inline constexpr uint32_t CTRL_EXT_IAME = 0x08000000;  // Int ACK Auto-mask
inline constexpr uint32_t CTRL_EXT_PBA_CLR = 0x80000000;  // PBA Clear
inline constexpr uint32_t CTRL_EXT_LSECCK = 0x00001000;
inline constexpr uint32_t CTRL_EXT_PHYPDEN = 0x00100000;
inline constexpr uint32_t RXD_STAT_DD = 0x01;  // Descriptor Done
inline constexpr uint32_t RXD_STAT_EOP = 0x02;  // End of Packet
inline constexpr uint32_t RXD_STAT_IXSM = 0x04;  // Ignore checksum
inline constexpr uint32_t RXD_STAT_VP = 0x08;  // IEEE VLAN Packet
inline constexpr uint32_t RXD_STAT_UDPCS = 0x10;  // UDP xsum calculated
inline constexpr uint32_t RXD_STAT_TCPCS = 0x20;  // TCP xsum calculated
inline constexpr uint32_t RXD_ERR_CE = 0x01;  // CRC Error
inline constexpr uint32_t RXD_ERR_SE = 0x02;  // Symbol Error
inline constexpr uint32_t RXD_ERR_SEQ = 0x04;  // Sequence Error
inline constexpr uint32_t RXD_ERR_CXE = 0x10;  // Carrier Extension Error
inline constexpr uint32_t RXD_ERR_TCPE = 0x20;  // TCP/UDP Checksum Error
inline constexpr uint32_t RXD_ERR_IPE = 0x40;  // IP Checksum Error
inline constexpr uint32_t RXD_ERR_RXE = 0x80;  // Rx Data Error
inline constexpr uint32_t RXD_SPC_VLAN_MASK = 0x0FFF;  // VLAN ID is in lower 12 bits
inline constexpr uint32_t RXDEXT_STATERR_TST = 0x00000100;  // Time Stamp taken
inline constexpr uint32_t RXDEXT_STATERR_CE = 0x01000000;
inline constexpr uint32_t RXDEXT_STATERR_SE = 0x02000000;
inline constexpr uint32_t RXDEXT_STATERR_SEQ = 0x04000000;
inline constexpr uint32_t RXDEXT_STATERR_CXE = 0x10000000;
inline constexpr uint32_t RXDEXT_STATERR_RXE = 0x80000000;
inline constexpr uint32_t RXD_ERR_FRAME_ERR_MASK = (  	RXD_ERR_CE  |		 	RXD_ERR_SE  |		 	RXD_ERR_SEQ |		 	RXD_ERR_CXE |		 	RXD_ERR_RXE);
inline constexpr uint32_t RXDEXT_ERR_FRAME_ERR_MASK = (  	RXDEXT_STATERR_CE  |	 	RXDEXT_STATERR_SE  |	 	RXDEXT_STATERR_SEQ |	 	RXDEXT_STATERR_CXE |	 	RXDEXT_STATERR_RXE);
inline constexpr uint32_t MRQC_RSS_FIELD_MASK = 0xFFFF0000;
inline constexpr uint32_t MRQC_RSS_FIELD_IPV4_TCP = 0x00010000;
inline constexpr uint32_t MRQC_RSS_FIELD_IPV4 = 0x00020000;
inline constexpr uint32_t MRQC_RSS_FIELD_IPV6_TCP_EX = 0x00040000;
inline constexpr uint32_t MRQC_RSS_FIELD_IPV6 = 0x00100000;
inline constexpr uint32_t MRQC_RSS_FIELD_IPV6_TCP = 0x00200000;
inline constexpr uint32_t RXDPS_HDRSTAT_HDRSP = 0x00008000;
inline constexpr uint32_t MANC_SMBUS_EN = 0x00000001;  // SMBus Enabled - RO
inline constexpr uint32_t MANC_ASF_EN = 0x00000002;  // ASF Enabled - RO
inline constexpr uint32_t MANC_ARP_EN = 0x00002000;  // Enable ARP Request Filtering
inline constexpr uint32_t MANC_RCV_TCO_EN = 0x00020000;  // Receive TCO Packets Enabled
inline constexpr uint32_t MANC_BLK_PHY_RST_ON_IDE = 0x00040000;  // Block phy resets
inline constexpr uint32_t MANC_EN_MAC_ADDR_FILTER = 0x00100000;
inline constexpr uint32_t MANC_EN_MNG2HOST = 0x00200000;
inline constexpr uint32_t MANC2H_PORT_623 = 0x00000020;  // Port 0x26f
inline constexpr uint32_t MANC2H_PORT_664 = 0x00000040;  // Port 0x298
inline constexpr uint32_t MDEF_PORT_623 = 0x00000800;  // Port 0x26f
inline constexpr uint32_t MDEF_PORT_664 = 0x00000400;  // Port 0x298
inline constexpr uint32_t RCTL_EN = 0x00000002;  // enable
inline constexpr uint32_t RCTL_SBP = 0x00000004;  // store bad packet
inline constexpr uint32_t RCTL_UPE = 0x00000008;  // unicast promiscuous enable
inline constexpr uint32_t RCTL_MPE = 0x00000010;  // multicast promiscuous enab
inline constexpr uint32_t RCTL_LPE = 0x00000020;  // long packet enable
inline constexpr uint32_t RCTL_LBM_NO = 0x00000000;  // no loopback mode
inline constexpr uint32_t RCTL_LBM_MAC = 0x00000040;  // MAC loopback mode
inline constexpr uint32_t RCTL_LBM_TCVR = 0x000000C0;  // tcvr loopback mode
inline constexpr uint32_t RCTL_DTYP_PS = 0x00000400;  // Packet Split descriptor
inline constexpr uint32_t RCTL_RDMTS_HALF = 0x00000000;  // Rx desc min threshold size
inline constexpr uint32_t RCTL_RDMTS_HEX = 0x00010000;
inline constexpr uint32_t RCTL_MO_SHIFT = 12;  // multicast offset shift
inline constexpr uint32_t RCTL_MO_3 = 0x00003000;  // multicast offset 15:4
inline constexpr uint32_t RCTL_BAM = 0x00008000;  // broadcast enable
inline constexpr uint32_t RCTL_SZ_2048 = 0x00000000;  // Rx buffer size 2048
inline constexpr uint32_t RCTL_SZ_1024 = 0x00010000;  // Rx buffer size 1024
inline constexpr uint32_t RCTL_SZ_512 = 0x00020000;  // Rx buffer size 512
inline constexpr uint32_t RCTL_SZ_256 = 0x00030000;  // Rx buffer size 256
inline constexpr uint32_t RCTL_SZ_16384 = 0x00010000;  // Rx buffer size 16384
inline constexpr uint32_t RCTL_SZ_8192 = 0x00020000;  // Rx buffer size 8192
inline constexpr uint32_t RCTL_SZ_4096 = 0x00030000;  // Rx buffer size 4096
inline constexpr uint32_t RCTL_VFE = 0x00040000;  // vlan filter enable
inline constexpr uint32_t RCTL_CFIEN = 0x00080000;  // canonical form enable
inline constexpr uint32_t RCTL_CFI = 0x00100000;  // canonical form indicator
inline constexpr uint32_t RCTL_DPF = 0x00400000;  // Discard Pause Frames
inline constexpr uint32_t RCTL_PMCF = 0x00800000;  // pass MAC control frames
inline constexpr uint32_t RCTL_BSEX = 0x02000000;  // Buffer size extension
inline constexpr uint32_t RCTL_SECRC = 0x04000000;  // Strip Ethernet CRC
inline constexpr uint32_t PSRCTL_BSIZE0_MASK = 0x0000007F;
inline constexpr uint32_t PSRCTL_BSIZE1_MASK = 0x00003F00;
inline constexpr uint32_t PSRCTL_BSIZE2_MASK = 0x003F0000;
inline constexpr uint32_t PSRCTL_BSIZE3_MASK = 0x3F000000;
inline constexpr uint32_t PSRCTL_BSIZE0_SHIFT = 7;  // Shift _right_ 7
inline constexpr uint32_t PSRCTL_BSIZE1_SHIFT = 2;  // Shift _right_ 2
inline constexpr uint32_t PSRCTL_BSIZE2_SHIFT = 6;  // Shift _left_ 6
inline constexpr uint32_t PSRCTL_BSIZE3_SHIFT = 14;  // Shift _left_ 14
inline constexpr uint32_t SWFW_EEP_SM = 0x1;
inline constexpr uint32_t SWFW_PHY0_SM = 0x2;
inline constexpr uint32_t SWFW_PHY1_SM = 0x4;
inline constexpr uint32_t SWFW_CSR_SM = 0x8;
inline constexpr uint32_t CTRL_FD = 0x00000001;  // Full duplex.0=half; 1=full
inline constexpr uint32_t CTRL_GIO_MASTER_DISABLE = 0x00000004;  // Blocks new Master requests
inline constexpr uint32_t CTRL_LRST = 0x00000008;  // Link reset. 0=normal,1=reset
inline constexpr uint32_t CTRL_ASDE = 0x00000020;  // Auto-speed detect enable
inline constexpr uint32_t CTRL_SLU = 0x00000040;  // Set link up (Force Link)
inline constexpr uint32_t CTRL_ILOS = 0x00000080;  // Invert Loss-Of Signal
inline constexpr uint32_t CTRL_SPD_SEL = 0x00000300;  // Speed Select Mask
inline constexpr uint32_t CTRL_SPD_10 = 0x00000000;  // Force 10Mb
inline constexpr uint32_t CTRL_SPD_100 = 0x00000100;  // Force 100Mb
inline constexpr uint32_t CTRL_SPD_1000 = 0x00000200;  // Force 1Gb
inline constexpr uint32_t CTRL_FRCSPD = 0x00000800;  // Force Speed
inline constexpr uint32_t CTRL_FRCDPX = 0x00001000;  // Force Duplex
inline constexpr uint32_t CTRL_LANPHYPC_OVERRIDE = 0x00010000;  // SW control of LANPHYPC
inline constexpr uint32_t CTRL_LANPHYPC_VALUE = 0x00020000;  // SW value of LANPHYPC
inline constexpr uint32_t CTRL_MEHE = 0x00080000;  // Memory Error Handling Enable
inline constexpr uint32_t CTRL_SWDPIN0 = 0x00040000;  // SWDPIN 0 value
inline constexpr uint32_t CTRL_SWDPIN1 = 0x00080000;  // SWDPIN 1 value
inline constexpr uint32_t CTRL_ADVD3WUC = 0x00100000;  // D3 WUC
inline constexpr uint32_t CTRL_EN_PHY_PWR_MGMT = 0x00200000;  // PHY PM enable
inline constexpr uint32_t CTRL_SWDPIO0 = 0x00400000;  // SWDPIN 0 Input or output
inline constexpr uint32_t CTRL_RST = 0x04000000;  // Global reset
inline constexpr uint32_t CTRL_RFCE = 0x08000000;  // Receive Flow Control enable
inline constexpr uint32_t CTRL_TFCE = 0x10000000;  // Transmit flow control enable
inline constexpr uint32_t CTRL_VME = 0x40000000;  // IEEE VLAN mode enable
inline constexpr uint32_t CTRL_PHY_RST = 0x80000000;  // PHY Reset
inline constexpr uint32_t PCS_LCTL_FORCE_FCTRL = 0x80;
inline constexpr uint32_t PCS_LSTS_AN_COMPLETE = 0x10000;
inline constexpr uint32_t STATUS_FD = 0x00000001;  // Full duplex.0=half,1=full
inline constexpr uint32_t STATUS_LU = 0x00000002;  // Link up.0=no,1=link
inline constexpr uint32_t STATUS_FUNC_MASK = 0x0000000C;  // PCI Function Mask
inline constexpr uint32_t STATUS_FUNC_SHIFT = 2;
inline constexpr uint32_t STATUS_FUNC_1 = 0x00000004;  // Function 1
inline constexpr uint32_t STATUS_TXOFF = 0x00000010;  // transmission paused
inline constexpr uint32_t STATUS_SPEED_MASK = 0x000000C0;
inline constexpr uint32_t STATUS_SPEED_10 = 0x00000000;  // Speed 10Mb/s
inline constexpr uint32_t STATUS_SPEED_100 = 0x00000040;  // Speed 100Mb/s
inline constexpr uint32_t STATUS_SPEED_1000 = 0x00000080;  // Speed 1000Mb/s
inline constexpr uint32_t STATUS_LAN_INIT_DONE = 0x00000200;  // Lan Init Completion by NVM
inline constexpr uint32_t STATUS_PHYRA = 0x00000400;  // PHY Reset Asserted
inline constexpr uint32_t STATUS_GIO_MASTER_ENABLE = 0x00080000;  // Master Req status
inline constexpr uint32_t STATUS_PCIM_STATE = 0x40000000;
inline constexpr uint32_t HALF_DUPLEX = 1;
inline constexpr uint32_t FULL_DUPLEX = 2;
inline constexpr uint32_t ADVERTISE_10_HALF = 0x0001;
inline constexpr uint32_t ADVERTISE_10_FULL = 0x0002;
inline constexpr uint32_t ADVERTISE_100_HALF = 0x0004;
inline constexpr uint32_t ADVERTISE_100_FULL = 0x0008;
inline constexpr uint32_t ADVERTISE_1000_HALF = 0x0010;  // Not used, just FYI
inline constexpr uint32_t ADVERTISE_1000_FULL = 0x0020;
inline constexpr uint32_t ALL_SPEED_DUPLEX = (  	ADVERTISE_10_HALF | ADVERTISE_10_FULL | ADVERTISE_100_HALF |  	ADVERTISE_100_FULL | ADVERTISE_1000_FULL);
inline constexpr uint32_t ALL_NOT_GIG = (  	ADVERTISE_10_HALF | ADVERTISE_10_FULL | ADVERTISE_100_HALF |  	ADVERTISE_100_FULL);
inline constexpr uint32_t ALL_100_SPEED = (ADVERTISE_100_HALF | ADVERTISE_100_FULL);
inline constexpr uint32_t ALL_10_SPEED = (ADVERTISE_10_HALF | ADVERTISE_10_FULL);
inline constexpr uint32_t ALL_HALF_DUPLEX = (ADVERTISE_10_HALF | ADVERTISE_100_HALF);
inline constexpr uint32_t AUTONEG_ADVERTISE_SPEED_DEFAULT = ALL_SPEED_DUPLEX;
inline constexpr uint32_t PHY_LED0_MODE_MASK = 0x00000007;
inline constexpr uint32_t PHY_LED0_IVRT = 0x00000008;
inline constexpr uint32_t PHY_LED0_MASK = 0x0000001F;
inline constexpr uint32_t LEDCTL_LED0_MODE_MASK = 0x0000000F;
inline constexpr uint32_t LEDCTL_LED0_MODE_SHIFT = 0;
inline constexpr uint32_t LEDCTL_LED0_IVRT = 0x00000040;
inline constexpr uint32_t LEDCTL_LED0_BLINK = 0x00000080;
inline constexpr uint32_t LEDCTL_MODE_LINK_UP = 0x2;
inline constexpr uint32_t LEDCTL_MODE_LED_ON = 0xE;
inline constexpr uint32_t LEDCTL_MODE_LED_OFF = 0xF;
inline constexpr uint32_t TXD_DTYP_D = 0x00100000;  // Data Descriptor
inline constexpr uint32_t TXD_POPTS_IXSM = 0x01;  // Insert IP checksum
inline constexpr uint32_t TXD_POPTS_TXSM = 0x02;  // Insert TCP/UDP checksum
inline constexpr uint32_t TXD_CMD_EOP = 0x01000000;  // End of Packet
inline constexpr uint32_t TXD_CMD_IFCS = 0x02000000;  // Insert FCS (Ethernet CRC)
inline constexpr uint32_t TXD_CMD_IC = 0x04000000;  // Insert Checksum
inline constexpr uint32_t TXD_CMD_RS = 0x08000000;  // Report Status
inline constexpr uint32_t TXD_CMD_RPS = 0x10000000;  // Report Packet Sent
inline constexpr uint32_t TXD_CMD_DEXT = 0x20000000;  // Descriptor extension (0 = legacy)
inline constexpr uint32_t TXD_CMD_VLE = 0x40000000;  // Add VLAN tag
inline constexpr uint32_t TXD_CMD_IDE = 0x80000000;  // Enable Tidv register
inline constexpr uint32_t TXD_STAT_DD = 0x00000001;  // Descriptor Done
inline constexpr uint32_t TXD_STAT_EC = 0x00000002;  // Excess Collisions
inline constexpr uint32_t TXD_STAT_LC = 0x00000004;  // Late Collisions
inline constexpr uint32_t TXD_STAT_TU = 0x00000008;  // Transmit underrun
inline constexpr uint32_t TXD_CMD_TCP = 0x01000000;  // TCP packet
inline constexpr uint32_t TXD_CMD_IP = 0x02000000;  // IP packet
inline constexpr uint32_t TXD_CMD_TSE = 0x04000000;  // TCP Seg enable
inline constexpr uint32_t TXD_STAT_TC = 0x00000004;  // Tx Underrun
inline constexpr uint32_t TXD_EXTCMD_TSTAMP = 0x00000010;  // IEEE1588 Timestamp packet
inline constexpr uint32_t TCTL_EN = 0x00000002;  // enable Tx
inline constexpr uint32_t TCTL_PSP = 0x00000008;  // pad short packets
inline constexpr uint32_t TCTL_CT = 0x00000ff0;  // collision threshold
inline constexpr uint32_t TCTL_COLD = 0x003ff000;  // collision distance
inline constexpr uint32_t TCTL_RTLC = 0x01000000;  // Re-transmit on late collision
inline constexpr uint32_t TCTL_MULR = 0x10000000;  // Multiple request support
inline constexpr uint32_t SCTL_DISABLE_SERDES_LOOPBACK = 0x0400;
inline constexpr uint32_t SCTL_ENABLE_SERDES_LOOPBACK = 0x0410;
inline constexpr uint32_t RXCSUM_TUOFL = 0x00000200;  // TCP / UDP checksum offload
inline constexpr uint32_t RXCSUM_IPPCSE = 0x00001000;  // IP payload checksum enable
inline constexpr uint32_t RXCSUM_PCSD = 0x00002000;  // packet checksum disabled
inline constexpr uint32_t RFCTL_NFSW_DIS = 0x00000040;
inline constexpr uint32_t RFCTL_NFSR_DIS = 0x00000080;
inline constexpr uint32_t RFCTL_ACK_DIS = 0x00001000;
inline constexpr uint32_t RFCTL_EXTEN = 0x00008000;
inline constexpr uint32_t RFCTL_IPV6_EX_DIS = 0x00010000;
inline constexpr uint32_t RFCTL_NEW_IPV6_EXT_DIS = 0x00020000;
inline constexpr uint32_t COLLISION_THRESHOLD = 15;
inline constexpr uint32_t CT_SHIFT = 4;
inline constexpr uint32_t COLLISION_DISTANCE = 63;
inline constexpr uint32_t COLD_SHIFT = 12;
inline constexpr uint32_t DEFAULT_82543_TIPG_IPGT_COPPER = 8;
inline constexpr uint32_t TIPG_IPGT_MASK = 0x000003FF;
inline constexpr uint32_t DEFAULT_82543_TIPG_IPGR1 = 8;
inline constexpr uint32_t TIPG_IPGR1_SHIFT = 10;
inline constexpr uint32_t DEFAULT_82543_TIPG_IPGR2 = 6;
inline constexpr uint32_t DEFAULT_80003ES2LAN_TIPG_IPGR2 = 7;
inline constexpr uint32_t TIPG_IPGR2_SHIFT = 20;
inline constexpr uint32_t MAX_JUMBO_FRAME_SIZE = 0x3F00;
inline constexpr uint32_t TX_PTR_GAP = 0x1F;
inline constexpr uint32_t EXTCNF_CTRL_MDIO_SW_OWNERSHIP = 0x00000020;
inline constexpr uint32_t EXTCNF_CTRL_LCD_WRITE_ENABLE = 0x00000001;
inline constexpr uint32_t EXTCNF_CTRL_OEM_WRITE_ENABLE = 0x00000008;
inline constexpr uint32_t EXTCNF_CTRL_SWFLAG = 0x00000020;
inline constexpr uint32_t EXTCNF_CTRL_GATE_PHY_CFG = 0x00000080;
inline constexpr uint32_t EXTCNF_SIZE_EXT_PCIE_LENGTH_MASK = 0x00FF0000;
inline constexpr uint32_t EXTCNF_SIZE_EXT_PCIE_LENGTH_SHIFT = 16;
inline constexpr uint32_t EXTCNF_CTRL_EXT_CNF_POINTER_MASK = 0x0FFF0000;
inline constexpr uint32_t EXTCNF_CTRL_EXT_CNF_POINTER_SHIFT = 16;
inline constexpr uint32_t PHY_CTRL_D0A_LPLU = 0x00000002;
inline constexpr uint32_t PHY_CTRL_NOND0A_LPLU = 0x00000004;
inline constexpr uint32_t PHY_CTRL_NOND0A_GBE_DISABLE = 0x00000008;
inline constexpr uint32_t PHY_CTRL_GBE_DISABLE = 0x00000040;
inline constexpr uint32_t KABGTXD_BGSQLBIAS = 0x00050000;
inline constexpr uint32_t LPIC_LPIET_SHIFT = 24;  // Low Power Idle Entry Time
inline constexpr uint32_t PBA_8K = 0x0008;  // 8KB
inline constexpr uint32_t PBA_16K = 0x0010;  // 16KB
inline constexpr uint32_t PBA_RXA_MASK = 0xFFFF;
inline constexpr uint32_t PBS_16K = PBA_16K;
inline constexpr uint32_t PBECCSTS_CORR_ERR_CNT_MASK = 0x000000FF;
inline constexpr uint32_t PBECCSTS_UNCORR_ERR_CNT_MASK = 0x0000FF00;
inline constexpr uint32_t PBECCSTS_UNCORR_ERR_CNT_SHIFT = 8;
inline constexpr uint32_t PBECCSTS_ECC_ENABLE = 0x00010000;
inline constexpr uint32_t IFS_MAX = 80;
inline constexpr uint32_t IFS_MIN = 40;
inline constexpr uint32_t IFS_RATIO = 4;
inline constexpr uint32_t IFS_STEP = 10;
inline constexpr uint32_t MIN_NUM_XMITS = 1000;
inline constexpr uint32_t SWSM_SMBI = 0x00000001;  // Driver Semaphore bit
inline constexpr uint32_t SWSM_SWESMBI = 0x00000002;  // FW Semaphore bit
inline constexpr uint32_t SWSM_DRV_LOAD = 0x00000008;  // Driver Loaded Bit
inline constexpr uint32_t SWSM2_LOCK = 0x00000002;  // Secondary driver semaphore bit
inline constexpr uint32_t ICR_TXDW = 0x00000001;  // Transmit desc written back
inline constexpr uint32_t ICR_LSC = 0x00000004;  // Link Status Change
inline constexpr uint32_t ICR_RXSEQ = 0x00000008;  // Rx sequence error
inline constexpr uint32_t ICR_RXDMT0 = 0x00000010;  // Rx desc min. threshold (0)
inline constexpr uint32_t ICR_RXO = 0x00000040;  // Receiver Overrun
inline constexpr uint32_t ICR_RXT0 = 0x00000080;  // Rx timer intr (ring 0)
inline constexpr uint32_t ICR_MDAC = 0x00000200;  // MDIO Access Complete
inline constexpr uint32_t ICR_SRPD = 0x00010000;  // Small Receive Packet Detected
inline constexpr uint32_t ICR_ACK = 0x00020000;  // Receive ACK Frame Detected
inline constexpr uint32_t ICR_MNG = 0x00040000;  // Manageability Event Detected
inline constexpr uint32_t ICR_ECCER = 0x00400000;  // Uncorrectable ECC Error
inline constexpr uint32_t ICR_INT_ASSERTED = 0x80000000;
inline constexpr uint32_t ICR_RXQ0 = 0x00100000;  // Rx Queue 0 Interrupt
inline constexpr uint32_t ICR_RXQ1 = 0x00200000;  // Rx Queue 1 Interrupt
inline constexpr uint32_t ICR_TXQ0 = 0x00400000;  // Tx Queue 0 Interrupt
inline constexpr uint32_t ICR_TXQ1 = 0x00800000;  // Tx Queue 1 Interrupt
inline constexpr uint32_t ICR_OTHER = 0x01000000;  // Other Interrupt
inline constexpr uint32_t PBA_ECC_COUNTER_MASK = 0xFFF00000;  // ECC counter mask
inline constexpr uint32_t PBA_ECC_COUNTER_SHIFT = 20;  // ECC counter shift value
inline constexpr uint32_t PBA_ECC_CORR_EN = 0x00000001;  // ECC correction enable
inline constexpr uint32_t PBA_ECC_STAT_CLR = 0x00000002;  // Clear ECC error counter
inline constexpr uint32_t PBA_ECC_INT_EN = 0x00000004;  // Enable ICR bit 5 for ECC
inline constexpr uint32_t IMS_TXDW = ICR_TXDW;  // Transmit desc written back
inline constexpr uint32_t IMS_LSC = ICR_LSC;  // Link Status Change
inline constexpr uint32_t IMS_RXSEQ = ICR_RXSEQ;  // Rx sequence error
inline constexpr uint32_t IMS_RXDMT0 = ICR_RXDMT0;  // Rx desc min. threshold
inline constexpr uint32_t IMS_RXO = ICR_RXO;  // Receiver Overrun
inline constexpr uint32_t IMS_RXT0 = ICR_RXT0;  // Rx timer intr
inline constexpr uint32_t IMS_MDAC = ICR_MDAC;  // MDIO Access Complete
inline constexpr uint32_t IMS_SRPD = ICR_SRPD;  // Small Receive Packet
inline constexpr uint32_t IMS_ACK = ICR_ACK;  // Receive ACK Frame Detected
inline constexpr uint32_t IMS_MNG = ICR_MNG;  // Manageability Event
inline constexpr uint32_t IMS_ECCER = ICR_ECCER;  // Uncorrectable ECC Error
inline constexpr uint32_t IMS_RXQ0 = ICR_RXQ0;  // Rx Queue 0 Interrupt
inline constexpr uint32_t IMS_RXQ1 = ICR_RXQ1;  // Rx Queue 1 Interrupt
inline constexpr uint32_t IMS_TXQ0 = ICR_TXQ0;  // Tx Queue 0 Interrupt
inline constexpr uint32_t IMS_TXQ1 = ICR_TXQ1;  // Tx Queue 1 Interrupt
inline constexpr uint32_t IMS_OTHER = ICR_OTHER;  // Other Interrupt
inline constexpr uint32_t ICS_LSC = ICR_LSC;  // Link Status Change
inline constexpr uint32_t ICS_RXSEQ = ICR_RXSEQ;  // Rx sequence error
inline constexpr uint32_t ICS_RXDMT0 = ICR_RXDMT0;  // Rx desc min. threshold
inline constexpr uint32_t ICS_OTHER = ICR_OTHER;  // Other Interrupt
inline constexpr uint32_t TXDCTL_PTHRESH = 0x0000003F;  // TXDCTL Prefetch Threshold
inline constexpr uint32_t TXDCTL_HTHRESH = 0x00003F00;  // TXDCTL Host Threshold
inline constexpr uint32_t TXDCTL_WTHRESH = 0x003F0000;  // TXDCTL Writeback Threshold
inline constexpr uint32_t TXDCTL_GRAN = 0x01000000;  // TXDCTL Granularity
inline constexpr uint32_t TXDCTL_FULL_TX_DESC_WB = 0x01010000;  // GRAN=1, WTHRESH=1
inline constexpr uint32_t TXDCTL_MAX_TX_DESC_PREFETCH = 0x0100001F;  // GRAN=1, PTHRESH=31
inline constexpr uint32_t TXDCTL_COUNT_DESC = 0x00400000;
inline constexpr uint32_t FLOW_CONTROL_ADDRESS_LOW = 0x00C28001;
inline constexpr uint32_t FLOW_CONTROL_ADDRESS_HIGH = 0x00000100;
inline constexpr uint32_t FLOW_CONTROL_TYPE = 0x8808;
inline constexpr uint32_t VLAN_FILTER_TBL_SIZE = 128;  // VLAN Filter Table (4096 bits)
inline constexpr uint32_t RAR_ENTRIES = 15;
inline constexpr uint32_t RAH_AV = 0x80000000;  // Receive descriptor valid
inline constexpr uint32_t RAL_MAC_ADDR_LEN = 4;
inline constexpr uint32_t RAH_MAC_ADDR_LEN = 2;
inline constexpr uint32_t ERR_NVM = 1;
inline constexpr uint32_t ERR_PHY = 2;
inline constexpr uint32_t ERR_CONFIG = 3;
inline constexpr uint32_t ERR_PARAM = 4;
inline constexpr uint32_t ERR_MAC_INIT = 5;
inline constexpr uint32_t ERR_PHY_TYPE = 6;
inline constexpr uint32_t ERR_RESET = 9;
inline constexpr uint32_t ERR_MASTER_REQUESTS_PENDING = 10;
inline constexpr uint32_t ERR_HOST_INTERFACE_COMMAND = 11;
inline constexpr uint32_t BLK_PHY_RESET = 12;
inline constexpr uint32_t ERR_SWFW_SYNC = 13;
inline constexpr uint32_t NOT_IMPLEMENTED = 14;
inline constexpr uint32_t ERR_INVALID_ARGUMENT = 16;
inline constexpr uint32_t ERR_NO_SPACE = 17;
inline constexpr uint32_t ERR_NVM_PBA_SECTION = 18;
inline constexpr uint32_t FIBER_LINK_UP_LIMIT = 50;
inline constexpr uint32_t COPPER_LINK_UP_LIMIT = 10;
inline constexpr uint32_t PHY_AUTO_NEG_LIMIT = 45;
inline constexpr uint32_t PHY_FORCE_LIMIT = 20;
inline constexpr uint32_t MASTER_DISABLE_TIMEOUT = 800;
inline constexpr uint32_t PHY_CFG_TIMEOUT = 100;
inline constexpr uint32_t MDIO_OWNERSHIP_TIMEOUT = 10;
inline constexpr uint32_t AUTO_READ_DONE_TIMEOUT = 10;
inline constexpr uint32_t FCRTH_RTH = 0x0000FFF8;  // Mask Bits[15:3] for RTH
inline constexpr uint32_t FCRTL_RTL = 0x0000FFF8;  // Mask Bits[15:3] for RTL
inline constexpr uint32_t FCRTL_XONE = 0x80000000;  // Enable XON frame transmission
inline constexpr uint32_t TXCW_FD = 0x00000020;  // TXCW full duplex
inline constexpr uint32_t TXCW_PAUSE = 0x00000080;  // TXCW sym pause request
inline constexpr uint32_t TXCW_ASM_DIR = 0x00000100;  // TXCW astm pause direction
inline constexpr uint32_t TXCW_PAUSE_MASK = 0x00000180;  // TXCW pause request mask
inline constexpr uint32_t TXCW_ANE = 0x80000000;  // Auto-neg enable
inline constexpr uint32_t RXCW_CW = 0x0000ffff;  // RxConfigWord mask
inline constexpr uint32_t RXCW_IV = 0x08000000;  // Receive config invalid
inline constexpr uint32_t RXCW_C = 0x20000000;  // Receive config
inline constexpr uint32_t RXCW_SYNCH = 0x40000000;  // Receive config synch
inline constexpr uint32_t TSYNCTXCTL_MAX_ALLOWED_DLY_MASK = 0x0000F000;  // max delay
inline constexpr uint32_t TSYNCTXCTL_SYNC_COMP = 0x40000000;  // sync complete
inline constexpr uint32_t TSYNCTXCTL_START_SYNC = 0x80000000;  // initiate sync
inline constexpr uint32_t TSYNCTXCTL_VALID = 0x00000001;  // Tx timestamp valid
inline constexpr uint32_t TSYNCTXCTL_ENABLED = 0x00000010;  // enable Tx timestamping
inline constexpr uint32_t TSYNCRXCTL_VALID = 0x00000001;  // Rx timestamp valid
inline constexpr uint32_t TSYNCRXCTL_TYPE_MASK = 0x0000000E;  // Rx type mask
inline constexpr uint32_t TSYNCRXCTL_TYPE_L2_V2 = 0x00;
inline constexpr uint32_t TSYNCRXCTL_TYPE_L4_V1 = 0x02;
inline constexpr uint32_t TSYNCRXCTL_TYPE_L2_L4_V2 = 0x04;
inline constexpr uint32_t TSYNCRXCTL_TYPE_ALL = 0x08;
inline constexpr uint32_t TSYNCRXCTL_TYPE_EVENT_V2 = 0x0A;
inline constexpr uint32_t TSYNCRXCTL_ENABLED = 0x00000010;  // enable Rx timestamping
inline constexpr uint32_t TSYNCRXCTL_SYSCFI = 0x00000020;  // Sys clock frequency
inline constexpr uint32_t RXMTRL_PTP_V1_SYNC_MESSAGE = 0x00000000;
inline constexpr uint32_t RXMTRL_PTP_V1_DELAY_REQ_MESSAGE = 0x00010000;
inline constexpr uint32_t RXMTRL_PTP_V2_SYNC_MESSAGE = 0x00000000;
inline constexpr uint32_t RXMTRL_PTP_V2_DELAY_REQ_MESSAGE = 0x01000000;
inline constexpr uint32_t TIMINCA_INCPERIOD_SHIFT = 24;
inline constexpr uint32_t TIMINCA_INCVALUE_MASK = 0x00FFFFFF;
inline constexpr uint32_t GCR_RXD_NO_SNOOP = 0x00000001;
inline constexpr uint32_t GCR_RXDSCW_NO_SNOOP = 0x00000002;
inline constexpr uint32_t GCR_RXDSCR_NO_SNOOP = 0x00000004;
inline constexpr uint32_t GCR_TXD_NO_SNOOP = 0x00000008;
inline constexpr uint32_t GCR_TXDSCW_NO_SNOOP = 0x00000010;
inline constexpr uint32_t GCR_TXDSCR_NO_SNOOP = 0x00000020;
inline constexpr uint32_t PCIE_NO_SNOOP_ALL = (GCR_RXD_NO_SNOOP         |  			   GCR_RXDSCW_NO_SNOOP      |  			   GCR_RXDSCR_NO_SNOOP      |  			   GCR_TXD_NO_SNOOP         |  			   GCR_TXDSCW_NO_SNOOP      |  			   GCR_TXDSCR_NO_SNOOP);
inline constexpr uint32_t EECD_SK = 0x00000001;  // NVM Clock
inline constexpr uint32_t EECD_CS = 0x00000002;  // NVM Chip Select
inline constexpr uint32_t EECD_DI = 0x00000004;  // NVM Data In
inline constexpr uint32_t EECD_DO = 0x00000008;  // NVM Data Out
inline constexpr uint32_t EECD_REQ = 0x00000040;  // NVM Access Request
inline constexpr uint32_t EECD_GNT = 0x00000080;  // NVM Access Grant
inline constexpr uint32_t EECD_PRES = 0x00000100;  // NVM Present
inline constexpr uint32_t EECD_SIZE = 0x00000200;  // NVM Size (0=64 word 1=256 word)
inline constexpr uint32_t EECD_ADDR_BITS = 0x00000400;
inline constexpr uint32_t NVM_GRANT_ATTEMPTS = 1000;  // NVM # attempts to gain grant
inline constexpr uint32_t EECD_AUTO_RD = 0x00000200;  // NVM Auto Read done
inline constexpr uint32_t EECD_SIZE_EX_MASK = 0x00007800;  // NVM Size
inline constexpr uint32_t EECD_SIZE_EX_SHIFT = 11;
inline constexpr uint32_t EECD_FLUPD = 0x00080000;  // Update FLASH
inline constexpr uint32_t EECD_AUPDEN = 0x00100000;  // Enable Autonomous FLASH update
inline constexpr uint32_t EECD_SEC1VAL = 0x00400000;  // Sector One Valid
inline constexpr uint32_t EECD_SEC1VAL_VALID_MASK = (EECD_AUTO_RD | EECD_PRES);
inline constexpr uint32_t NVM_RW_REG_DATA = 16;  // Offset to data in NVM r/w regs
inline constexpr uint32_t NVM_RW_REG_DONE = 2;  // Offset to READ/WRITE done bit
inline constexpr uint32_t NVM_RW_REG_START = 1;  // Start operation
inline constexpr uint32_t NVM_RW_ADDR_SHIFT = 2;  // Shift to the address bits
inline constexpr uint32_t NVM_POLL_WRITE = 1;  // Flag for polling write complete
inline constexpr uint32_t NVM_POLL_READ = 0;  // Flag for polling read complete
inline constexpr uint32_t FLASH_UPDATES = 2000;
inline constexpr uint32_t NVM_COMPAT = 0x0003;
inline constexpr uint32_t NVM_ID_LED_SETTINGS = 0x0004;
inline constexpr uint32_t NVM_FUTURE_INIT_WORD1 = 0x0019;
inline constexpr uint32_t NVM_COMPAT_VALID_CSUM = 0x0001;
inline constexpr uint32_t NVM_FUTURE_INIT_WORD1_VALID_CSUM = 0x0040;
inline constexpr uint32_t NVM_INIT_CONTROL2_REG = 0x000F;
inline constexpr uint32_t NVM_INIT_CONTROL3_PORT_B = 0x0014;
inline constexpr uint32_t NVM_INIT_3GIO_3 = 0x001A;
inline constexpr uint32_t NVM_INIT_CONTROL3_PORT_A = 0x0024;
inline constexpr uint32_t NVM_CFG = 0x0012;
inline constexpr uint32_t NVM_ALT_MAC_ADDR_PTR = 0x0037;
inline constexpr uint32_t NVM_CHECKSUM_REG = 0x003F;
inline constexpr uint32_t NVM_CFG_DONE_PORT_0 = 0x40000;  // MNG config cycle done
inline constexpr uint32_t NVM_CFG_DONE_PORT_1 = 0x80000;  // ...for second port
inline constexpr uint32_t NVM_WORD0F_PAUSE_MASK = 0x3000;
inline constexpr uint32_t NVM_WORD0F_PAUSE = 0x1000;
inline constexpr uint32_t NVM_WORD0F_ASM_DIR = 0x2000;
inline constexpr uint32_t NVM_WORD1A_ASPM_MASK = 0x000C;
inline constexpr uint32_t NVM_COMPAT_LOM = 0x0800;
inline constexpr uint32_t PBANUM_LENGTH = 11;
inline constexpr uint32_t NVM_SUM = 0xBABA;
inline constexpr uint32_t NVM_CHECKSUM_UNINITIALIZED = 0xFFFF;
inline constexpr uint32_t NVM_PBA_OFFSET_0 = 8;
inline constexpr uint32_t NVM_PBA_OFFSET_1 = 9;
inline constexpr uint32_t NVM_PBA_PTR_GUARD = 0xFAFA;
inline constexpr uint32_t NVM_WORD_SIZE_BASE_SHIFT = 6;
inline constexpr uint32_t NVM_MAX_RETRY_SPI = 5000;  // Max wait of 5ms, for RDY signal
inline constexpr uint32_t NVM_READ_OPCODE_SPI = 0x03;  // NVM read opcode
inline constexpr uint32_t NVM_WRITE_OPCODE_SPI = 0x02;  // NVM write opcode
inline constexpr uint32_t NVM_A8_OPCODE_SPI = 0x08;  // opcode bit-3 = address bit-8
inline constexpr uint32_t NVM_WREN_OPCODE_SPI = 0x06;  // NVM set Write Enable latch
inline constexpr uint32_t NVM_RDSR_OPCODE_SPI = 0x05;  // NVM read Status register
inline constexpr uint32_t NVM_STATUS_RDY_SPI = 0x01;
inline constexpr uint32_t ID_LED_RESERVED_0000 = 0x0000;
inline constexpr uint32_t ID_LED_RESERVED_FFFF = 0xFFFF;
inline constexpr uint32_t ID_LED_DEF1_DEF2 = 0x1;
inline constexpr uint32_t ID_LED_DEF1_ON2 = 0x2;
inline constexpr uint32_t ID_LED_DEF1_OFF2 = 0x3;
inline constexpr uint32_t ID_LED_ON1_DEF2 = 0x4;
inline constexpr uint32_t ID_LED_ON1_ON2 = 0x5;
inline constexpr uint32_t ID_LED_ON1_OFF2 = 0x6;
inline constexpr uint32_t ID_LED_OFF1_DEF2 = 0x7;
inline constexpr uint32_t ID_LED_OFF1_ON2 = 0x8;
inline constexpr uint32_t ID_LED_OFF1_OFF2 = 0x9;
inline constexpr uint32_t IGP_ACTIVITY_LED_MASK = 0xFFFFF0FF;
inline constexpr uint32_t IGP_ACTIVITY_LED_ENABLE = 0x0300;
inline constexpr uint32_t IGP_LED3_MODE = 0x07000000;
inline constexpr uint32_t PCI_HEADER_TYPE_REGISTER = 0x0E;
inline constexpr uint32_t PHY_REVISION_MASK = 0xFFFFFFF0;
inline constexpr uint32_t MAX_PHY_REG_ADDRESS = 0x1F;  // 5 bit address bus (0-0x1F)
inline constexpr uint32_t MAX_PHY_MULTI_PAGE_REG = 0xF;
inline constexpr uint32_t M88E1000_E_PHY_ID = 0x01410C50;
inline constexpr uint32_t M88E1000_I_PHY_ID = 0x01410C30;
inline constexpr uint32_t M88E1011_I_PHY_ID = 0x01410C20;
inline constexpr uint32_t IGP01E1000_I_PHY_ID = 0x02A80380;
inline constexpr uint32_t M88E1111_I_PHY_ID = 0x01410CC0;
inline constexpr uint32_t GG82563_E_PHY_ID = 0x01410CA0;
inline constexpr uint32_t IGP03E1000_E_PHY_ID = 0x02A80390;
inline constexpr uint32_t IFE_E_PHY_ID = 0x02A80330;
inline constexpr uint32_t IFE_PLUS_E_PHY_ID = 0x02A80320;
inline constexpr uint32_t IFE_C_E_PHY_ID = 0x02A80310;
inline constexpr uint32_t BME1000_E_PHY_ID = 0x01410CB0;
inline constexpr uint32_t BME1000_E_PHY_ID_R2 = 0x01410CB1;
inline constexpr uint32_t I82577_E_PHY_ID = 0x01540050;
inline constexpr uint32_t I82578_E_PHY_ID = 0x004DD040;
inline constexpr uint32_t I82579_E_PHY_ID = 0x01540090;
inline constexpr uint32_t I217_E_PHY_ID = 0x015400A0;
inline constexpr uint32_t M88E1000_PHY_SPEC_CTRL = 0x10;  // PHY Specific Control Register
inline constexpr uint32_t M88E1000_PHY_SPEC_STATUS = 0x11;  // PHY Specific Status Register
inline constexpr uint32_t M88E1000_EXT_PHY_SPEC_CTRL = 0x14;  // Extended PHY Specific Control
inline constexpr uint32_t M88E1000_PHY_PAGE_SELECT = 0x1D;  // Reg 29 for page number setting
inline constexpr uint32_t M88E1000_PHY_GEN_CONTROL = 0x1E;  // Its meaning depends on reg 29
inline constexpr uint32_t M88E1000_PSCR_POLARITY_REVERSAL = 0x0002;  // 1=Polarity Reversal enabled
inline constexpr uint32_t M88E1000_PSCR_MDI_MANUAL_MODE = 0x0000;  // MDI Crossover Mode bits 6:5
inline constexpr uint32_t M88E1000_PSCR_MDIX_MANUAL_MODE = 0x0020;  // Manual MDIX configuration
inline constexpr uint32_t M88E1000_PSCR_AUTO_X_1000T = 0x0040;
inline constexpr uint32_t M88E1000_PSCR_AUTO_X_MODE = 0x0060;
inline constexpr uint32_t M88E1000_PSCR_ASSERT_CRS_ON_TX = 0x0800;  // 1=Assert CRS on Transmit
inline constexpr uint32_t M88E1000_PSSR_REV_POLARITY = 0x0002;  // 1=Polarity reversed
inline constexpr uint32_t M88E1000_PSSR_DOWNSHIFT = 0x0020;  // 1=Downshifted
inline constexpr uint32_t M88E1000_PSSR_MDIX = 0x0040;  // 1=MDIX; 0=MDI
inline constexpr uint32_t M88E1000_PSSR_CABLE_LENGTH = 0x0380;
inline constexpr uint32_t M88E1000_PSSR_SPEED = 0xC000;  // Speed, bits 14:15
inline constexpr uint32_t M88E1000_PSSR_1000MBS = 0x8000;  // 10=1000Mbs
inline constexpr uint32_t M88E1000_PSSR_CABLE_LENGTH_SHIFT = 7;
inline constexpr uint32_t M88E1000_EPSCR_MASTER_DOWNSHIFT_MASK = 0x0C00;
inline constexpr uint32_t M88E1000_EPSCR_MASTER_DOWNSHIFT_1X = 0x0000;
inline constexpr uint32_t M88E1000_EPSCR_SLAVE_DOWNSHIFT_MASK = 0x0300;
inline constexpr uint32_t M88E1000_EPSCR_SLAVE_DOWNSHIFT_1X = 0x0100;
inline constexpr uint32_t M88E1000_EPSCR_TX_CLK_25 = 0x0070;  // 25 MHz TX_CLK
inline constexpr uint32_t M88EC018_EPSCR_DOWNSHIFT_COUNTER_MASK = 0x0E00;
inline constexpr uint32_t M88EC018_EPSCR_DOWNSHIFT_COUNTER_5X = 0x0800;
inline constexpr uint32_t I82578_EPSCR_DOWNSHIFT_ENABLE = 0x0020;
inline constexpr uint32_t I82578_EPSCR_DOWNSHIFT_COUNTER_MASK = 0x001C;
inline constexpr uint32_t BME1000_PSCR_ENABLE_DOWNSHIFT = 0x0800;  // 1 = enable downshift
inline constexpr uint32_t GG82563_PAGE_SHIFT = 5;
inline constexpr uint32_t GG82563_MIN_ALT_REG = 30;
inline constexpr uint32_t MDIC_REG_MASK = 0x001F0000;
inline constexpr uint32_t MDIC_REG_SHIFT = 16;
inline constexpr uint32_t MDIC_PHY_SHIFT = 21;
inline constexpr uint32_t MDIC_OP_WRITE = 0x04000000;
inline constexpr uint32_t MDIC_OP_READ = 0x08000000;
inline constexpr uint32_t MDIC_READY = 0x10000000;
inline constexpr uint32_t MDIC_ERROR = 0x40000000;
inline constexpr uint32_t GEN_POLL_TIMEOUT = 640;
inline constexpr uint32_t FEXTNVM12_PHYPD_CTRL_MASK = 0x00C00000;
inline constexpr uint32_t FEXTNVM12_PHYPD_CTRL_P1 = 0x00800000;

// ── 前向引用常量：Linux 宏靠预处理器展开，C++ constexpr 要求先声明 ──
// 只把这三条挪到依赖项之后，数值/语义不变。
inline constexpr uint32_t IMS_ENABLE_MASK = (  	IMS_RXT0   |     	IMS_TXDW   |     	IMS_RXDMT0 |     	IMS_RXSEQ  |     	IMS_LSC);
inline constexpr uint32_t IMS_OTHER_MASK = (  	IMS_LSC  |  	IMS_RXO  |  	IMS_MDAC |  	IMS_SRPD |  	IMS_ACK  |  	IMS_MNG);
inline constexpr uint32_t ID_LED_DEFAULT = ((ID_LED_OFF1_ON2  << 12) |  			      (ID_LED_OFF1_OFF2 <<  8) |  			      (ID_LED_DEF1_DEF2 <<  4) |  			      (ID_LED_DEF1_DEF2));

// ── PHY 页/寄存器编码（GG82563 专用；I219 的集成 PHY 不走这条，但契约保留）──
inline constexpr uint32_t GG82563_REG(uint32_t page, uint32_t reg)
{
    return (page << GG82563_PAGE_SHIFT) | (reg & MAX_PHY_REG_ADDRESS);
}
inline constexpr uint32_t GG82563_PHY_SPEC_CTRL = GG82563_REG(0, 16);  // PHY Specific Control
inline constexpr uint32_t GG82563_PHY_PAGE_SELECT = GG82563_REG(0, 22);  // Page Select
inline constexpr uint32_t GG82563_PHY_SPEC_CTRL_2 = GG82563_REG(0, 26);  // PHY Specific Control 2
inline constexpr uint32_t GG82563_PHY_PAGE_SELECT_ALT = GG82563_REG(0, 29);  // Alternate Page Select
inline constexpr uint32_t GG82563_PHY_MAC_SPEC_CTRL = GG82563_REG(2, 21);  // MAC Specific Control Register
inline constexpr uint32_t GG82563_PHY_DSP_DISTANCE = GG82563_REG(5, 26);  // DSP Distance
inline constexpr uint32_t GG82563_PHY_KMRN_MODE_CTRL = GG82563_REG(193, 16);  // Kumeran Mode Control
inline constexpr uint32_t GG82563_PHY_PWR_MGMT_CTRL = GG82563_REG(193, 20);  // Power Management Control
inline constexpr uint32_t GG82563_PHY_INBAND_CTRL = GG82563_REG(194, 18);  // Inband Control

// regs.h 里的 I82579_DFT_CTRL 不是 BAR0 偏移（PHY page/reg 编码），
// 因此从 e1000e_regs.h 移到这里，与 GG82563_REG 同一编码。
inline constexpr uint32_t I82579_DFT_CTRL = GG82563_REG(769, 20);

// ════════════════════════════════════════════════════════════════
// I219 / PCH 生命周期（init/shutdown）契约
//
// 来源：Linux 7.2.10 e1000e/{ich8lan.c,ich8lan.h,phy.c,phy.h,manage.h,
//       netdev.c,defines.h}。命名去掉 E1000_ 前缀后 1:1 保留，
//       以便与 Linux 源逐条 grep 对拍。
//
// 这一段只收“I219 MAC + 集成 PHY（i217）bring-up 真正用到”的位；
// 数值和表达式原样照抄，不做化简。
// ════════════════════════════════════════════════════════════════

inline constexpr uint32_t BIT(uint32_t n) { return 1u << n; }

// ── FW Semaphore（FWSM）── ich8lan.h / manage.h
inline constexpr uint32_t ICH_FWSM_RSPCIPHY = 0x00000040;  // Reset PHY on PCI Reset
inline constexpr uint32_t ICH_FWSM_FW_VALID = 0x00008000;  // FW Valid bit
inline constexpr uint32_t FWSM_ULP_CFG_DONE = 0x00000400;  // Low power cfg done
inline constexpr uint32_t FWSM_WLOCK_MAC_MASK = 0x00000380;
inline constexpr uint32_t FWSM_WLOCK_MAC_SHIFT = 7;
inline constexpr uint32_t ICH_MNG_IAMT_MODE = 0x2;
inline constexpr uint32_t FWSM_MODE_MASK = 0x0000000E;
inline constexpr uint32_t FWSM_MODE_SHIFT = 1;

// ── Host-to-ME（H2ME）── ich8lan.h
inline constexpr uint32_t H2ME_START_DPG = 0x00000001;
inline constexpr uint32_t H2ME_EXIT_DPG = 0x00000002;
inline constexpr uint32_t H2ME_ULP = 0x00000800;
inline constexpr uint32_t H2ME_ENFORCE_SETTINGS = 0x00001000;

// ── Future-Extended NVM 位 ── ich8lan.h
inline constexpr uint32_t FEXTNVM_SW_CONFIG_ICH8M = (1u << 27);
inline constexpr uint32_t FEXTNVM7_DISABLE_SMB_PERST = 0x00000020;
inline constexpr uint32_t FEXTNVM7_SIDE_CLK_UNGATE = 0x00000004;
inline constexpr uint32_t FEXTNVM9_IOSFSB_CLKGATE_DIS = 0x00000800;
inline constexpr uint32_t FEXTNVM9_IOSFSB_CLKREQ_DIS = 0x00001000;
inline constexpr uint32_t FEXTNVM11_DISABLE_MULR_FIX = 0x00002000;
inline constexpr uint32_t FEXTNVM3_PHY_CFG_COUNTER_MASK = 0x0C000000;
inline constexpr uint32_t FEXTNVM3_PHY_CFG_COUNTER_50MSEC = 0x08000000;

// ── CTRL_EXT / TARC / RXDCTL / FFLT_DBG ──
// BIT(22) 在 Linux 源里没有名字，保持同样的裸位写法。
inline constexpr uint32_t CTRL_EXT_BIT22 = 0x00400000;
inline constexpr uint32_t TXDCTL_BIT22 = 0x00400000;
inline constexpr uint32_t FFLT_DBG_DONT_GATE_WAKE_DMA_CLK = 0x00001000;
inline constexpr uint32_t RXDCTL_THRESH_UNIT_DESC = 0x01000000;

// ── PCIe GCR（no-snoop 全清）── defines.h
// 六个 GCR_* / PCIE_NO_SNOOP_ALL 已在上面的 defines.h 移植段落里定义，
// 这里只复用，不重复。

// ── I219 描述符环 hang 复位（netdev.c e1000_flush_desc_rings）──
inline constexpr uint32_t PCICFG_DESC_RING_STATUS = 0x00E4;  // PCI config space
inline constexpr uint32_t FLUSH_DESC_REQUIRED = 0x0100;

// ── 超时 / 水位（ich8lan.h / netdev.c）──
inline constexpr uint32_t SW_FLAG_TIMEOUT = 1000;       // ms
inline constexpr uint32_t ICH8_LAN_INIT_TIMEOUT = 1500; // iterations of ~150us
inline constexpr uint32_t CHECK_RESET_BLOCK_COUNT = 30; // ich8lan.c check_reset_block
inline constexpr uint32_t PHY_WUC_TOGGLE_POLL_COUNT = 20;
inline constexpr uint32_t FC_HIGH_WATER_PCH = 0x05C20;   // netdev.c e1000e_reset
inline constexpr uint32_t FC_LOW_WATER_PCH = 0x05048;
inline constexpr uint32_t FC_PAUSE_TIME_PCH = 0xFFFF;
inline constexpr uint32_t FC_REFRESH_TIME_PCH = 0xFFFF;
inline constexpr uint32_t PBA_26K = 0x001A;             // ei->pba (board_pch_mtp)
inline constexpr uint32_t PCH_LPT_RAR_ENTRIES = 12;      // RAR[0] + SHRA[0..10]
inline constexpr uint32_t PCH_MTA_REG_COUNT = 32;        // mac->mta_reg_count
inline constexpr uint32_t ETH_P_8021Q = 0x8100;          // netdev.c ew32(VET, ...)

// ── MII / PHY 寄存器与位（phy.h / phy.c / ich8lan.h）──
inline constexpr uint32_t MII_BMCR = 0x00;
inline constexpr uint32_t MII_BMSR = 0x01;
inline constexpr uint32_t MII_PHYSID1 = 0x02;
inline constexpr uint32_t MII_PHYSID2 = 0x03;
inline constexpr uint32_t MII_ADVERTISE = 0x04;
inline constexpr uint32_t MII_LPA = 0x05;
inline constexpr uint32_t MII_CTRL1000 = 0x09;

inline constexpr uint32_t BMCR_ANRESTART = 0x00000200;
inline constexpr uint32_t BMCR_PDOWN = 0x00000800;
inline constexpr uint32_t BMCR_ANENABLE = 0x00001000;
inline constexpr uint32_t BMSR_LSTATUS = 0x0004;
inline constexpr uint32_t BMSR_ANEGCOMPLETE = 0x0020;

inline constexpr uint32_t ADVERTISE_PAUSE_CAP = 0x0400;
inline constexpr uint32_t ADVERTISE_PAUSE_ASYM = 0x0800;

// MII 寄存器位（linux/mii.h）。注意与上面的“内部广告掩码”
// ADVERTISE_10_HALF（带下划线、0x0001）不是同一个命名空间：
//   · autoneg_advertised 用带下划线的内部掩码；
//   · MII_ADVERTISE / MII_CTRL1000 寄存器用这里的不带下划线位。
inline constexpr uint32_t ADVERTISE_10HALF = 0x0020;
inline constexpr uint32_t ADVERTISE_10FULL = 0x0040;
inline constexpr uint32_t ADVERTISE_100HALF = 0x0080;
inline constexpr uint32_t ADVERTISE_100FULL = 0x0100;
inline constexpr uint32_t ADVERTISE_1000HALF = 0x0100;   // MII_CTRL1000
inline constexpr uint32_t ADVERTISE_1000FULL = 0x0200;   // MII_CTRL1000
inline constexpr uint32_t LPA_PAUSE_CAP = 0x0400;
inline constexpr uint32_t LPA_PAUSE_ASYM = 0x0800;
inline constexpr uint32_t CTL1000_ENABLE_MASTER = 0x1000;
inline constexpr uint32_t CTL1000_AS_MASTER = 0x0800;

inline constexpr uint32_t IGP01E1000_PHY_PAGE_SELECT = 0x1F;  // reg 31
inline constexpr uint32_t PHY_PAGE_SHIFT = 5;
inline constexpr uint32_t PHY_UPPER_SHIFT = 21;
inline constexpr uint32_t HV_INTC_FC_PAGE_START = 768;
inline constexpr uint32_t BM_PORT_CTRL_PAGE = 769;
inline constexpr uint32_t BM_WUC_PAGE = 800;
inline constexpr uint32_t HV_STATS_PAGE = 778;

// PHY page/reg 编码（ich8lan.h PHY_REG / phy.h BM_PHY_REG）
inline constexpr uint32_t PHY_REG(uint32_t page, uint32_t reg)
{
    return ((reg & MAX_PHY_REG_ADDRESS) |
            ((page & 0xFFFFu) << PHY_PAGE_SHIFT) |
            (((reg & ~MAX_PHY_REG_ADDRESS) << (PHY_UPPER_SHIFT - PHY_PAGE_SHIFT))));
}
inline constexpr uint32_t BM_PHY_REG_PAGE(uint32_t offset)
{
    return ((offset >> PHY_PAGE_SHIFT) & 0xFFFFu);
}
inline constexpr uint32_t BM_PHY_REG_NUM(uint32_t offset)
{
    return ((offset & MAX_PHY_REG_ADDRESS) |
            ((offset >> (PHY_UPPER_SHIFT - PHY_PAGE_SHIFT)) & ~MAX_PHY_REG_ADDRESS));
}

inline constexpr uint32_t BM_PORT_GEN_CFG = PHY_REG(BM_PORT_CTRL_PAGE, 17);
inline constexpr uint32_t BM_WUC_HOST_WU_BIT = 0x0010;  // BIT(4)
inline constexpr uint32_t CV_SMB_CTRL = PHY_REG(BM_PORT_CTRL_PAGE, 23);
inline constexpr uint32_t CV_SMB_CTRL_FORCE_SMBUS = 0x0001;
inline constexpr uint32_t HV_OEM_BITS = PHY_REG(768, 25);
inline constexpr uint32_t HV_OEM_BITS_LPLU = 0x0004;
inline constexpr uint32_t HV_OEM_BITS_GBE_DIS = 0x0040;
inline constexpr uint32_t HV_OEM_BITS_RESTART_AN = 0x0400;
inline constexpr uint32_t HV_PM_CTRL = PHY_REG(770, 17);
inline constexpr uint32_t HV_PM_CTRL_K1_ENABLE = 0x4000;
inline constexpr uint32_t I217_PHY_TIMEOUTS_REG = PHY_REG(770, 21);
inline constexpr uint32_t I217_PHY_TIMEOUTS_K1_EXIT_TO_MASK = 0x0FC0;
inline constexpr uint32_t I218_ULP_CONFIG1 = PHY_REG(779, 16);
inline constexpr uint32_t I218_ULP_CONFIG1_START = 0x0001;
inline constexpr uint32_t I218_ULP_CONFIG1_IND = 0x0004;
inline constexpr uint32_t I218_ULP_CONFIG1_STICKY_ULP = 0x0010;
inline constexpr uint32_t I218_ULP_CONFIG1_INBAND_EXIT = 0x0020;
inline constexpr uint32_t I218_ULP_CONFIG1_WOL_HOST = 0x0040;
inline constexpr uint32_t I218_ULP_CONFIG1_RESET_TO_SMBUS = 0x0100;
inline constexpr uint32_t I218_ULP_CONFIG1_EN_ULP_LANPHYPC = 0x0400;
inline constexpr uint32_t I218_ULP_CONFIG1_DIS_CLR_STICKY_ON_PERST = 0x0800;
inline constexpr uint32_t I218_ULP_CONFIG1_DISABLE_SMB_PERST = 0x1000;

inline constexpr uint32_t I82577_CFG_REG = 22;
inline constexpr uint32_t I82577_CFG_ASSERT_CRS_ON_TX = 0x8000;   // BIT(15)
inline constexpr uint32_t I82577_CFG_ENABLE_DOWNSHIFT = (3u << 10);
inline constexpr uint32_t I82577_PHY_CTRL_2 = 18;
inline constexpr uint32_t I82577_PHY_CTRL2_MANUAL_MDIX = 0x0200;
inline constexpr uint32_t I82577_PHY_CTRL2_AUTO_MDI_MDIX = 0x0400;
inline constexpr uint32_t I82577_PHY_CTRL2_MDIX_CFG_MASK = 0x0600;

// PHY 类型：只保留本文件用得到的 + 相邻家族，顺序与 hw.h 一致。
enum class phy_kind : uint8_t {
    unknown = 0,
    m88,
    igp_2,
    igp_3,
    ife,
    bm,
    p_82578,
    p_82577,
    p_82579,
    i217,
};

// 流控模式（hw.h e1000_fc_type）
enum class fc_mode : uint32_t {
    none = 0,
    rx_pause = 1,
    tx_pause = 2,
    full = 3,
};

} // namespace defs

// 器件 ID 单独一层：probe 只按 class 02/00 + vendor 找设备，ID 表用于日志标注。
namespace dev_id {
inline constexpr uint16_t E1000_DEV_ID_82571EB_COPPER = 0x105Eu;
inline constexpr uint16_t E1000_DEV_ID_82571EB_FIBER = 0x105Fu;
inline constexpr uint16_t E1000_DEV_ID_82571EB_SERDES = 0x1060u;
inline constexpr uint16_t E1000_DEV_ID_82571EB_QUAD_COPPER = 0x10A4u;
inline constexpr uint16_t E1000_DEV_ID_82571PT_QUAD_COPPER = 0x10D5u;
inline constexpr uint16_t E1000_DEV_ID_82571EB_QUAD_FIBER = 0x10A5u;
inline constexpr uint16_t E1000_DEV_ID_82571EB_QUAD_COPPER_LP = 0x10BCu;
inline constexpr uint16_t E1000_DEV_ID_82571EB_SERDES_DUAL = 0x10D9u;
inline constexpr uint16_t E1000_DEV_ID_82571EB_SERDES_QUAD = 0x10DAu;
inline constexpr uint16_t E1000_DEV_ID_82572EI_COPPER = 0x107Du;
inline constexpr uint16_t E1000_DEV_ID_82572EI_FIBER = 0x107Eu;
inline constexpr uint16_t E1000_DEV_ID_82572EI_SERDES = 0x107Fu;
inline constexpr uint16_t E1000_DEV_ID_82572EI = 0x10B9u;
inline constexpr uint16_t E1000_DEV_ID_82573E = 0x108Bu;
inline constexpr uint16_t E1000_DEV_ID_82573E_IAMT = 0x108Cu;
inline constexpr uint16_t E1000_DEV_ID_82573L = 0x109Au;
inline constexpr uint16_t E1000_DEV_ID_82574L = 0x10D3u;
inline constexpr uint16_t E1000_DEV_ID_82574LA = 0x10F6u;
inline constexpr uint16_t E1000_DEV_ID_82583V = 0x150Cu;
inline constexpr uint16_t E1000_DEV_ID_80003ES2LAN_COPPER_DPT = 0x1096u;
inline constexpr uint16_t E1000_DEV_ID_80003ES2LAN_SERDES_DPT = 0x1098u;
inline constexpr uint16_t E1000_DEV_ID_80003ES2LAN_COPPER_SPT = 0x10BAu;
inline constexpr uint16_t E1000_DEV_ID_80003ES2LAN_SERDES_SPT = 0x10BBu;
inline constexpr uint16_t E1000_DEV_ID_ICH8_82567V_3 = 0x1501u;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IGP_M_AMT = 0x1049u;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IGP_AMT = 0x104Au;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IGP_C = 0x104Bu;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IFE = 0x104Cu;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IFE_GT = 0x10C4u;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IFE_G = 0x10C5u;
inline constexpr uint16_t E1000_DEV_ID_ICH8_IGP_M = 0x104Du;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IGP_AMT = 0x10BDu;
inline constexpr uint16_t E1000_DEV_ID_ICH9_BM = 0x10E5u;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IGP_M_AMT = 0x10F5u;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IGP_M = 0x10BFu;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IGP_M_V = 0x10CBu;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IGP_C = 0x294Cu;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IFE = 0x10C0u;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IFE_GT = 0x10C3u;
inline constexpr uint16_t E1000_DEV_ID_ICH9_IFE_G = 0x10C2u;
inline constexpr uint16_t E1000_DEV_ID_ICH10_R_BM_LM = 0x10CCu;
inline constexpr uint16_t E1000_DEV_ID_ICH10_R_BM_LF = 0x10CDu;
inline constexpr uint16_t E1000_DEV_ID_ICH10_R_BM_V = 0x10CEu;
inline constexpr uint16_t E1000_DEV_ID_ICH10_D_BM_LM = 0x10DEu;
inline constexpr uint16_t E1000_DEV_ID_ICH10_D_BM_LF = 0x10DFu;
inline constexpr uint16_t E1000_DEV_ID_ICH10_D_BM_V = 0x1525u;
inline constexpr uint16_t E1000_DEV_ID_PCH_M_HV_LM = 0x10EAu;
inline constexpr uint16_t E1000_DEV_ID_PCH_M_HV_LC = 0x10EBu;
inline constexpr uint16_t E1000_DEV_ID_PCH_D_HV_DM = 0x10EFu;
inline constexpr uint16_t E1000_DEV_ID_PCH_D_HV_DC = 0x10F0u;
inline constexpr uint16_t E1000_DEV_ID_PCH2_LV_LM = 0x1502u;
inline constexpr uint16_t E1000_DEV_ID_PCH2_LV_V = 0x1503u;
inline constexpr uint16_t E1000_DEV_ID_PCH_LPT_I217_LM = 0x153Au;
inline constexpr uint16_t E1000_DEV_ID_PCH_LPT_I217_V = 0x153Bu;
inline constexpr uint16_t E1000_DEV_ID_PCH_LPTLP_I218_LM = 0x155Au;
inline constexpr uint16_t E1000_DEV_ID_PCH_LPTLP_I218_V = 0x1559u;
inline constexpr uint16_t E1000_DEV_ID_PCH_I218_LM2 = 0x15A0u;
inline constexpr uint16_t E1000_DEV_ID_PCH_I218_V2 = 0x15A1u;
inline constexpr uint16_t E1000_DEV_ID_PCH_I218_LM3 = 0x15A2u;
inline constexpr uint16_t E1000_DEV_ID_PCH_I218_V3 = 0x15A3u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_LM = 0x156Fu;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_V = 0x1570u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_LM2 = 0x15B7u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_V2 = 0x15B8u;
inline constexpr uint16_t E1000_DEV_ID_PCH_LBG_I219_LM3 = 0x15B9u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_LM4 = 0x15D7u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_V4 = 0x15D8u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_LM5 = 0x15E3u;
inline constexpr uint16_t E1000_DEV_ID_PCH_SPT_I219_V5 = 0x15D6u;
inline constexpr uint16_t E1000_DEV_ID_PCH_CNP_I219_LM6 = 0x15BDu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CNP_I219_V6 = 0x15BEu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CNP_I219_LM7 = 0x15BBu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CNP_I219_V7 = 0x15BCu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ICP_I219_LM8 = 0x15DFu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ICP_I219_V8 = 0x15E0u;
inline constexpr uint16_t E1000_DEV_ID_PCH_ICP_I219_LM9 = 0x15E1u;
inline constexpr uint16_t E1000_DEV_ID_PCH_ICP_I219_V9 = 0x15E2u;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_LM10 = 0x0D4Eu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_V10 = 0x0D4Fu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_LM11 = 0x0D4Cu;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_V11 = 0x0D4Du;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_LM12 = 0x0D53u;
inline constexpr uint16_t E1000_DEV_ID_PCH_CMP_I219_V12 = 0x0D55u;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_LM13 = 0x15FBu;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_V13 = 0x15FCu;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_LM14 = 0x15F9u;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_V14 = 0x15FAu;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_LM15 = 0x15F4u;
inline constexpr uint16_t E1000_DEV_ID_PCH_TGP_I219_V15 = 0x15F5u;
inline constexpr uint16_t E1000_DEV_ID_PCH_RPL_I219_LM23 = 0x0DC5u;
inline constexpr uint16_t E1000_DEV_ID_PCH_RPL_I219_V23 = 0x0DC6u;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_LM16 = 0x1A1Eu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_V16 = 0x1A1Fu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_LM17 = 0x1A1Cu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_V17 = 0x1A1Du;
inline constexpr uint16_t E1000_DEV_ID_PCH_RPL_I219_LM22 = 0x0DC7u;
inline constexpr uint16_t E1000_DEV_ID_PCH_RPL_I219_V22 = 0x0DC8u;
inline constexpr uint16_t E1000_DEV_ID_PCH_MTP_I219_LM18 = 0x550Au;
inline constexpr uint16_t E1000_DEV_ID_PCH_MTP_I219_V18 = 0x550Bu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_LM19 = 0x550Cu;
inline constexpr uint16_t E1000_DEV_ID_PCH_ADP_I219_V19 = 0x550Du;
inline constexpr uint16_t E1000_DEV_ID_PCH_LNP_I219_LM20 = 0x550Eu;
inline constexpr uint16_t E1000_DEV_ID_PCH_LNP_I219_V20 = 0x550Fu;
inline constexpr uint16_t E1000_DEV_ID_PCH_LNP_I219_LM21 = 0x5510u;
inline constexpr uint16_t E1000_DEV_ID_PCH_LNP_I219_V21 = 0x5511u;
inline constexpr uint16_t E1000_DEV_ID_PCH_ARL_I219_LM24 = 0x57A0u;
inline constexpr uint16_t E1000_DEV_ID_PCH_ARL_I219_V24 = 0x57A1u;
inline constexpr uint16_t E1000_DEV_ID_PCH_PTP_I219_LM25 = 0x57B3u;
inline constexpr uint16_t E1000_DEV_ID_PCH_PTP_I219_V25 = 0x57B4u;
inline constexpr uint16_t E1000_DEV_ID_PCH_PTP_I219_LM27 = 0x57B7u;
inline constexpr uint16_t E1000_DEV_ID_PCH_PTP_I219_V27 = 0x57B8u;
inline constexpr uint16_t E1000_DEV_ID_PCH_NVL_I219_LM29 = 0x57B9u;
inline constexpr uint16_t E1000_DEV_ID_PCH_NVL_I219_V29 = 0x57BAu;

} // namespace dev_id
} // namespace e1000e
