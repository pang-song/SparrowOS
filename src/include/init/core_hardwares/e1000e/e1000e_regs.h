#pragma once
/**
 * e1000e_regs.h — Intel e1000e / I219 MAC 寄存器偏移（硬件契约）
 *
 * 来源：Linux 7.2.10 `drivers/net/ethernet/intel/e1000e/regs.h`，逐条机械移植。
 *   · 名称去掉 `E1000_` 前缀后 1:1 保留（与 Linux 源可 grep 对拍）；
 *   · 语法改成 SparrowOS 风格：`#pragma once` + namespace + `uint32_t`；
 *   · 不链 Linux 内核任何头/宏；函数式寄存器（RDBAL(n) 等）改成 constexpr 函数。
 *
 * 范围与边界：
 *   · 本文件只放 **BAR0 内的寄存器字节偏移**，不解释位语义（位定义在 e1000e_defs.h）；
 *   · 偏移是「BAR0 + offset」，不是绝对物理地址；
 *   · 读统计寄存器（0x04000..0x04124）会清零，probe 不碰，见 e1000e_probe.cpp。
 *
 * 可靠性：
 *   · 关键偏移在文件末尾用 static_assert 钉死（与 Linux e1000e `regs.h` 同值）；
 *   · 移植时只要源文件里是 `#define` 就收进来，不做“只留用得到的”裁剪——
 *     裁剪会让下一个人无法判断“没有这个寄存器”还是“移植时漏了”。
 *   · I210/I211 是 igb 家族，寄存器偏移不同（如 RDBAL(0)：e1000e=0x02800，
 *     I210=0xC000）；不要把 I210 数据手册当成 e1000e 的偏移表。
 */
#include <stdint.h>

namespace e1000e {
namespace regs {
inline constexpr uint32_t CTRL = 0x00000;  // Device Control - RW
inline constexpr uint32_t STATUS = 0x00008;  // Device Status - RO
inline constexpr uint32_t EECD = 0x00010;  // EEPROM/Flash Control - RW
inline constexpr uint32_t EERD = 0x00014;  // EEPROM Read - RW
inline constexpr uint32_t CTRL_EXT = 0x00018;  // Extended Device Control - RW
inline constexpr uint32_t FLA = 0x0001C;  // Flash Access - RW
inline constexpr uint32_t MDIC = 0x00020;  // MDI Control - RW
inline constexpr uint32_t SCTL = 0x00024;  // SerDes Control - RW
inline constexpr uint32_t FCAL = 0x00028;  // Flow Control Address Low - RW
inline constexpr uint32_t FCAH = 0x0002C;  // Flow Control Address High -RW
inline constexpr uint32_t FEXT = 0x0002C;  // Future Extended - RW
inline constexpr uint32_t FEXTNVM = 0x00028;  // Future Extended NVM - RW
inline constexpr uint32_t STRAP = 0x0000C;  // Strap / EEPROM-less config (ich8lan.h)
inline constexpr uint32_t FEXTNVM3 = 0x0003C;  // Future Extended NVM 3 - RW
inline constexpr uint32_t FEXTNVM4 = 0x00024;  // Future Extended NVM 4 - RW
inline constexpr uint32_t FEXTNVM5 = 0x00014;  // Future Extended NVM 5 - RW
inline constexpr uint32_t FEXTNVM6 = 0x00010;  // Future Extended NVM 6 - RW
inline constexpr uint32_t FEXTNVM7 = 0x000E4;  // Future Extended NVM 7 - RW
inline constexpr uint32_t FEXTNVM8 = 0x5BB0;  // Future Extended NVM 8 - RW
inline constexpr uint32_t FEXTNVM9 = 0x5BB4;  // Future Extended NVM 9 - RW
inline constexpr uint32_t FEXTNVM11 = 0x5BBC;  // Future Extended NVM 11 - RW
inline constexpr uint32_t FEXTNVM12 = 0x5BC0;  // Future Extended NVM 12 - RW
inline constexpr uint32_t PCIEANACFG = 0x00F18;  // PCIE Analog Config
inline constexpr uint32_t DPGFR = 0x00FAC;  // Dynamic Power Gate Force Control Register
inline constexpr uint32_t FCT = 0x00030;  // Flow Control Type - RW
inline constexpr uint32_t VET = 0x00038;  // VLAN Ether Type - RW
inline constexpr uint32_t ICR = 0x000C0;  // Interrupt Cause Read - R/clr
inline constexpr uint32_t ITR = 0x000C4;  // Interrupt Throttling Rate - RW
inline constexpr uint32_t ICS = 0x000C8;  // Interrupt Cause Set - WO
inline constexpr uint32_t IMS = 0x000D0;  // Interrupt Mask Set - RW
inline constexpr uint32_t IMC = 0x000D8;  // Interrupt Mask Clear - WO
inline constexpr uint32_t IAM = 0x000E0;  // Interrupt Acknowledge Auto Mask
inline constexpr uint32_t IVAR = 0x000E4;  // Interrupt Vector Allocation Register - RW
inline constexpr uint32_t SVCR = 0x000F0;
inline constexpr uint32_t SVT = 0x000F4;
inline constexpr uint32_t LPIC = 0x000FC;  // Low Power IDLE control
inline constexpr uint32_t RCTL = 0x00100;  // Rx Control - RW
inline constexpr uint32_t FCTTV = 0x00170;  // Flow Control Transmit Timer Value - RW
inline constexpr uint32_t TXCW = 0x00178;  // Tx Configuration Word - RW
inline constexpr uint32_t RXCW = 0x00180;  // Rx Configuration Word - RO
inline constexpr uint32_t PBA_ECC = 0x01100;  // PBA ECC Register
inline constexpr uint32_t TCTL = 0x00400;  // Tx Control - RW
inline constexpr uint32_t TCTL_EXT = 0x00404;  // Extended Tx Control - RW
inline constexpr uint32_t TIPG = 0x00410;  // Tx Inter-packet gap -RW
inline constexpr uint32_t AIT = 0x00458;  // Adaptive Interframe Spacing Throttle - RW
inline constexpr uint32_t LEDCTL = 0x00E00;  // LED Control - RW
inline constexpr uint32_t EXTCNF_CTRL = 0x00F00;  // Extended Configuration Control
inline constexpr uint32_t EXTCNF_SIZE = 0x00F08;  // Extended Configuration Size
inline constexpr uint32_t PHY_CTRL = 0x00F10;  // PHY Control Register in CSR
inline constexpr uint32_t POEMB = PHY_CTRL;  // PHY OEM Bits
inline constexpr uint32_t PBA = 0x01000;  // Packet Buffer Allocation - RW
inline constexpr uint32_t PBS = 0x01008;  // Packet Buffer Size
inline constexpr uint32_t PBECCSTS = 0x0100C;  // Packet Buffer ECC Status - RW
inline constexpr uint32_t IOSFPC = 0x00F28;  // TX corrupted data
inline constexpr uint32_t EEMNGCTL = 0x01010;  // MNG EEprom Control
inline constexpr uint32_t EEWR = 0x0102C;  // EEPROM Write Register - RW
inline constexpr uint32_t FLOP = 0x0103C;  // FLASH Opcode Register
inline constexpr uint32_t ERT = 0x02008;  // Early Rx Threshold - RW
inline constexpr uint32_t FCRTL = 0x02160;  // Flow Control Receive Threshold Low - RW
inline constexpr uint32_t FCRTH = 0x02168;  // Flow Control Receive Threshold High - RW
inline constexpr uint32_t PSRCTL = 0x02170;  // Packet Split Receive Control - RW
inline constexpr uint32_t RDFH = 0x02410;  // Rx Data FIFO Head - RW
inline constexpr uint32_t RDFT = 0x02418;  // Rx Data FIFO Tail - RW
inline constexpr uint32_t RDFHS = 0x02420;  // Rx Data FIFO Head Saved - RW
inline constexpr uint32_t RDFTS = 0x02428;  // Rx Data FIFO Tail Saved - RW
inline constexpr uint32_t RDFPC = 0x02430;  // Rx Data FIFO Packet Count - RW
inline constexpr uint32_t RDTR = 0x02820;  // Rx Delay Timer - RW
inline constexpr uint32_t RADV = 0x0282C;  // Rx Interrupt Absolute Delay Timer - RW
inline constexpr uint32_t KABGTXD = 0x03004;  // AFE Band Gap Transmit Ref Data
inline constexpr uint32_t TDFH = 0x03410;  // Tx Data FIFO Head - RW
inline constexpr uint32_t TDFT = 0x03418;  // Tx Data FIFO Tail - RW
inline constexpr uint32_t TDFHS = 0x03420;  // Tx Data FIFO Head Saved - RW
inline constexpr uint32_t TDFTS = 0x03428;  // Tx Data FIFO Tail Saved - RW
inline constexpr uint32_t TDFPC = 0x03430;  // Tx Data FIFO Packet Count - RW
inline constexpr uint32_t TIDV = 0x03820;  // Tx Interrupt Delay Value - RW
inline constexpr uint32_t TADV = 0x0382C;  // Tx Interrupt Absolute Delay Val - RW
inline constexpr uint32_t CRCERRS = 0x04000;  // CRC Error Count - R/clr
inline constexpr uint32_t ALGNERRC = 0x04004;  // Alignment Error Count - R/clr
inline constexpr uint32_t SYMERRS = 0x04008;  // Symbol Error Count - R/clr
inline constexpr uint32_t RXERRC = 0x0400C;  // Receive Error Count - R/clr
inline constexpr uint32_t MPC = 0x04010;  // Missed Packet Count - R/clr
inline constexpr uint32_t SCC = 0x04014;  // Single Collision Count - R/clr
inline constexpr uint32_t ECOL = 0x04018;  // Excessive Collision Count - R/clr
inline constexpr uint32_t MCC = 0x0401C;  // Multiple Collision Count - R/clr
inline constexpr uint32_t LATECOL = 0x04020;  // Late Collision Count - R/clr
inline constexpr uint32_t COLC = 0x04028;  // Collision Count - R/clr
inline constexpr uint32_t DC = 0x04030;  // Defer Count - R/clr
inline constexpr uint32_t TNCRS = 0x04034;  // Tx-No CRS - R/clr
inline constexpr uint32_t SEC = 0x04038;  // Sequence Error Count - R/clr
inline constexpr uint32_t CEXTERR = 0x0403C;  // Carrier Extension Error Count - R/clr
inline constexpr uint32_t RLEC = 0x04040;  // Receive Length Error Count - R/clr
inline constexpr uint32_t XONRXC = 0x04048;  // XON Rx Count - R/clr
inline constexpr uint32_t XONTXC = 0x0404C;  // XON Tx Count - R/clr
inline constexpr uint32_t XOFFRXC = 0x04050;  // XOFF Rx Count - R/clr
inline constexpr uint32_t XOFFTXC = 0x04054;  // XOFF Tx Count - R/clr
inline constexpr uint32_t FCRUC = 0x04058;  // Flow Control Rx Unsupported Count- R/clr
inline constexpr uint32_t PRC64 = 0x0405C;  // Packets Rx (64 bytes) - R/clr
inline constexpr uint32_t PRC127 = 0x04060;  // Packets Rx (65-127 bytes) - R/clr
inline constexpr uint32_t PRC255 = 0x04064;  // Packets Rx (128-255 bytes) - R/clr
inline constexpr uint32_t PRC511 = 0x04068;  // Packets Rx (255-511 bytes) - R/clr
inline constexpr uint32_t PRC1023 = 0x0406C;  // Packets Rx (512-1023 bytes) - R/clr
inline constexpr uint32_t PRC1522 = 0x04070;  // Packets Rx (1024-1522 bytes) - R/clr
inline constexpr uint32_t GPRC = 0x04074;  // Good Packets Rx Count - R/clr
inline constexpr uint32_t BPRC = 0x04078;  // Broadcast Packets Rx Count - R/clr
inline constexpr uint32_t MPRC = 0x0407C;  // Multicast Packets Rx Count - R/clr
inline constexpr uint32_t GPTC = 0x04080;  // Good Packets Tx Count - R/clr
inline constexpr uint32_t GORCL = 0x04088;  // Good Octets Rx Count Low - R/clr
inline constexpr uint32_t GORCH = 0x0408C;  // Good Octets Rx Count High - R/clr
inline constexpr uint32_t GOTCL = 0x04090;  // Good Octets Tx Count Low - R/clr
inline constexpr uint32_t GOTCH = 0x04094;  // Good Octets Tx Count High - R/clr
inline constexpr uint32_t RNBC = 0x040A0;  // Rx No Buffers Count - R/clr
inline constexpr uint32_t RUC = 0x040A4;  // Rx Undersize Count - R/clr
inline constexpr uint32_t RFC = 0x040A8;  // Rx Fragment Count - R/clr
inline constexpr uint32_t ROC = 0x040AC;  // Rx Oversize Count - R/clr
inline constexpr uint32_t RJC = 0x040B0;  // Rx Jabber Count - R/clr
inline constexpr uint32_t MGTPRC = 0x040B4;  // Management Packets Rx Count - R/clr
inline constexpr uint32_t MGTPDC = 0x040B8;  // Management Packets Dropped Count - R/clr
inline constexpr uint32_t MGTPTC = 0x040BC;  // Management Packets Tx Count - R/clr
inline constexpr uint32_t TORL = 0x040C0;  // Total Octets Rx Low - R/clr
inline constexpr uint32_t TORH = 0x040C4;  // Total Octets Rx High - R/clr
inline constexpr uint32_t TOTL = 0x040C8;  // Total Octets Tx Low - R/clr
inline constexpr uint32_t TOTH = 0x040CC;  // Total Octets Tx High - R/clr
inline constexpr uint32_t TPR = 0x040D0;  // Total Packets Rx - R/clr
inline constexpr uint32_t TPT = 0x040D4;  // Total Packets Tx - R/clr
inline constexpr uint32_t PTC64 = 0x040D8;  // Packets Tx (64 bytes) - R/clr
inline constexpr uint32_t PTC127 = 0x040DC;  // Packets Tx (65-127 bytes) - R/clr
inline constexpr uint32_t PTC255 = 0x040E0;  // Packets Tx (128-255 bytes) - R/clr
inline constexpr uint32_t PTC511 = 0x040E4;  // Packets Tx (256-511 bytes) - R/clr
inline constexpr uint32_t PTC1023 = 0x040E8;  // Packets Tx (512-1023 bytes) - R/clr
inline constexpr uint32_t PTC1522 = 0x040EC;  // Packets Tx (1024-1522 Bytes) - R/clr
inline constexpr uint32_t MPTC = 0x040F0;  // Multicast Packets Tx Count - R/clr
inline constexpr uint32_t BPTC = 0x040F4;  // Broadcast Packets Tx Count - R/clr
inline constexpr uint32_t TSCTC = 0x040F8;  // TCP Segmentation Context Tx - R/clr
inline constexpr uint32_t TSCTFC = 0x040FC;  // TCP Segmentation Context Tx Fail - R/clr
inline constexpr uint32_t IAC = 0x04100;  // Interrupt Assertion Count
inline constexpr uint32_t ICRXPTC = 0x04104;  // Interrupt Cause Rx Pkt Timer Expire Count
inline constexpr uint32_t ICRXATC = 0x04108;  // Interrupt Cause Rx Abs Timer Expire Count
inline constexpr uint32_t ICTXPTC = 0x0410C;  // Interrupt Cause Tx Pkt Timer Expire Count
inline constexpr uint32_t ICTXATC = 0x04110;  // Interrupt Cause Tx Abs Timer Expire Count
inline constexpr uint32_t ICTXQEC = 0x04118;  // Interrupt Cause Tx Queue Empty Count
inline constexpr uint32_t ICTXQMTC = 0x0411C;  // Interrupt Cause Tx Queue Min Thresh Count
inline constexpr uint32_t ICRXDMTC = 0x04120;  // Interrupt Cause Rx Desc Min Thresh Count
inline constexpr uint32_t ICRXOC = 0x04124;  // Interrupt Cause Receiver Overrun Count
inline constexpr uint32_t CRC_OFFSET = 0x05F50;  // CRC Offset register
inline constexpr uint32_t FCRTV_PCH = 0x05F40;  // PCH Flow Control Refresh Timer Value (ich8lan.h)
inline constexpr uint32_t PCS_LCTL = 0x04208;  // PCS Link Control - RW
inline constexpr uint32_t PCS_LSTAT = 0x0420C;  // PCS Link Status - RO
inline constexpr uint32_t PCS_ANADV = 0x04218;  // AN advertisement - RW
inline constexpr uint32_t PCS_LPAB = 0x0421C;  // Link Partner Ability - RW
inline constexpr uint32_t RXCSUM = 0x05000;  // Rx Checksum Control - RW
inline constexpr uint32_t RFCTL = 0x05008;  // Receive Filter Control
inline constexpr uint32_t MTA = 0x05200;  // Multicast Table Array - RW Array
inline constexpr uint32_t RA = 0x05400;  // Receive Address - RW Array
inline constexpr uint32_t VFTA = 0x05600;  // VLAN Filter Table Array - RW Array
inline constexpr uint32_t WUC = 0x05800;  // Wakeup Control - RW
inline constexpr uint32_t WUFC = 0x05808;  // Wakeup Filter Control - RW
inline constexpr uint32_t WUS = 0x05810;  // Wakeup Status - RO
inline constexpr uint32_t MANC = 0x05820;  // Management Control - RW
inline constexpr uint32_t FFLT = 0x05F00;  // Flexible Filter Length Table - RW Array
inline constexpr uint32_t HOST_IF = 0x08800;  // Host Interface
inline constexpr uint32_t KMRNCTRLSTA = 0x00034;  // MAC-PHY interface - RW
inline constexpr uint32_t MANC2H = 0x05860;  // Management Control To Host - RW
inline constexpr uint32_t SW_FW_SYNC = 0x05B5C;  // SW-FW Synchronization - RW
inline constexpr uint32_t GCR = 0x05B00;  // PCI-Ex Control
inline constexpr uint32_t GCR2 = 0x05B64;  // PCI-Ex Control #2
inline constexpr uint32_t FACTPS = 0x05B30;  // Function Active and Power State to MNG
inline constexpr uint32_t SWSM = 0x05B50;  // SW Semaphore
inline constexpr uint32_t H2ME = 0x05B50;  // Host to ME (PCH; aliases SWSM, ich8lan.h)
inline constexpr uint32_t FWSM = 0x05B54;  // FW Semaphore
inline constexpr uint32_t EXFWSM = 0x05B58;  // Extended FW Semaphore
inline constexpr uint32_t SWSM2 = 0x05B58;
inline constexpr uint32_t FFLT_DBG = 0x05F04;  // Debug Register
inline constexpr uint32_t HICR = 0x08F00;  // Host Interface Control
inline constexpr uint32_t MRQC = 0x05818;  // Multiple Receive Control - RW
inline constexpr uint32_t TSYNCRXCTL = 0x0B620;  // Rx Time Sync Control register - RW
inline constexpr uint32_t TSYNCTXCTL = 0x0B614;  // Tx Time Sync Control register - RW
inline constexpr uint32_t RXSTMPL = 0x0B624;  // Rx timestamp Low - RO
inline constexpr uint32_t RXSTMPH = 0x0B628;  // Rx timestamp High - RO
inline constexpr uint32_t TXSTMPL = 0x0B618;  // Tx timestamp value Low - RO
inline constexpr uint32_t TXSTMPH = 0x0B61C;  // Tx timestamp value High - RO
inline constexpr uint32_t SYSTIML = 0x0B600;  // System time register Low - RO
inline constexpr uint32_t SYSTIMH = 0x0B604;  // System time register High - RO
inline constexpr uint32_t TIMINCA = 0x0B608;  // Increment attributes register - RW
inline constexpr uint32_t SYSSTMPL = 0x0B648;  // HH Timesync system stamp low register
inline constexpr uint32_t SYSSTMPH = 0x0B64C;  // HH Timesync system stamp hi register
inline constexpr uint32_t PLTSTMPL = 0x0B640;  // HH Timesync platform stamp low register
inline constexpr uint32_t PLTSTMPH = 0x0B644;  // HH Timesync platform stamp hi register
inline constexpr uint32_t RXMTRL = 0x0B634;  // Time sync Rx EtherType and Msg Type - RW
inline constexpr uint32_t RXUDP = 0x0B638;  // Time Sync Rx UDP Port - RW

// ── 数组/队列寄存器：Linux 里是函数式宏，这里改成 constexpr 函数 ──
// n < 4 走 0x02800/0x03800 主队列区；n >= 4 走 0x0C000/0x0E000 扩展区。
inline constexpr uint32_t RDBAL(uint32_t n)
{
    return n < 4u ? (0x02800u + n * 0x100u) : (0x0C000u + n * 0x40u);
}
inline constexpr uint32_t RDBAH(uint32_t n)
{
    return n < 4u ? (0x02804u + n * 0x100u) : (0x0C004u + n * 0x40u);
}
inline constexpr uint32_t RDLEN(uint32_t n)
{
    return n < 4u ? (0x02808u + n * 0x100u) : (0x0C008u + n * 0x40u);
}
inline constexpr uint32_t RDH(uint32_t n)
{
    return n < 4u ? (0x02810u + n * 0x100u) : (0x0C010u + n * 0x40u);
}
inline constexpr uint32_t RDT(uint32_t n)
{
    return n < 4u ? (0x02818u + n * 0x100u) : (0x0C018u + n * 0x40u);
}
inline constexpr uint32_t RXDCTL(uint32_t n)
{
    return n < 4u ? (0x02828u + n * 0x100u) : (0x0C028u + n * 0x40u);
}
inline constexpr uint32_t TDBAL(uint32_t n)
{
    return n < 4u ? (0x03800u + n * 0x100u) : (0x0E000u + n * 0x40u);
}
inline constexpr uint32_t TDBAH(uint32_t n)
{
    return n < 4u ? (0x03804u + n * 0x100u) : (0x0E004u + n * 0x40u);
}
inline constexpr uint32_t TDLEN(uint32_t n)
{
    return n < 4u ? (0x03808u + n * 0x100u) : (0x0E008u + n * 0x40u);
}
inline constexpr uint32_t TDH(uint32_t n)
{
    return n < 4u ? (0x03810u + n * 0x100u) : (0x0E010u + n * 0x40u);
}
inline constexpr uint32_t TDT(uint32_t n)
{
    return n < 4u ? (0x03818u + n * 0x100u) : (0x0E018u + n * 0x40u);
}
inline constexpr uint32_t TXDCTL(uint32_t n)
{
    return n < 4u ? (0x03828u + n * 0x100u) : (0x0E028u + n * 0x40u);
}
inline constexpr uint32_t TARC(uint32_t n) { return 0x03840u + n * 0x100u; }

inline constexpr uint32_t RAL(uint32_t i)
{
    return i <= 15u ? (0x05400u + i * 8u) : (0x054E0u + (i - 16u) * 8u);
}
inline constexpr uint32_t RAH(uint32_t i)
{
    return i <= 15u ? (0x05404u + i * 8u) : (0x054E4u + (i - 16u) * 8u);
}
inline constexpr uint32_t SHRAL(uint32_t i) { return 0x05438u + i * 8u; }
inline constexpr uint32_t SHRAH(uint32_t i) { return 0x0543Cu + i * 8u; }

// I219 (PCH LPT+) shared receive address array：SHRAL/SHRAH(i) = index i-1
inline constexpr uint32_t SHRAL_PCH_LPT(uint32_t i) { return 0x05408u + i * 8u; }
inline constexpr uint32_t SHRAH_PCH_LPT(uint32_t i) { return 0x0540Cu + i * 8u; }

inline constexpr uint32_t MDEF(uint32_t n) { return 0x05890u + 4u * n; }
inline constexpr uint32_t RETA(uint32_t i) { return 0x05C00u + i * 4u; }
inline constexpr uint32_t RSSRK(uint32_t i) { return 0x05C80u + i * 4u; }

// ── 关键偏移自检（与 Linux e1000e regs.h 同值）──
static_assert(CTRL == 0x00000u, "CTRL");
static_assert(STATUS == 0x00008u, "STATUS");
static_assert(RCTL == 0x00100u, "RCTL");
static_assert(TCTL == 0x00400u, "TCTL");
static_assert(TIPG == 0x00410u, "TIPG");
static_assert(PBA == 0x01000u, "PBA");
static_assert(RDBAL(0) == 0x02800u, "RDBAL0");
static_assert(RDBAH(0) == 0x02804u, "RDBAH0");
static_assert(RDLEN(0) == 0x02808u, "RDLEN0");
static_assert(RDH(0) == 0x02810u, "RDH0");
static_assert(RDT(0) == 0x02818u, "RDT0");
static_assert(TDBAL(0) == 0x03800u, "TDBAL0");
static_assert(TDBAH(0) == 0x03804u, "TDBAH0");
static_assert(MTA == 0x05200u, "MTA");
static_assert(RAL(0) == 0x05400u, "RAL0");
static_assert(RAH(0) == 0x05404u, "RAH0");
static_assert(VFTA == 0x05600u, "VFTA");
static_assert(STRAP == 0x0000Cu, "STRAP");
static_assert(H2ME == 0x05B50u, "H2ME");
static_assert(FCRTV_PCH == 0x05F40u, "FCRTV_PCH");

} // namespace regs
} // namespace e1000e
