#pragma once
/**
 * csr.hpp — Intel e1000e BAR0 寄存器偏移（硬件契约）
 *
 * 来源：Linux 7.3.5 `drivers/net/ethernet/intel/e1000e/regs.h`（全量），
 *       加家族专属偏移：
 *         · `ich8lan.h`  STRAP / H2ME / FCRTV_PCH / PCH_RAICC / LTRV；
 *         · `82571.h`    EITR_82574 / EIAC_82574；
 *         · `e1000.h`    PCICFG_DESC_RING_STATUS（PCI config space）；
 *         · `defines.h`  PCI_HEADER_TYPE_REGISTER / E1000_PCI_LTR_CAP_LPT。
 *
 * 范围：
 *   · `e1000e_abi::regs`        —— BAR0 内偏移（不含位语义，位在 csr_bits.hpp）；
 *   · `e1000e_abi::regs::pch`   —— PCH/ICH 家族才有意义的 BAR0 偏移；
 *   · `e1000e_abi::regs::e82574`—— 82574 专属偏移；
 *   · `e1000e_abi::regs::pci_cfg` —— PCI 配置空间偏移（不是 BAR0）。
 *
 * 纪律：
 *   · 同一偏移在不同家族有多个语义（如 0x28 = FCAL / FEXTNVM、
 *     0x2C = FCAH / FEXT、0x10 = EECD / FEXTNVM6、0xE4 = IVAR / FEXTNVM7）
 *     ——两个名字都保留，不做合并；合并会让下一个人无法判断“这颗芯片上
 *     该信哪个名字”。
 *   · 数组/索引寄存器保留 Linux 公式形状，改成 constexpr 函数；
 *     不做数值化简，便于与源对拍。
 *   · 只给偏移，不给位宽与读写语义的代码表达——读写语义写在行尾注释
 *     （RW / RO / WO / W1C / R-clr），访问宽度由调用侧的 MMIO 助手决定。
 *   · 偏移是 “BAR0 + offset”，不是物理地址。
 *   · I210/I211 属于 igb，寄存器模型不同，不在本表。
 */
#include "abi/base_types.h"

namespace e1000e_abi {
namespace regs {

// ════════════════════════════════════════════════════════════════
// 基础 CSR（regs.h）
// ════════════════════════════════════════════════════════════════
inline constexpr u32 CTRL        = 0x00000; // Device Control - RW
inline constexpr u32 STATUS      = 0x00008; // Device Status - RO
inline constexpr u32 EECD        = 0x00010; // EEPROM/Flash Control - RW
inline constexpr u32 EERD        = 0x00014; // EEPROM Read - RW
inline constexpr u32 CTRL_EXT    = 0x00018; // Extended Device Control - RW
inline constexpr u32 FLA         = 0x0001C; // Flash Access - RW
inline constexpr u32 MDIC        = 0x00020; // MDI Control - RW
inline constexpr u32 SCTL        = 0x00024; // SerDes Control - RW
inline constexpr u32 FCAL        = 0x00028; // Flow Control Address Low - RW
inline constexpr u32 FCAH        = 0x0002C; // Flow Control Address High - RW（与 FEXT 同偏移）
inline constexpr u32 FEXT        = 0x0002C; // Future Extended - RW（与 FCAH 同偏移）
inline constexpr u32 FEXTNVM     = 0x00028; // Future Extended NVM - RW（与 FCAL 同偏移）
inline constexpr u32 FEXTNVM3    = 0x0003C; // Future Extended NVM 3 - RW
inline constexpr u32 FEXTNVM4    = 0x00024; // Future Extended NVM 4 - RW（与 SCTL 同偏移）
inline constexpr u32 FEXTNVM5    = 0x00014; // Future Extended NVM 5 - RW（与 EERD 同偏移）
inline constexpr u32 FEXTNVM6    = 0x00010; // Future Extended NVM 6 - RW（与 EECD 同偏移）
inline constexpr u32 FEXTNVM7    = 0x000E4; // Future Extended NVM 7 - RW（与 IVAR 同偏移）
inline constexpr u32 FEXTNVM8    = 0x5BB0;  // Future Extended NVM 8 - RW
inline constexpr u32 FEXTNVM9    = 0x5BB4;  // Future Extended NVM 9 - RW
inline constexpr u32 FEXTNVM11   = 0x5BBC;  // Future Extended NVM 11 - RW
inline constexpr u32 FEXTNVM12   = 0x5BC0;  // Future Extended NVM 12 - RW
inline constexpr u32 PCIEANACFG  = 0x00F18; // PCIE Analog Config
inline constexpr u32 DPGFR       = 0x00FAC; // Dynamic Power Gate Force Control Register
inline constexpr u32 FCT         = 0x00030; // Flow Control Type - RW
inline constexpr u32 VET         = 0x00038; // VLAN Ether Type - RW

// ── 中断 ────────────────────────────────────────────────────────
inline constexpr u32 ICR         = 0x000C0; // Interrupt Cause Read - R/clr
inline constexpr u32 ITR         = 0x000C4; // Interrupt Throttling Rate - RW
inline constexpr u32 ICS         = 0x000C8; // Interrupt Cause Set - WO
inline constexpr u32 IMS         = 0x000D0; // Interrupt Mask Set - RW
inline constexpr u32 IMC         = 0x000D8; // Interrupt Mask Clear - WO
inline constexpr u32 IAM         = 0x000E0; // Interrupt Acknowledge Auto Mask
inline constexpr u32 IVAR        = 0x000E4; // Interrupt Vector Allocation Register - RW（FEXTNVM7 别名）
inline constexpr u32 SVCR        = 0x000F0; // E1000_SVCR
inline constexpr u32 SVT         = 0x000F4; // E1000_SVT
inline constexpr u32 LPIC        = 0x000FC; // Low Power IDLE control

// ── 收发控制 ────────────────────────────────────────────────────
inline constexpr u32 RCTL        = 0x00100; // Rx Control - RW
inline constexpr u32 FCTTV       = 0x00170; // Flow Control Transmit Timer Value - RW
inline constexpr u32 TXCW        = 0x00178; // Tx Configuration Word - RW
inline constexpr u32 RXCW        = 0x00180; // Rx Configuration Word - RO
inline constexpr u32 PBA_ECC     = 0x01100; // PBA ECC Register
inline constexpr u32 TCTL        = 0x00400; // Tx Control - RW
inline constexpr u32 TCTL_EXT    = 0x00404; // Extended Tx Control - RW
inline constexpr u32 TIPG        = 0x00410; // Tx Inter-packet gap - RW
inline constexpr u32 AIT         = 0x00458; // Adaptive Interframe Spacing Throttle - RW

// ── LED / 扩展配置 / PHY 控制 ───────────────────────────────────
inline constexpr u32 LEDCTL      = 0x00E00; // LED Control - RW
inline constexpr u32 EXTCNF_CTRL = 0x00F00; // Extended Configuration Control
inline constexpr u32 EXTCNF_SIZE = 0x00F08; // Extended Configuration Size
inline constexpr u32 PHY_CTRL    = 0x00F10; // PHY Control Register in CSR
inline constexpr u32 POEMB       = PHY_CTRL; // PHY OEM Bits（别名）
inline constexpr u32 PBA         = 0x01000; // Packet Buffer Allocation - RW
inline constexpr u32 PBS         = 0x01008; // Packet Buffer Size
inline constexpr u32 PBECCSTS    = 0x0100C; // Packet Buffer ECC Status - RW
inline constexpr u32 IOSFPC      = 0x00F28; // TX corrupted data
inline constexpr u32 EEMNGCTL    = 0x01010; // MNG EEprom Control
inline constexpr u32 EEWR        = 0x0102C; // EEPROM Write Register - RW
inline constexpr u32 FLOP        = 0x0103C; // FLASH Opcode Register
inline constexpr u32 ERT         = 0x02008; // Early Rx Threshold - RW

// ── 流控 / 包拆分 ───────────────────────────────────────────────
inline constexpr u32 FCRTL       = 0x02160; // Flow Control Receive Threshold Low - RW
inline constexpr u32 FCRTH       = 0x02168; // Flow Control Receive Threshold High - RW
inline constexpr u32 PSRCTL      = 0x02170; // Packet Split Receive Control - RW

// ── RX FIFO / 队列 0 ────────────────────────────────────────────
inline constexpr u32 RDFH        = 0x02410; // Rx Data FIFO Head - RW
inline constexpr u32 RDFT        = 0x02418; // Rx Data FIFO Tail - RW
inline constexpr u32 RDFHS       = 0x02420; // Rx Data FIFO Head Saved - RW
inline constexpr u32 RDFTS       = 0x02428; // Rx Data FIFO Tail Saved - RW
inline constexpr u32 RDFPC       = 0x02430; // Rx Data FIFO Packet Count - RW
inline constexpr u32 RDTR        = 0x02820; // Rx Delay Timer - RW
inline constexpr u32 RADV        = 0x0282C; // Rx Interrupt Absolute Delay Timer - RW

// ── RX/TX 队列寄存器（数组）──────────────────────────────────────
// 前 4 个队列在 0x2800/0x3800 区，第 5 个起跳到 0xC000/0xE000 区。
// 用法（Linux）：RDBAL(n) 等，n = 队列号。
inline constexpr u32 RDBAL(u32 n)
{
    return n < 4 ? (0x02800u + n * 0x100u) : (0x0C000u + n * 0x40u);
}
inline constexpr u32 RDBAH(u32 n)
{
    return n < 4 ? (0x02804u + n * 0x100u) : (0x0C004u + n * 0x40u);
}
inline constexpr u32 RDLEN(u32 n)
{
    return n < 4 ? (0x02808u + n * 0x100u) : (0x0C008u + n * 0x40u);
}
inline constexpr u32 RDH(u32 n)
{
    return n < 4 ? (0x02810u + n * 0x100u) : (0x0C010u + n * 0x40u);
}
inline constexpr u32 RDT(u32 n)
{
    return n < 4 ? (0x02818u + n * 0x100u) : (0x0C018u + n * 0x40u);
}
inline constexpr u32 RXDCTL(u32 n)
{
    return n < 4 ? (0x02828u + n * 0x100u) : (0x0C028u + n * 0x40u);
}
inline constexpr u32 TDBAL(u32 n)
{
    return n < 4 ? (0x03800u + n * 0x100u) : (0x0E000u + n * 0x40u);
}
inline constexpr u32 TDBAH(u32 n)
{
    return n < 4 ? (0x03804u + n * 0x100u) : (0x0E004u + n * 0x40u);
}
inline constexpr u32 TDLEN(u32 n)
{
    return n < 4 ? (0x03808u + n * 0x100u) : (0x0E008u + n * 0x40u);
}
inline constexpr u32 TDH(u32 n)
{
    return n < 4 ? (0x03810u + n * 0x100u) : (0x0E010u + n * 0x40u);
}
inline constexpr u32 TDT(u32 n)
{
    return n < 4 ? (0x03818u + n * 0x100u) : (0x0E018u + n * 0x40u);
}
inline constexpr u32 TXDCTL(u32 n)
{
    return n < 4 ? (0x03828u + n * 0x100u) : (0x0E028u + n * 0x40u);
}
// TARC 只有前 4 个队列（Linux 公式里没有扩展区）。
inline constexpr u32 TARC(u32 n) { return 0x03840u + n * 0x100u; }

inline constexpr u32 KABGTXD     = 0x03004; // AFE Band Gap Transmit Ref Data

// ── 接收地址 / 共享接收地址（数组）──────────────────────────────
// RAL/RAH：0..15 用 0x5400 区，16.. 用 0x54E0 区。
inline constexpr u32 RAL(u32 i)
{
    return i <= 15 ? (0x05400u + i * 8u) : (0x054E0u + (i - 16u) * 8u);
}
inline constexpr u32 RAH(u32 i)
{
    return i <= 15 ? (0x05404u + i * 8u) : (0x054E4u + (i - 16u) * 8u);
}
inline constexpr u32 SHRAL(u32 i) { return 0x05438u + i * 8u; }
inline constexpr u32 SHRAH(u32 i) { return 0x0543Cu + i * 8u; }

// ── TX FIFO / 队列 0 ────────────────────────────────────────────
inline constexpr u32 TDFH        = 0x03410; // Tx Data FIFO Head - RW
inline constexpr u32 TDFT        = 0x03418; // Tx Data FIFO Tail - RW
inline constexpr u32 TDFHS       = 0x03420; // Tx Data FIFO Head Saved - RW
inline constexpr u32 TDFTS       = 0x03428; // Tx Data FIFO Tail Saved - RW
inline constexpr u32 TDFPC       = 0x03430; // Tx Data FIFO Packet Count - RW
inline constexpr u32 TIDV        = 0x03820; // Tx Interrupt Delay Value - RW
inline constexpr u32 TADV        = 0x0382C; // Tx Interrupt Absolute Delay Val - RW

// ── 统计计数器（全部 R/clr：读即清零）───────────────────────────
// 顺序与 Linux 一致，见 hw.h `struct e1000_hw_stats` 与网卡手册的计数器表。
inline constexpr u32 CRCERRS     = 0x04000; // CRC Error Count - R/clr
inline constexpr u32 ALGNERRC    = 0x04004; // Alignment Error Count - R/clr
inline constexpr u32 SYMERRS     = 0x04008; // Symbol Error Count - R/clr
inline constexpr u32 RXERRC      = 0x0400C; // Receive Error Count - R/clr
inline constexpr u32 MPC         = 0x04010; // Missed Packet Count - R/clr
inline constexpr u32 SCC         = 0x04014; // Single Collision Count - R/clr
inline constexpr u32 ECOL        = 0x04018; // Excessive Collision Count - R/clr
inline constexpr u32 MCC         = 0x0401C; // Multiple Collision Count - R/clr
inline constexpr u32 LATECOL     = 0x04020; // Late Collision Count - R/clr
inline constexpr u32 COLC        = 0x04028; // Collision Count - R/clr
inline constexpr u32 DC          = 0x04030; // Defer Count - R/clr
inline constexpr u32 TNCRS       = 0x04034; // Tx-No CRS - R/clr
inline constexpr u32 SEC         = 0x04038; // Sequence Error Count - R/clr
inline constexpr u32 CEXTERR     = 0x0403C; // Carrier Extension Error Count - R/clr
inline constexpr u32 RLEC        = 0x04040; // Receive Length Error Count - R/clr
inline constexpr u32 XONRXC      = 0x04048; // XON Rx Count - R/clr
inline constexpr u32 XONTXC      = 0x0404C; // XON Tx Count - R/clr
inline constexpr u32 XOFFRXC     = 0x04050; // XOFF Rx Count - R/clr
inline constexpr u32 XOFFTXC     = 0x04054; // XOFF Tx Count - R/clr
inline constexpr u32 FCRUC       = 0x04058; // Flow Control Rx Unsupported Count - R/clr
inline constexpr u32 PRC64       = 0x0405C; // Packets Rx (64 bytes) - R/clr
inline constexpr u32 PRC127      = 0x04060; // Packets Rx (65-127 bytes) - R/clr
inline constexpr u32 PRC255      = 0x04064; // Packets Rx (128-255 bytes) - R/clr
inline constexpr u32 PRC511      = 0x04068; // Packets Rx (256-511 bytes) - R/clr
inline constexpr u32 PRC1023     = 0x0406C; // Packets Rx (512-1023 bytes) - R/clr
inline constexpr u32 PRC1522     = 0x04070; // Packets Rx (1024-1522 bytes) - R/clr
inline constexpr u32 GPRC        = 0x04074; // Good Packets Rx Count - R/clr
inline constexpr u32 BPRC        = 0x04078; // Broadcast Packets Rx Count - R/clr
inline constexpr u32 MPRC        = 0x0407C; // Multicast Packets Rx Count - R/clr
inline constexpr u32 GPTC        = 0x04080; // Good Packets Tx Count - R/clr
inline constexpr u32 GORCL       = 0x04088; // Good Octets Rx Count Low - R/clr
inline constexpr u32 GORCH       = 0x0408C; // Good Octets Rx Count High - R/clr
inline constexpr u32 GOTCL       = 0x04090; // Good Octets Tx Count Low - R/clr
inline constexpr u32 GOTCH       = 0x04094; // Good Octets Tx Count High - R/clr
inline constexpr u32 RNBC        = 0x040A0; // Rx No Buffers Count - R/clr
inline constexpr u32 RUC         = 0x040A4; // Rx Undersize Count - R/clr
inline constexpr u32 RFC         = 0x040A8; // Rx Fragment Count - R/clr
inline constexpr u32 ROC         = 0x040AC; // Rx Oversize Count - R/clr
inline constexpr u32 RJC         = 0x040B0; // Rx Jabber Count - R/clr
inline constexpr u32 MGTPRC      = 0x040B4; // Management Packets Rx Count - R/clr
inline constexpr u32 MGTPDC      = 0x040B8; // Management Packets Dropped Count - R/clr
inline constexpr u32 MGTPTC      = 0x040BC; // Management Packets Tx Count - R/clr
inline constexpr u32 TORL        = 0x040C0; // Total Octets Rx Low - R/clr
inline constexpr u32 TORH        = 0x040C4; // Total Octets Rx High - R/clr
inline constexpr u32 TOTL        = 0x040C8; // Total Octets Tx Low - R/clr
inline constexpr u32 TOTH        = 0x040CC; // Total Octets Tx High - R/clr
inline constexpr u32 TPR         = 0x040D0; // Total Packets Rx - R/clr
inline constexpr u32 TPT         = 0x040D4; // Total Packets Tx - R/clr
inline constexpr u32 PTC64       = 0x040D8; // Packets Tx (64 bytes) - R/clr
inline constexpr u32 PTC127      = 0x040DC; // Packets Tx (65-127 bytes) - R/clr
inline constexpr u32 PTC255      = 0x040E0; // Packets Tx (128-255 bytes) - R/clr
inline constexpr u32 PTC511      = 0x040E4; // Packets Tx (256-511 bytes) - R/clr
inline constexpr u32 PTC1023     = 0x040E8; // Packets Tx (512-1023 bytes) - R/clr
inline constexpr u32 PTC1522     = 0x040EC; // Packets Tx (1024-1522 bytes) - R/clr
inline constexpr u32 MPTC        = 0x040F0; // Multicast Packets Tx Count - R/clr
inline constexpr u32 BPTC        = 0x040F4; // Broadcast Packets Tx Count - R/clr
inline constexpr u32 TSCTC       = 0x040F8; // TCP Segmentation Context Tx - R/clr
inline constexpr u32 TSCTFC      = 0x040FC; // TCP Segmentation Context Tx Fail - R/clr
inline constexpr u32 IAC         = 0x04100; // Interrupt Assertion Count
inline constexpr u32 ICRXPTC     = 0x04104; // Intr Cause Rx Pkt Timer Expire Count
inline constexpr u32 ICRXATC     = 0x04108; // Intr Cause Rx Abs Timer Expire Count
inline constexpr u32 ICTXPTC     = 0x0410C; // Intr Cause Tx Pkt Timer Expire Count
inline constexpr u32 ICTXATC     = 0x04110; // Intr Cause Tx Abs Timer Expire Count
inline constexpr u32 ICTXQEC     = 0x04118; // Intr Cause Tx Queue Empty Count
inline constexpr u32 ICTXQMTC    = 0x0411C; // Intr Cause Tx Queue Min Thresh Count
inline constexpr u32 ICRXDMTC    = 0x04120; // Intr Cause Rx Desc Min Thresh Count
inline constexpr u32 ICRXOC      = 0x04124; // Intr Cause Receiver Overrun Count

// ── PCS（光纤/SerDes）───────────────────────────────────────────
inline constexpr u32 PCS_LCTL    = 0x04208; // PCS Link Control - RW
inline constexpr u32 PCS_LSTAT   = 0x0420C; // PCS Link Status - RO
inline constexpr u32 PCS_ANADV   = 0x04218; // AN advertisement - RW
inline constexpr u32 PCS_LPAB    = 0x0421C; // Link Partner Ability - RW

// ── 过滤 / 接收地址表 ───────────────────────────────────────────
inline constexpr u32 RXCSUM      = 0x05000; // Rx Checksum Control - RW
inline constexpr u32 RFCTL       = 0x05008; // Receive Filter Control
inline constexpr u32 MTA         = 0x05200; // Multicast Table Array - RW Array
inline constexpr u32 RA          = 0x05400; // Receive Address - RW Array
inline constexpr u32 VFTA        = 0x05600; // VLAN Filter Table Array - RW Array
inline constexpr u32 CRC_OFFSET  = 0x05F50; // CRC Offset register（PCH 上是 PCH_RAICC）
inline constexpr u32 FFLT        = 0x05F00; // Flexible Filter Length Table - RW Array
inline constexpr u32 HOST_IF     = 0x08800; // Host Interface

// ── 唤醒 / 管理 ─────────────────────────────────────────────────
inline constexpr u32 WUC         = 0x05800; // Wakeup Control - RW
inline constexpr u32 WUFC        = 0x05808; // Wakeup Filter Control - RW
inline constexpr u32 WUS         = 0x05810; // Wakeup Status - RO
inline constexpr u32 MANC        = 0x05820; // Management Control - RW
inline constexpr u32 MANC2H      = 0x05860; // Management Control To Host - RW
inline constexpr u32 KMRNCTRLSTA = 0x00034; // MAC-PHY interface - RW
inline constexpr u32 MDEF(u32 n) { return 0x05890u + 4u * n; } // Management Decision Filters
inline constexpr u32 SW_FW_SYNC  = 0x05B5C; // SW-FW Synchronization - RW
inline constexpr u32 GCR         = 0x05B00; // PCI-Ex Control
inline constexpr u32 GCR2        = 0x05B64; // PCI-Ex Control #2
inline constexpr u32 FACTPS      = 0x05B30; // Function Active and Power State to MNG
inline constexpr u32 SWSM        = 0x05B50; // SW Semaphore
inline constexpr u32 FWSM        = 0x05B54; // FW Semaphore
inline constexpr u32 EXFWSM      = 0x05B58; // Extended FW Semaphore
inline constexpr u32 SWSM2       = 0x05B58; // E1000_SWSM2（与 EXFWSM 同偏移）
inline constexpr u32 FFLT_DBG    = 0x05F04; // Debug Register
inline constexpr u32 HICR        = 0x08F00; // Host Interface Control

// ── RSS ─────────────────────────────────────────────────────────
inline constexpr u32 MRQC        = 0x05818; // Multiple Receive Control - RW
inline constexpr u32 RETA(u32 i) { return 0x05C00u + i * 4u; }   // Redirection Table
inline constexpr u32 RSSRK(u32 i) { return 0x05C80u + i * 4u; }  // RSS Random Key

// ── IEEE 1588 / 时间同步 ────────────────────────────────────────
inline constexpr u32 TSYNCRXCTL  = 0x0B620; // Rx Time Sync Control register - RW
inline constexpr u32 TSYNCTXCTL  = 0x0B614; // Tx Time Sync Control register - RW
inline constexpr u32 RXSTMPL     = 0x0B624; // Rx timestamp Low - RO
inline constexpr u32 RXSTMPH     = 0x0B628; // Rx timestamp High - RO
inline constexpr u32 TXSTMPL     = 0x0B618; // Tx timestamp value Low - RO
inline constexpr u32 TXSTMPH     = 0x0B61C; // Tx timestamp value High - RO
inline constexpr u32 SYSTIML     = 0x0B600; // System time register Low - RO
inline constexpr u32 SYSTIMH     = 0x0B604; // System time register High - RO
inline constexpr u32 TIMINCA     = 0x0B608; // Increment attributes register - RW
inline constexpr u32 SYSSTMPL    = 0x0B648; // HH Timesync system stamp low register
inline constexpr u32 SYSSTMPH    = 0x0B64C; // HH Timesync system stamp hi register
inline constexpr u32 PLTSTMPL    = 0x0B640; // HH Timesync platform stamp low register
inline constexpr u32 PLTSTMPH    = 0x0B644; // HH Timesync platform stamp hi register
inline constexpr u32 RXMTRL      = 0x0B634; // Time sync Rx EtherType and Msg Type - RW
inline constexpr u32 RXUDP       = 0x0B638; // Time Sync Rx UDP Port - RW

// ════════════════════════════════════════════════════════════════
// ICH8 / PCH 家族专属（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace ich8 {
inline constexpr u32 STRAP       = 0x0000C; // E1000_STRAP：Strapping Option Register - RO
} // namespace ich8

namespace pch {
inline constexpr u32 H2ME        = 0x05B50; // Host to ME（与 SWSM 同偏移）
inline constexpr u32 FCRTV       = 0x05F40; // E1000_FCRTV_PCH：PCH Flow Control Refresh Timer
inline constexpr u32 LTRV        = 0x000F8; // E1000_LTRV：Latency Tolerance Reporting Value
// 共享接收地址（PCH LPT）
inline constexpr u32 SHRAL_PCH_LPT(u32 i) { return 0x05408u + i * 8u; }
inline constexpr u32 SHRAH_PCH_LPT(u32 i) { return 0x0540Cu + i * 8u; }
// 接收地址初始 CRC 计算（与 CRC_OFFSET 同偏移）
inline constexpr u32 RAICC(u32 n) { return 0x05F50u + n * 4u; }
} // namespace pch

// ════════════════════════════════════════════════════════════════
// 82574 专属（82571.h）
// ════════════════════════════════════════════════════════════════
namespace e82574 {
inline constexpr u32 EITR(u32 n) { return 0x000E8u + 0x4u * n; } // Intr Throttling - RW
inline constexpr u32 EIAC = 0x000DC; // Ext. Interrupt Auto Clear - RW
} // namespace e82574

// ════════════════════════════════════════════════════════════════
// PCI 配置空间偏移（不是 BAR0）
// ════════════════════════════════════════════════════════════════
namespace pci_cfg {
inline constexpr u8 HEADER_TYPE   = 0x0E; // PCI_HEADER_TYPE_REGISTER
inline constexpr u8 LTR_CAP_LPT   = 0xA8; // E1000_PCI_LTR_CAP_LPT：专有 LTR 能力
inline constexpr u8 DESC_RING_STATUS = 0xE4; // PCICFG_DESC_RING_STATUS（e1000.h，82574）
} // namespace pci_cfg

// ════════════════════════════════════════════════════════════════
// 编译期钉死关键偏移（与 Linux 公式逐条对拍）
// ════════════════════════════════════════════════════════════════
static_assert(RDBAL(0) == 0x02800u);
static_assert(RDBAL(3) == 0x02B00u);
// 注意：Linux 公式对 n>=4 直接用 n（不是 n-4），队列 4 落在 0xC100。
static_assert(RDBAL(4) == 0x0C100u);
static_assert(TDBAL(0) == 0x03800u);
static_assert(TDLEN(3) == 0x03B08u);
static_assert(TDLEN(4) == 0x0E108u);
static_assert(TARC(0) == 0x03840u);
static_assert(RAL(0) == 0x05400u);
static_assert(RAH(0) == 0x05404u);
static_assert(RAL(15) == 0x05478u);
static_assert(RAL(16) == 0x054E0u);
static_assert(RAH(16) == 0x054E4u);
static_assert(SHRAL(0) == 0x05438u);
static_assert(MDEF(0) == 0x05890u);
static_assert(RETA(0) == 0x05C00u);
static_assert(RSSRK(0) == 0x05C80u);
static_assert(e82574::EITR(0) == 0x000E8u);
static_assert(pch::RAICC(0) == 0x05F50u);

} // namespace regs
} // namespace e1000e_abi
