#pragma once
/**
 * r8169_csr_bits.hpp — Realtek RTL8169/8168/8101/8125 寄存器位语义（硬件契约）
 *
 * 定位
 * ----
 *   r8169_abi 的位定义唯一来源：本文件给**位**，r8169_csr.hpp 给**偏移**，
 *   两者不混。叶子头，只 include <stdint.h>。
 *
 * 来源（逐条可 grep 对拍）
 * ----------------------
 *   · Linux 7.3.5 `r8169_main.c`：
 *       `enum rtl_register_content`（L457）
 *       嵌在 `enum rtl_registers` / `rtl8168_8101_registers` /
 *       `rtl8168_registers` / `rtl8125_registers` 里的 `#define` 位段；
 *   · Realtek RTL8111B/RTL8168B Registers Datasheet Rev.1.0：
 *       2.2 DTCCR（Cmd=bit3、Tally 布局）、2.3 Command（RST/RE/TE）、
 *       2.4 TPPoll（HPQ/NPQ/FSWInt）、2.5 IMR、2.6 ISR、2.7 TCR、
 *       2.8 RCR、2.9 9346CR、2.10..2.15 CONFIG0..5、2.16 PHYAR、
 *       2.18 PHYStatus、2.21 MTPS。
 *
 * 命名纪律
 * --------
 *   · Linux 常量名 1:1 保留（`CmdReset`、`TxDescUnavail`、`CPCMD_MASK`…），
 *     任何一条都能在 Linux 源里 grep 到；
 *   · Linux `BIT(n)` / `GENMASK(h,l)` → 本地 `bit(n)` / `genmask(h,l)`，
 *     表达式形状按原样保留，不做数值化简；
 *   · **不收驱动策略**（例如“默认打开 RxChkSum”“默认 early TX 阈值”）——
 *     那些是驱动选择，不是硅片事实。
 *
 * 读写语义提示（写进行尾注释，不放代码）
 * ------------------------------------
 *   · ISR/IntrStatus 是 W1C：写 1 清对应位，读不改变状态；
 *   · TPPoll 的 HPQ/NPQ 是**队列级**门铃：硬件在“该队列全部包发完”后
 *     才自清，重复写 1 等价于一次（datasheet §2.4）；
 *   · 写 9346CR=Unlock 后 CONFIG0..5 才可写，写完必须 Lock 回；
 *   · PHYAR/GPHY_OCP/OCPDR/OCPAR/ERIAR/CSIAR/EPHYAR/EFUSEAR 是间接窗口，
 *     FLAG 位的方向随读/写而相反，见各自的编码常量。
 */
#include <stdint.h>

namespace r8169_abi {
namespace bits {

// ── Linux GENMASK/BIT 的本地等价物 ────────────────────────────────
constexpr uint32_t bit(uint32_t n) { return 1u << n; }
constexpr uint32_t genmask(uint32_t h, uint32_t l)
{
    return ((~0u << l) & (~0u >> (31u - h)));
}

// ════════════════════════════════════════════════════════════════
// IntrStatus(0x3e) / IntrMask(0x3c) 共用位（enum rtl_register_content）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t SYSErr        = 0x8000; // 系统错误
inline constexpr uint32_t PCSTimeout    = 0x4000; // PCS 超时
inline constexpr uint32_t SWInt         = 0x0100; // 软件中断（TPPoll.FSWInt 触发）
inline constexpr uint32_t TxDescUnavail = 0x0080; // MAC 取不到 TX 描述符
inline constexpr uint32_t RxFIFOOver    = 0x0040; // RX FIFO 溢出
inline constexpr uint32_t LinkChg       = 0x0020; // 链路变化
inline constexpr uint32_t RxOverflow    = 0x0010; // RX 溢出
inline constexpr uint32_t TxErr         = 0x0008; // TX 错误
inline constexpr uint32_t TxOK          = 0x0004; // TX 完成
inline constexpr uint32_t RxErr         = 0x0002; // RX 错误
inline constexpr uint32_t RxOK          = 0x0001; // RX 完成

// ════════════════════════════════════════════════════════════════
// ChipCmd(0x37)（datasheet §2.3）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t StopReq  = 0x80; // 请求停止
inline constexpr uint32_t CmdReset = 0x10; // RST：软件复位，自清
inline constexpr uint32_t CmdRxEnb = 0x08; // RE：接收使能
inline constexpr uint32_t CmdTxEnb = 0x04; // TE：发送使能
inline constexpr uint32_t RxBufEmpty = 0x01; // RX 缓冲空

// ════════════════════════════════════════════════════════════════
// TxPoll(0x38)（datasheet §2.4）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t HPQ    = 0x80; // 高优先级队列 polling（W1）
inline constexpr uint32_t NPQ    = 0x40; // 普通优先级队列 polling（W1）
inline constexpr uint32_t FSWInt = 0x01; // 强制软件中断（W1）

// ════════════════════════════════════════════════════════════════
// DTCCR(0x10) 命令位（datasheet §2.2 / Linux）
// ════════════════════════════════════════════════════════════════
//   · CounterDump  → 芯片把 tally 计数器 DMA 到 CntrAddr，完成后自清。
//                    **非破坏性快照**（Linux ethtool 统计就靠它）；
//   · CounterReset → 清零。Linux 只在 init_counter_offsets 用一次；
//                    驱动通常只用 Dump：Reset 会抹掉“开机以来的累计”。
inline constexpr uint32_t CounterReset = 0x01;
inline constexpr uint32_t CounterDump  = 0x08;

// ════════════════════════════════════════════════════════════════
// Cfg9346(0x50)（datasheet §2.9）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t Cfg9346_Lock   = 0x00; // 低 2 位 00：配置寄存器只读
inline constexpr uint32_t Cfg9346_Unlock = 0xc0; // 低 2 位 11：配置寄存器可写

// ════════════════════════════════════════════════════════════════
// RxConfig(0x44) accept 模式（datasheet §2.8 / Linux rx_mode_bits）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t AcceptErr       = 0x20;
inline constexpr uint32_t AcceptRunt      = 0x10;
inline constexpr uint32_t RX_CONFIG_ACCEPT_ERR_MASK = 0x30;
inline constexpr uint32_t AcceptBroadcast = 0x08;
inline constexpr uint32_t AcceptMulticast = 0x04;
inline constexpr uint32_t AcceptMyPhys    = 0x02;
inline constexpr uint32_t AcceptAllPhys   = 0x01;
inline constexpr uint32_t RX_CONFIG_ACCEPT_OK_MASK = 0x0f;
inline constexpr uint32_t RX_CONFIG_ACCEPT_MASK    = 0x3f;

// RxConfig 其他字段（datasheet §2.8 / Linux）
inline constexpr uint32_t RX128_INT_EN    = (1u << 15); // 8111c and later
inline constexpr uint32_t RX_MULTI_EN     = (1u << 14); // 8111c only
inline constexpr uint32_t RXCFG_FIFO_SHIFT = 13;
inline constexpr uint32_t RX_FIFO_THRESH  = (7u << RXCFG_FIFO_SHIFT); // 111 = 整包
inline constexpr uint32_t RX_EARLY_OFF    = (1u << 11);
inline constexpr uint32_t RX_PAUSE_SLOT_ON = (1u << 11); // 8125b and later（与 RX_EARLY_OFF 同位）
inline constexpr uint32_t RXCFG_DMA_SHIFT = 8;
inline constexpr uint32_t RX_DMA_BURST    = (7u << RXCFG_DMA_SHIFT); // 111 = unlimited

// ════════════════════════════════════════════════════════════════
// TxConfig(0x40)（datasheet §2.7）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t TxInterFrameGapShift = 24; // IFG：8168B 实现 [1:0]，更早代有 [2:0]
inline constexpr uint32_t TxDMAShift           = 8;  // MXDMA[2:0]
inline constexpr uint32_t TXCFG_AUTO_FIFO      = (1u << 7);  // 8111e-vl
inline constexpr uint32_t TXCFG_EMPTY          = (1u << 11); // 8111e-vl

// ════════════════════════════════════════════════════════════════
// 0xec 双寄存器取值域
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t NoEarlyTx   = 0x3f;        // 8169 EarlyTxThres 最大值 = 不 early transmit
inline constexpr uint32_t TxPacketMax = (8064 >> 7); // MTPS 上限（8064 B / 128 B 单位 = 0x3f）
inline constexpr uint32_t EarlySize   = 0x27;        // Linux 对 8168evl_up 的默认 early size

// ════════════════════════════════════════════════════════════════
// PHYstatus(0x6c)（datasheet §2.18）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t TBI_Enable = 0x80; // 8169 TBI；8168B 此位保留
inline constexpr uint32_t TxFlowCtrl = 0x40;
inline constexpr uint32_t RxFlowCtrl = 0x20;
inline constexpr uint32_t _1000bpsF  = 0x10;
inline constexpr uint32_t _100bps    = 0x08;
inline constexpr uint32_t _10bps     = 0x04;
inline constexpr uint32_t LinkStatus = 0x02;
inline constexpr uint32_t FullDup    = 0x01;

// "magic enable v2"（r8169_main.c:577，与 PHYstatus 无关，单独一位）
inline constexpr uint32_t MagicPacket_v2 = (1u << 16);

// ════════════════════════════════════════════════════════════════
// Config1(0x52)（datasheet §2.11）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t LEDS1      = (1u << 7);
inline constexpr uint32_t LEDS0      = (1u << 6);
inline constexpr uint32_t Speed_down = (1u << 4);
inline constexpr uint32_t MEMMAP     = (1u << 3); // 1 = 寄存器在内存 BAR；0 = BAR0 是 I/O 窗口
inline constexpr uint32_t IOMAP      = (1u << 2);
inline constexpr uint32_t VPD        = (1u << 1);
inline constexpr uint32_t PMEnable   = (1u << 0);

// ════════════════════════════════════════════════════════════════
// Config2(0x53)（datasheet §2.12）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t ClkReqEn        = (1u << 7);
inline constexpr uint32_t MSIEnable       = (1u << 5); // 8169 only；8168 保留
inline constexpr uint32_t PCI_Clock_66MHz = 0x01;
inline constexpr uint32_t PCI_Clock_33MHz = 0x00;
inline constexpr uint32_t PME_SIGNAL      = (1u << 5); // 8168c and later（与 MSIEnable 同位）

// ════════════════════════════════════════════════════════════════
// Config3(0x54) / Config4(0x55) / Config5(0x56)
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t MagicPacket = (1u << 5); // CONFIG3：Magic Packet 唤醒
inline constexpr uint32_t LinkUp      = (1u << 4); // CONFIG3：链路重建唤醒
inline constexpr uint32_t Jumbo_En0   = (1u << 2); // CONFIG3：8168 only
inline constexpr uint32_t Rdy_to_L23  = (1u << 1); // CONFIG3
inline constexpr uint32_t Beacon_en   = (1u << 0); // CONFIG3：8168 only
inline constexpr uint32_t Jumbo_En1   = (1u << 1); // CONFIG4：8168 only

inline constexpr uint32_t BWF       = (1u << 6); // CONFIG5：广播唤醒帧
inline constexpr uint32_t MWF       = (1u << 5); // CONFIG5：组播唤醒帧
inline constexpr uint32_t UWF       = (1u << 4); // CONFIG5：单播唤醒帧
inline constexpr uint32_t Spi_en    = (1u << 3);
inline constexpr uint32_t LanWake   = (1u << 1);
inline constexpr uint32_t PMEStatus = (1u << 0);
inline constexpr uint32_t ASPM_en   = (1u << 0); // 与 PMEStatus 同址不同义（代际差异）

// ════════════════════════════════════════════════════════════════
// CPlusCmd(0xe0)（datasheet §2.19）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t EnableBist       = (1u << 15);
inline constexpr uint32_t Mac_dbgo_oe      = (1u << 14);
inline constexpr uint32_t EnAnaPLL         = (1u << 14); // 8169（与 Mac_dbgo_oe 同位）
inline constexpr uint32_t Normal_mode      = (1u << 13);
inline constexpr uint32_t Force_half_dup   = (1u << 12);
inline constexpr uint32_t Force_rxflow_en  = (1u << 11);
inline constexpr uint32_t Force_txflow_en  = (1u << 10);
inline constexpr uint32_t Cxpl_dbg_sel     = (1u << 9);
inline constexpr uint32_t ASF              = (1u << 8);
inline constexpr uint32_t PktCntrDisable   = (1u << 7);
inline constexpr uint32_t Mac_dbgo_sel     = 0x001c;
inline constexpr uint32_t RxVlan           = (1u << 6);
inline constexpr uint32_t RxChkSum         = (1u << 5);
inline constexpr uint32_t PCIDAC           = (1u << 4);
inline constexpr uint32_t PCIMulRW         = (1u << 3);
inline constexpr uint32_t INTT_MASK        = genmask(1, 0);
inline constexpr uint32_t CPCMD_MASK       = (Normal_mode | RxVlan | RxChkSum | INTT_MASK);

// ════════════════════════════════════════════════════════════════
// 间接窗口编码
// ════════════════════════════════════════════════════════════════

// ── PHYAR(0x60)：老 8169 / 部分 8168 的 MII 窗口 ──────────────────
//   写：bit31=1 | reg<<16 | data；硬件完成后清 bit31。
//   读：写 reg<<16；硬件完成后置 bit31，数据在低 16 位。
inline constexpr uint32_t PHYAR_FLAG      = 0x80000000;
inline constexpr uint32_t PHYAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t PHYAR_REG_MASK  = 0x1f;
inline constexpr uint32_t PHYAR_REG_SHIFT = 16;
inline constexpr uint32_t PHYAR_DATA_MASK = 0xffff;

// ── GPHY_OCP(0xb8)：8168G/H 及以后的分页 PHY 窗口 ─────────────────
//   写：bit31=1 | addr<<15 | data；硬件完成后清 bit31。
//   读：写 addr<<15；硬件完成后置 bit31，数据在低 16 位。
//   addr 编码见 r8169_phy.hpp（OCP_STD_PHY_BASE / 分页）。
inline constexpr uint32_t OCPAR_FLAG          = 0x80000000;
inline constexpr uint32_t OCPAR_GPHY_WRITE_CMD = 0x8000f060;
inline constexpr uint32_t OCPAR_GPHY_READ_CMD  = 0x0000f060;

// ── OCPDR(0xb0)：MAC OCP（MCU）窗口，单次写完成，无 FLAG 轮询 ─────
//   写：bit31=1 | addr<<15 | data；读：写 addr<<15 后直接读回。
inline constexpr uint32_t OCPDR_WRITE_CMD     = 0x80000000;
inline constexpr uint32_t OCPDR_READ_CMD      = 0x00000000;
inline constexpr uint32_t OCPDR_REG_MASK      = 0x7f;
inline constexpr uint32_t OCPDR_GPHY_REG_SHIFT = 16;
inline constexpr uint32_t OCPDR_DATA_MASK     = 0xffff;

// ── ERIAR(0x74)/ERIDR(0x70)：ExGMAC 扩展寄存器空间 ────────────────
//   写：ERIAR = addr | mask | type | FLAG；轮询 FLAG 清。
//   读：ERIAR = addr | mask | type；轮询 FLAG 置；读 ERIDR。
inline constexpr uint32_t ERIAR_FLAG           = 0x80000000;
inline constexpr uint32_t ERIAR_WRITE_CMD      = 0x80000000;
inline constexpr uint32_t ERIAR_READ_CMD       = 0x00000000;
inline constexpr uint32_t ERIAR_ADDR_BYTE_ALIGN = 4;
inline constexpr uint32_t ERIAR_TYPE_SHIFT     = 16;
inline constexpr uint32_t ERIAR_EXGMAC         = (0x00u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_MSIX           = (0x01u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_ASF            = (0x02u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_OOB            = (0x02u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_MASK_SHIFT     = 12;
inline constexpr uint32_t ERIAR_MASK_0001      = (0x1u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0011      = (0x3u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0100      = (0x4u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0101      = (0x5u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_1111      = (0xfu << ERIAR_MASK_SHIFT);

// ERI 空间内 8168G/H FIFO 参数地址。字段语义**未公开**（Linux 原话：
// "Exact meaning of FIFO values isn't known."），这里只记录地址与厂商参考值。
inline constexpr uint32_t EriFifoRx        = 0x00c8;
inline constexpr uint32_t EriFifoTx        = 0x00e8;
inline constexpr uint32_t EriFifoPauseLow  = 0x00cc;
inline constexpr uint32_t EriFifoPauseHigh = 0x00d0;

// ── CSIAR(0x68)/CSIDR(0x64) ──────────────────────────────────────
inline constexpr uint32_t CSIAR_FLAG         = 0x80000000;
inline constexpr uint32_t CSIAR_WRITE_CMD    = 0x80000000;
inline constexpr uint32_t CSIAR_BYTE_ENABLE  = 0x0000f000;
inline constexpr uint32_t CSIAR_ADDR_MASK    = 0x00000fff;

// ── EPHYAR(0x80) ─────────────────────────────────────────────────
inline constexpr uint32_t EPHYAR_FLAG      = 0x80000000;
inline constexpr uint32_t EPHYAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t EPHYAR_REG_MASK  = 0x1f;
inline constexpr uint32_t EPHYAR_REG_SHIFT = 16;
inline constexpr uint32_t EPHYAR_DATA_MASK = 0xffff;

// ── EFUSEAR(0xdc) ────────────────────────────────────────────────
inline constexpr uint32_t EFUSEAR_FLAG      = 0x80000000;
inline constexpr uint32_t EFUSEAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t EFUSEAR_READ_CMD  = 0x00000000;
inline constexpr uint32_t EFUSEAR_REG_MASK  = 0x03ff;
inline constexpr uint32_t EFUSEAR_REG_SHIFT = 8;
inline constexpr uint32_t EFUSEAR_DATA_MASK = 0xff;

// ════════════════════════════════════════════════════════════════
// 杂项寄存器位
// ════════════════════════════════════════════════════════════════

// PMCH(0x6f)
inline constexpr uint32_t D3COLD_NO_PLL_DOWN = bit(7);
inline constexpr uint32_t D3HOT_NO_PLL_DOWN  = bit(6);
inline constexpr uint32_t D3_NO_PLL_DOWN     = (bit(7) | bit(6));

// DLLPR(0xd0) / DBG_REG(0xd1)
inline constexpr uint32_t PFM_EN      = (1u << 6);
inline constexpr uint32_t TX_10M_PS_EN = (1u << 7);
inline constexpr uint32_t FIX_NAK_1   = (1u << 4);
inline constexpr uint32_t FIX_NAK_2   = (1u << 3);

// MCU(0xd3)
inline constexpr uint32_t NOW_IS_OOB   = (1u << 7);
inline constexpr uint32_t TX_EMPTY     = (1u << 5);
inline constexpr uint32_t RX_EMPTY     = (1u << 4);
inline constexpr uint32_t RXTX_EMPTY   = (TX_EMPTY | RX_EMPTY);
inline constexpr uint32_t EN_NDP       = (1u << 3);
inline constexpr uint32_t EN_OOB_RESET = (1u << 2);
inline constexpr uint32_t LINK_LIST_RDY = (1u << 1);

// MISC_1(0xf2)
inline constexpr uint32_t PFM_D3COLD_EN = (1u << 6);

// MISC(0xf0)（8168e only）
inline constexpr uint32_t TXPLA_RST      = (1u << 29);
inline constexpr uint32_t DISABLE_LAN_EN = (1u << 23);
inline constexpr uint32_t PWM_EN         = (1u << 22);
inline constexpr uint32_t RXDV_GATED_EN  = (1u << 19);
inline constexpr uint32_t EARLY_TALLY_EN = (1u << 16);

// ALDPS_LTR / LTR_OBFF_LOCK / LTR_SNOOP（扩展空间）
inline constexpr uint32_t ALDPS_LTR_EN        = bit(0);
inline constexpr uint32_t LTR_OBFF_LOCK_EN    = bit(0);
inline constexpr uint32_t LINK_SPEED_CHANGE_EN = bit(14);
inline constexpr uint32_t LTR_SNOOP_EN        = genmask(15, 14);

// COMBO_LTR_EXTEND(0xb6)
inline constexpr uint32_t COMBO_LTR_EXTEND_EN = bit(0);

// IntrMitigate(0xe2) 合并字段
inline constexpr uint32_t RTL_COALESCE_TX_USECS  = genmask(15, 12);
inline constexpr uint32_t RTL_COALESCE_TX_FRAMES = genmask(11, 8);
inline constexpr uint32_t RTL_COALESCE_RX_USECS  = genmask(7, 4);
inline constexpr uint32_t RTL_COALESCE_RX_FRAMES = genmask(3, 0);
inline constexpr uint32_t RTL_COALESCE_T_MAX     = 0x0f;
inline constexpr uint32_t RTL_COALESCE_FRAME_MAX = (RTL_COALESCE_T_MAX * 4);

// ════════════════════════════════════════════════════════════════
// 8125 专有（8168H 用不到；随 Linux 收进来保持移植完整）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t INT_CFG0_ENABLE_8125 = bit(0);
inline constexpr uint32_t INT_CFG0_CLKREQEN    = bit(3);
inline constexpr uint32_t LEDSEL_MASK_8125     = 0x23f;
inline constexpr uint32_t RX_VLAN_INNER_8125   = bit(22);
inline constexpr uint32_t RX_VLAN_OUTER_8125   = bit(23);
inline constexpr uint32_t RX_VLAN_8125         = (RX_VLAN_INNER_8125 | RX_VLAN_OUTER_8125);
inline constexpr uint32_t RX_FETCH_DFLT_8125   = (8u << 27);

// ════════════════════════════════════════════════════════════════
// 编译期钉死
// ════════════════════════════════════════════════════════════════
static_assert(CmdReset == 0x10u, "ChipCmd.CmdReset");
static_assert(CmdRxEnb == 0x08u, "ChipCmd.CmdRxEnb");
static_assert(CmdTxEnb == 0x04u, "ChipCmd.CmdTxEnb");
static_assert(LinkStatus == 0x02u, "PHYstatus.LinkStatus");
static_assert(FullDup == 0x01u, "PHYstatus.FullDup");
static_assert(_1000bpsF == 0x10u, "PHYstatus._1000bpsF");
static_assert(Cfg9346_Unlock == 0xc0u, "Cfg9346.Unlock");
static_assert(CounterReset == 0x01u, "DTCCR.CounterReset");
static_assert(CounterDump == 0x08u, "DTCCR.CounterDump");
static_assert(TxPacketMax == 0x3fu, "TxPacketMax");
static_assert(EarlySize == 0x27u, "EarlySize");
static_assert(CPCMD_MASK == 0x2063u, "CPCMD_MASK");
static_assert(ERIAR_MASK_1111 == 0xf000u, "ERIAR mask 1111");
static_assert(EriFifoRx == 0xc8u && EriFifoTx == 0xe8u, "ERI FIFO 地址");
static_assert(EriFifoPauseLow == 0xccu && EriFifoPauseHigh == 0xd0u, "ERI pause 阈值地址");

} // namespace bits
} // namespace r8169_abi
