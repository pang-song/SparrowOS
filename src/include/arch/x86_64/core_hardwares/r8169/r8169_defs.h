#pragma once
/**
 * r8169_defs.h — Realtek RTL8169/8168 位定义 + 芯片版本识别表（硬件契约）
 *
 * 来源：Linux 7.2.10 `drivers/net/ethernet/realtek/r8169_main.c` +
 *       `r8169.h` 的 `enum rtl_register_content`（L457..L569）、嵌在寄存器
 *       enum 里的 `#define` 位段、`rtl_chip_infos[]`（L105..L218）、
 *       `rtl_chip_infos_extended[]`（L220..L226）、`enum mac_version`
 *       （r8169.h L15..L78），逐条机械移植。
 *
 * 命名：
 *   · Linux 常量名 1:1 保留（`CmdReset`、`PHYstatus::_1000bpsF`、
 *     `RTL_GIGA_MAC_VER_46`……），任何一条都能在 Linux 源里 grep 到；
 *   · Linux 的 `BIT(n)` / `GENMASK(h,l)` → 本地 `bit(n)` / `genmask(h,l)`
 *     constexpr 等价物（表达式形状按原样保留，不做数值化简）。
 *
 * 纪律：
 *   · 本文件是**位语义与芯片识别**的唯一来源；r8169_defs.h 不给偏移；
 *   · 不落驱动策略（例如“默认打开 RxChkSum”）——策略在驱动/探针；
 *   · fw_name 列（Linux `FIRMWARE_*` 固件路径）**有意不移植**：init.elf 没有
 *     固件加载面，第一跳也不做 PHY 配置；将来要加载固件时再补，
 *     缺的是“固件文件名”，不是寄存器契约。
 */
#include <stdint.h>

namespace r8169 {
namespace defs {

// ── Linux GENMASK/BIT 的本地等价物 ────────────────────────────────
constexpr uint32_t bit(uint32_t n) { return 1u << n; }
constexpr uint32_t genmask(uint32_t h, uint32_t l)
{
    return ((~0u << l) & (~0u >> (31u - h)));
}

// ════════════════════════════════════════════════════════════════
// enum rtl_register_content（r8169_main.c:457）——寄存器位语义
// ════════════════════════════════════════════════════════════════

// InterruptStatusBits / IntrStatus(0x3e) 与 IntrMask(0x3c) 共用
inline constexpr uint32_t SYSErr = 0x8000;
inline constexpr uint32_t PCSTimeout = 0x4000;
inline constexpr uint32_t SWInt = 0x0100;
inline constexpr uint32_t TxDescUnavail = 0x0080;
inline constexpr uint32_t RxFIFOOver = 0x0040;
inline constexpr uint32_t LinkChg = 0x0020;
inline constexpr uint32_t RxOverflow = 0x0010;
inline constexpr uint32_t TxErr = 0x0008;
inline constexpr uint32_t TxOK = 0x0004;
inline constexpr uint32_t RxErr = 0x0002;
inline constexpr uint32_t RxOK = 0x0001;

// RxStatusDesc（RX 描述符状态位，第二跳用；先收进来保持移植完整）
inline constexpr uint32_t RxRWT = (1u << 22);
inline constexpr uint32_t RxRES = (1u << 21);
inline constexpr uint32_t RxRUNT = (1u << 20);
inline constexpr uint32_t RxCRC = (1u << 19);

// ChipCmdBits（ChipCmd, 0x37）
inline constexpr uint32_t StopReq = 0x80;
inline constexpr uint32_t CmdReset = 0x10;
inline constexpr uint32_t CmdRxEnb = 0x08;
inline constexpr uint32_t CmdTxEnb = 0x04;
inline constexpr uint32_t RxBufEmpty = 0x01;

// TXPoll（0x38）
inline constexpr uint32_t HPQ = 0x80;   // 高优先级队列 poll 命令
inline constexpr uint32_t NPQ = 0x40;   // 低优先级队列 poll 命令
inline constexpr uint32_t FSWInt = 0x01; // 强制软中断

// DTCCR 命令位（写进 CounterAddrLow 的低位；8168B 寄存器手册 §2.2）
//
//   · CounterDump  → 芯片把 13 项 tally 计数器 DMA 到 CntrAddr，完成后自清。
//                    **非破坏性快照**：Linux `rtl8169_update_counters` 就靠它
//                    做 ethtool 统计，所以反复 dump 不会丢历史值；
//   · CounterReset → 清零。Linux 只在 `rtl8169_init_counter_offsets` 里用一次。
//
// 本仓目前只用 Dump，绝不用 Reset（用 Reset 就等于把"开机以来的累计"抹掉，
// 现场只能靠我们自己记的基线，没有收益）。
inline constexpr uint32_t CounterReset = 0x01;
inline constexpr uint32_t CounterDump = 0x08;

// Tally 计数器块：DTCCR 的目标缓冲，固定 64 B、**64 B 对齐**（CntrAddr[5:0] 被忽略）。
// 13 项布局照 Linux `struct rtl8169_counters`（8168B 手册 §2.2 给的是同一套）：
//
//   0 TxOk(u64)   8 RxOk(u64)   16 TxER(u64)   24 RxEr(u32)   28 MissPkt(u16)
//   30 FAE(u16)   32 Tx1Col(u32) 36 TxMCol(u32) 40 RxOkPhy(u64) 48 RxOkBrd(u64)
//   56 RxOkMul(u32) 60 TxAbt(u16) **62 TxUndrn(u16)**
//
// `TxUndrn` 是这套硬件里唯一明确署名 "underrun" 的观测面（原文："Tx underrun
// and discard packets (only possible on jumbo frames)"）。TX 描述符没有错误位，
// 所以"哪一帧欠载"查不出来，只能按秒对账。
inline constexpr uint32_t TallyBytes = 64;
inline constexpr uint32_t TallyTxOkOffset = 0;          // u64
inline constexpr uint32_t TallyTxErrorOffset = 16;      // u64（abort+carrier lost+underrun+collision）
inline constexpr uint32_t TallyTxAbortOffset = 60;      // u16
inline constexpr uint32_t TallyTxUnderrunOffset = 62;   // u16，小端

// Cfg9346Bits（Cfg9346, 0x50，低 2 位有效）
inline constexpr uint32_t Cfg9346_Lock = 0x00;
inline constexpr uint32_t Cfg9346_Unlock = 0xc0;

// rx_mode_bits（RxConfig 0x44 的 accept 字段）
inline constexpr uint32_t AcceptErr = 0x20;
inline constexpr uint32_t AcceptRunt = 0x10;
inline constexpr uint32_t RX_CONFIG_ACCEPT_ERR_MASK = 0x30;
inline constexpr uint32_t AcceptBroadcast = 0x08;
inline constexpr uint32_t AcceptMulticast = 0x04;
inline constexpr uint32_t AcceptMyPhys = 0x02;
inline constexpr uint32_t AcceptAllPhys = 0x01;
inline constexpr uint32_t RX_CONFIG_ACCEPT_OK_MASK = 0x0f;
inline constexpr uint32_t RX_CONFIG_ACCEPT_MASK = 0x3f;

// TxConfigBits（TxConfig 0x40）
inline constexpr uint32_t TxInterFrameGapShift = 24;
inline constexpr uint32_t TxDMAShift = 8;   // DMA burst 值 (0-7) 的移位

// ── TX 路径（第二跳 2c，逐条对 Linux r8169_main.c）──────────────
// enum rtl_desc_bit（r8169_main.c:582）：描述符 opts1 的高位
inline constexpr uint32_t DescOwn   = (1u << 31);  // 描述符归 NIC 所有
inline constexpr uint32_t RingEnd   = (1u << 30);  // 描述符环的最后一个
inline constexpr uint32_t FirstFrag = (1u << 29);  // 帧的第一个片段
inline constexpr uint32_t LastFrag  = (1u << 28);  // 帧的最后一个片段

// 环/TxConfig 参数（r8169_main.c:69..76）——TXCFG_AUTO_FIFO /
// NoEarlyTx / TxPacketMax / EarlySize 已在本文件下方“嵌在寄存器 enum 里的
// #define 位段”一节定义，这里不重复。
inline constexpr uint32_t TX_DMA_BURST = 7;        // '7' = unlimited
inline constexpr uint32_t InterFrameGap = 0x03;    // 3 = 最短帧间隔

// ── ERI（ExGMAC 扩展寄存器空间）访问 ────────────────────────────
// Linux r8169_main.c:391-407。ERI 不是 BAR0 直映射寄存器：先往 ERIAR
// 下命令（读=FLAG 位 0，写=FLAG 位 1），再轮询 ERIAR.FLAG，最后读 ERIDR。
// 驱动目前**只读**这条通道（取证用），不写任何 ERI 寄存器。
inline constexpr uint32_t EriarFlag     = 0x80000000;  // 命令完成 / 数据就绪
inline constexpr uint32_t EriarMask1111 = 0x0000f000;  // 整个 32 位参与访问
inline constexpr uint32_t EriarExgmac   = 0x00000000;  // type = 0 << 16

// 8168G/H 及以后芯片的 FIFO 参数寄存器（ERI 空间内地址）。
// 原厂驱动 r8168_n.c 在置 TxConfig.bit7 的同一处写这四个地址；
// 字段语义**未公开**（Linux 原话："Exact meaning of FIFO values isn't
// known."），所以这里只记录地址，不解释位含义。
inline constexpr uint32_t EriFifoRx        = 0x00c8;
inline constexpr uint32_t EriFifoTx        = 0x00e8;
inline constexpr uint32_t EriFifoPauseLow  = 0x00cc;
inline constexpr uint32_t EriFifoPauseHigh = 0x00d0;

// 原厂（r8168_n.c，CFG_METHOD_21…37 = 8168G/H 一代）对上面四个地址写入的
// 参考值。**只用于只读取证日志并排对照，不参与任何判定/分支。**
inline constexpr uint32_t FifoRxVendor        = 0x00080002;  // 0xc8
inline constexpr uint32_t FifoTxVendor        = 0x00100006;  // 0xe8
inline constexpr uint32_t FifoPauseLowVendor  = 0x38;        // 0xcc 低字节
inline constexpr uint32_t FifoPauseHighVendor = 0x48;        // 0xd0 低字节

// Config1（0x52）
inline constexpr uint32_t LEDS1 = (1u << 7);
inline constexpr uint32_t LEDS0 = (1u << 6);
inline constexpr uint32_t Speed_down = (1u << 4);
inline constexpr uint32_t MEMMAP = (1u << 3);
inline constexpr uint32_t IOMAP = (1u << 2);
inline constexpr uint32_t VPD = (1u << 1);
inline constexpr uint32_t PMEnable = (1u << 0);

// Config2（0x53）
inline constexpr uint32_t ClkReqEn = (1u << 7);
inline constexpr uint32_t MSIEnable = (1u << 5);   // 8169 only；8168 保留
inline constexpr uint32_t PCI_Clock_66MHz = 0x01;
inline constexpr uint32_t PCI_Clock_33MHz = 0x00;
inline constexpr uint32_t PME_SIGNAL = (1u << 5);  // 8168c and later（与 MSIEnable 同位）

// Config3（0x54）
inline constexpr uint32_t MagicPacket = (1u << 5);
inline constexpr uint32_t LinkUp = (1u << 4);
inline constexpr uint32_t Jumbo_En0 = (1u << 2);   // 8168 only
inline constexpr uint32_t Rdy_to_L23 = (1u << 1);
inline constexpr uint32_t Beacon_en = (1u << 0);   // 8168 only

// Config4（0x55）
inline constexpr uint32_t Jumbo_En1 = (1u << 1);   // 8168 only

// Config5（0x56）
inline constexpr uint32_t BWF = (1u << 6);
inline constexpr uint32_t MWF = (1u << 5);
inline constexpr uint32_t UWF = (1u << 4);
inline constexpr uint32_t Spi_en = (1u << 3);
inline constexpr uint32_t LanWake = (1u << 1);
inline constexpr uint32_t PMEStatus = (1u << 0);
inline constexpr uint32_t ASPM_en = (1u << 0);

// CPlusCmd（0xe0）
inline constexpr uint32_t EnableBist = (1u << 15);
inline constexpr uint32_t Mac_dbgo_oe = (1u << 14);
inline constexpr uint32_t EnAnaPLL = (1u << 14);   // 8169
inline constexpr uint32_t Normal_mode = (1u << 13);
inline constexpr uint32_t Force_half_dup = (1u << 12);
inline constexpr uint32_t Force_rxflow_en = (1u << 11);
inline constexpr uint32_t Force_txflow_en = (1u << 10);
inline constexpr uint32_t Cxpl_dbg_sel = (1u << 9);
inline constexpr uint32_t ASF = (1u << 8);
inline constexpr uint32_t PktCntrDisable = (1u << 7);
inline constexpr uint32_t Mac_dbgo_sel = 0x001c;
inline constexpr uint32_t RxVlan = (1u << 6);
inline constexpr uint32_t RxChkSum = (1u << 5);
inline constexpr uint32_t PCIDAC = (1u << 4);
inline constexpr uint32_t PCIMulRW = (1u << 3);
inline constexpr uint32_t INTT_MASK = genmask(1, 0);
inline constexpr uint32_t CPCMD_MASK =
    (Normal_mode | RxVlan | RxChkSum | INTT_MASK);

// rtl8169_PHYstatus（0x6c，8 位）
inline constexpr uint32_t TBI_Enable = 0x80;
inline constexpr uint32_t TxFlowCtrl = 0x40;
inline constexpr uint32_t RxFlowCtrl = 0x20;
inline constexpr uint32_t _1000bpsF = 0x10;
inline constexpr uint32_t _100bps = 0x08;
inline constexpr uint32_t _10bps = 0x04;
inline constexpr uint32_t LinkStatus = 0x02;
inline constexpr uint32_t FullDup = 0x01;

// ── 嵌在寄存器 enum 里的 #define 位段 ─────────────────────────────
// TX_CONFIG_V2 相关（r8169_main.c:276）
inline constexpr uint32_t TXCFG_AUTO_FIFO = (1u << 7);   // 8111e-vl
inline constexpr uint32_t TXCFG_EMPTY = (1u << 11);      // 8111e-vl

// RxConfig（r8169_main.c:280）
inline constexpr uint32_t RX128_INT_EN = (1u << 15);    // 8111c and later
inline constexpr uint32_t RX_MULTI_EN = (1u << 14);     // 8111c only
inline constexpr uint32_t RXCFG_FIFO_SHIFT = 13;
inline constexpr uint32_t RX_FIFO_THRESH = (7u << RXCFG_FIFO_SHIFT);
inline constexpr uint32_t RX_EARLY_OFF = (1u << 11);
inline constexpr uint32_t RX_PAUSE_SLOT_ON = (1u << 11); // 8125b and later
inline constexpr uint32_t RXCFG_DMA_SHIFT = 8;
inline constexpr uint32_t RX_DMA_BURST = (7u << RXCFG_DMA_SHIFT);

// 0xec 双名寄存器的取值域（r8169_main.c:318/322）
inline constexpr uint32_t NoEarlyTx = 0x3f;      // Max value: no early transmit
inline constexpr uint32_t TxPacketMax = (8064 >> 7);
inline constexpr uint32_t EarlySize = 0x27;
// 本驱动的 early-transmit 阈值（0xec）默认值，单位 128 B，取值 0..0x3f。
// 默认取 Linux 对 8168evl_up 的 `EarlySize`(0x27 = 4992 B)：2026-11-23 的两轮
// 消融证明这一位会显著改变 9K 行为（0x27 坏帧、0x3f 死锁），但同晚的"同一
// 二进制复跑 + 纯 Linux 端到端对照"把坏帧成因指向链路而不是这一位（判定见
// real_mechain_test 报告）。所以默认回到与 Linux 一致，旋钮留给链路验收后扫档。
inline constexpr uint32_t EarlyTxThreshold = 0x27;

// LTR / ALDPS（r8169_main.c:338）
inline constexpr uint32_t ALDPS_LTR_EN = bit(0);
inline constexpr uint32_t LTR_OBFF_LOCK_EN = bit(0);
inline constexpr uint32_t LINK_SPEED_CHANGE_EN = bit(14);
inline constexpr uint32_t LTR_SNOOP_EN = genmask(15, 14);

// CSI 窗口（r8169_main.c:347）
inline constexpr uint32_t CSIAR_FLAG = 0x80000000;
inline constexpr uint32_t CSIAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t CSIAR_BYTE_ENABLE = 0x0000f000;
inline constexpr uint32_t CSIAR_ADDR_MASK = 0x00000fff;

// PMCH（r8169_main.c:351）
inline constexpr uint32_t D3COLD_NO_PLL_DOWN = bit(7);
inline constexpr uint32_t D3HOT_NO_PLL_DOWN = bit(6);
inline constexpr uint32_t D3_NO_PLL_DOWN = (bit(7) | bit(6));

// EPHYAR 窗口（r8169_main.c:355）
inline constexpr uint32_t EPHYAR_FLAG = 0x80000000;
inline constexpr uint32_t EPHYAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t EPHYAR_REG_MASK = 0x1f;
inline constexpr uint32_t EPHYAR_REG_SHIFT = 16;
inline constexpr uint32_t EPHYAR_DATA_MASK = 0xffff;

// DLLPR / DBG_REG（r8169_main.c:361）
inline constexpr uint32_t PFM_EN = (1u << 6);
inline constexpr uint32_t TX_10M_PS_EN = (1u << 7);
inline constexpr uint32_t FIX_NAK_1 = (1u << 4);
inline constexpr uint32_t FIX_NAK_2 = (1u << 3);

// MCU（0xd3，r8169_main.c:368）
inline constexpr uint32_t NOW_IS_OOB = (1u << 7);
inline constexpr uint32_t TX_EMPTY = (1u << 5);
inline constexpr uint32_t RX_EMPTY = (1u << 4);
inline constexpr uint32_t RXTX_EMPTY = (TX_EMPTY | RX_EMPTY);
inline constexpr uint32_t EN_NDP = (1u << 3);
inline constexpr uint32_t EN_OOB_RESET = (1u << 2);
inline constexpr uint32_t LINK_LIST_RDY = (1u << 1);

// EFUSEAR 窗口（r8169_main.c:376）
inline constexpr uint32_t EFUSEAR_FLAG = 0x80000000;
inline constexpr uint32_t EFUSEAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t EFUSEAR_READ_CMD = 0x00000000;
inline constexpr uint32_t EFUSEAR_REG_MASK = 0x03ff;
inline constexpr uint32_t EFUSEAR_REG_SHIFT = 8;
inline constexpr uint32_t EFUSEAR_DATA_MASK = 0xff;

// MISC_1（0xf2，r8169_main.c:384）
inline constexpr uint32_t PFM_D3COLD_EN = (1u << 6);

// ERI 窗口（r8169_main.c:393）
inline constexpr uint32_t ERIAR_FLAG = 0x80000000;
inline constexpr uint32_t ERIAR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t ERIAR_READ_CMD = 0x00000000;
inline constexpr uint32_t ERIAR_ADDR_BYTE_ALIGN = 4;
inline constexpr uint32_t ERIAR_TYPE_SHIFT = 16;
inline constexpr uint32_t ERIAR_EXGMAC = (0x00u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_MSIX = (0x01u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_ASF = (0x02u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_OOB = (0x02u << ERIAR_TYPE_SHIFT);
inline constexpr uint32_t ERIAR_MASK_SHIFT = 12;
inline constexpr uint32_t ERIAR_MASK_0001 = (0x1u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0011 = (0x3u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0100 = (0x4u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_0101 = (0x5u << ERIAR_MASK_SHIFT);
inline constexpr uint32_t ERIAR_MASK_1111 = (0xfu << ERIAR_MASK_SHIFT);

// OCP 窗口（r8169_main.c:409）
inline constexpr uint32_t OCPDR_WRITE_CMD = 0x80000000;
inline constexpr uint32_t OCPDR_READ_CMD = 0x00000000;
inline constexpr uint32_t OCPDR_REG_MASK = 0x7f;
inline constexpr uint32_t OCPDR_GPHY_REG_SHIFT = 16;
inline constexpr uint32_t OCPDR_DATA_MASK = 0xffff;
inline constexpr uint32_t OCPAR_FLAG = 0x80000000;
inline constexpr uint32_t OCPAR_GPHY_WRITE_CMD = 0x8000f060;
inline constexpr uint32_t OCPAR_GPHY_READ_CMD = 0x0000f060;

// MISC（0xf0，8168e only，r8169_main.c:421）
inline constexpr uint32_t TXPLA_RST = (1u << 29);
inline constexpr uint32_t DISABLE_LAN_EN = (1u << 23);
inline constexpr uint32_t PWM_EN = (1u << 22);
inline constexpr uint32_t RXDV_GATED_EN = (1u << 19);
inline constexpr uint32_t EARLY_TALLY_EN = (1u << 16);

// COMBO_LTR_EXTEND（r8169_main.c:428）
inline constexpr uint32_t COMBO_LTR_EXTEND_EN = bit(0);

// 8125 常量（8168H 用不到；随源 enum 收进来保持移植完整）
inline constexpr uint32_t LEDSEL_MASK_8125 = 0x23f;
inline constexpr uint32_t RX_VLAN_INNER_8125 = bit(22);
inline constexpr uint32_t RX_VLAN_OUTER_8125 = bit(23);
inline constexpr uint32_t RX_VLAN_8125 = (RX_VLAN_INNER_8125 | RX_VLAN_OUTER_8125);
inline constexpr uint32_t RX_FETCH_DFLT_8125 = (8u << 27);

// IntrMitigate(0xe2) 合并字段（r8169_main.c:306）
inline constexpr uint32_t RTL_COALESCE_TX_USECS = genmask(15, 12);
inline constexpr uint32_t RTL_COALESCE_TX_FRAMES = genmask(11, 8);
inline constexpr uint32_t RTL_COALESCE_RX_USECS = genmask(7, 4);
inline constexpr uint32_t RTL_COALESCE_RX_FRAMES = genmask(3, 0);
inline constexpr uint32_t RTL_COALESCE_T_MAX = 0x0f;
inline constexpr uint32_t RTL_COALESCE_FRAME_MAX = (RTL_COALESCE_T_MAX * 4);

// ════════════════════════════════════════════════════════════════
// 芯片版本识别（r8169.h enum mac_version + r8169_main.c 识别函数）
// ════════════════════════════════════════════════════════════════

// 与 Linux `enum mac_version`（r8169.h:15）同名同序；被移除的历史项
// （VER_11/12/13/16/27/41/45/47/49/50/60/62/67..69/71..79）按源码注释
// 原样保留在注释里——序号是表匹配的返回值，乱序会破坏与 Linux 的对拍。
enum mac_version : uint8_t {
    /* support for ancient RTL_GIGA_MAC_VER_01 has been removed */
    RTL_GIGA_MAC_VER_02,
    RTL_GIGA_MAC_VER_03,
    RTL_GIGA_MAC_VER_04,
    RTL_GIGA_MAC_VER_05,
    RTL_GIGA_MAC_VER_06,
    RTL_GIGA_MAC_VER_07,
    RTL_GIGA_MAC_VER_08,
    RTL_GIGA_MAC_VER_09,
    RTL_GIGA_MAC_VER_10,
    /* VER_11 / VER_12(=VER_17) / VER_13(=VER_10) / VER_16(=VER_10) removed */
    RTL_GIGA_MAC_VER_14,
    RTL_GIGA_MAC_VER_17,
    RTL_GIGA_MAC_VER_18,
    RTL_GIGA_MAC_VER_19,
    RTL_GIGA_MAC_VER_20,
    RTL_GIGA_MAC_VER_21,
    RTL_GIGA_MAC_VER_22,
    RTL_GIGA_MAC_VER_23,
    RTL_GIGA_MAC_VER_24,
    RTL_GIGA_MAC_VER_25,
    RTL_GIGA_MAC_VER_26,
    /* VER_27 removed */
    RTL_GIGA_MAC_VER_28,
    RTL_GIGA_MAC_VER_29,
    RTL_GIGA_MAC_VER_30,
    RTL_GIGA_MAC_VER_31,
    RTL_GIGA_MAC_VER_32,
    RTL_GIGA_MAC_VER_33,
    RTL_GIGA_MAC_VER_34,
    RTL_GIGA_MAC_VER_35,
    RTL_GIGA_MAC_VER_36,
    RTL_GIGA_MAC_VER_37,
    RTL_GIGA_MAC_VER_38,
    RTL_GIGA_MAC_VER_39,
    RTL_GIGA_MAC_VER_40,
    /* VER_41 removed */
    RTL_GIGA_MAC_VER_42,
    RTL_GIGA_MAC_VER_43,
    RTL_GIGA_MAC_VER_44,
    /* VER_45 removed */
    RTL_GIGA_MAC_VER_46,
    /* VER_47 removed */
    RTL_GIGA_MAC_VER_48,
    /* VER_49 / VER_50 removed */
    RTL_GIGA_MAC_VER_51,
    RTL_GIGA_MAC_VER_52,
    /* VER_60 removed */
    RTL_GIGA_MAC_VER_61,
    RTL_GIGA_MAC_VER_63,
    RTL_GIGA_MAC_VER_64,
    RTL_GIGA_MAC_VER_65,
    RTL_GIGA_MAC_VER_66,
    RTL_GIGA_MAC_VER_70,
    RTL_GIGA_MAC_VER_80,
    RTL_GIGA_MAC_NONE,
    RTL_GIGA_MAC_VER_LAST = RTL_GIGA_MAC_NONE - 1,
    RTL_GIGA_MAC_VER_EXTENDED
};

/// 芯片表条目 = Linux `struct rtl_chip_info` 去掉 fw_name 列（见文件头说明）。
struct chip_info {
    uint32_t    mask;
    uint32_t    val;
    mac_version version;
    const char* name;   // nullptr = 需走扩展 XID 路径 / catch-all
};

// Linux `rtl8169_get_chip_version()` 里两个 !gmii 特例条目（r8169_main.c:2450）。
// mask/val 不参与匹配（函数直接返回它们），按 0/0 占位。
inline constexpr chip_info CHIP_8106EUS_INFO = {
    0u, 0u, RTL_GIGA_MAC_VER_43, "RTL8106eus"
};
inline constexpr chip_info CHIP_8107E_INFO = {
    0u, 0u, RTL_GIGA_MAC_VER_48, "RTL8107e"
};

// rtl_chip_infos[]（r8169_main.c:105..218），条目与顺序 1:1。
inline constexpr chip_info CHIP_INFOS[] = {
    /* 8127A family. */
    { 0x7cf, 0x6c9, RTL_GIGA_MAC_VER_80, "RTL8127A" },
    /* 8126A family. */
    { 0x7cf, 0x64a, RTL_GIGA_MAC_VER_70, "RTL8126A" },
    { 0x7cf, 0x649, RTL_GIGA_MAC_VER_70, "RTL8126A" },
    /* 8125BP family. */
    { 0x7cf, 0x681, RTL_GIGA_MAC_VER_66, "RTL8125BP" },
    /* 8125CP family */
    { 0x7cf, 0x708, RTL_GIGA_MAC_VER_65, "RTL8125CP" },
    /* 8125D family. */
    { 0x7cf, 0x68b, RTL_GIGA_MAC_VER_64, "RTL9151A" },
    { 0x7cf, 0x68a, RTL_GIGA_MAC_VER_64, "RTL8125K" },
    { 0x7cf, 0x689, RTL_GIGA_MAC_VER_64, "RTL8125D" },
    { 0x7cf, 0x688, RTL_GIGA_MAC_VER_64, "RTL8125D" },
    /* 8125B family. */
    { 0x7cf, 0x641, RTL_GIGA_MAC_VER_63, "RTL8125B" },
    /* 8125A family. */
    { 0x7cf, 0x609, RTL_GIGA_MAC_VER_61, "RTL8125A" },
    /* RTL8117 */
    { 0x7cf, 0x54b, RTL_GIGA_MAC_VER_52, "RTL8168fp/RTL8117" },
    { 0x7cf, 0x54a, RTL_GIGA_MAC_VER_52, "RTL8168fp/RTL8117" },
    /* 8168EP family. */
    { 0x7cf, 0x502, RTL_GIGA_MAC_VER_51, "RTL8168ep/8111ep" },
    /* 8168H family. */
    { 0x7cf, 0x541, RTL_GIGA_MAC_VER_46, "RTL8168h/8111h" },
    /* Realtek calls it RTL8168M, but it's handled like RTL8168H */
    { 0x7cf, 0x6c0, RTL_GIGA_MAC_VER_46, "RTL8168M" },
    /* 8168G family. */
    { 0x7cf, 0x5c8, RTL_GIGA_MAC_VER_44, "RTL8411b" },
    { 0x7cf, 0x509, RTL_GIGA_MAC_VER_42, "RTL8168gu/8111gu" },
    { 0x7cf, 0x4c0, RTL_GIGA_MAC_VER_40, "RTL8168g/8111g" },
    /* 8168F family. */
    { 0x7c8, 0x488, RTL_GIGA_MAC_VER_38, "RTL8411" },
    { 0x7cf, 0x481, RTL_GIGA_MAC_VER_36, "RTL8168f/8111f" },
    { 0x7cf, 0x480, RTL_GIGA_MAC_VER_35, "RTL8168f/8111f" },
    /* 8168E family. */
    { 0x7c8, 0x2c8, RTL_GIGA_MAC_VER_34, "RTL8168evl/8111evl" },
    { 0x7cf, 0x2c1, RTL_GIGA_MAC_VER_32, "RTL8168e/8111e" },
    { 0x7c8, 0x2c0, RTL_GIGA_MAC_VER_33, "RTL8168e/8111e" },
    /* 8168D family. */
    { 0x7cf, 0x281, RTL_GIGA_MAC_VER_25, "RTL8168d/8111d" },
    { 0x7c8, 0x280, RTL_GIGA_MAC_VER_26, "RTL8168d/8111d" },
    /* 8168DP family. */
    { 0x7cf, 0x28a, RTL_GIGA_MAC_VER_28, "RTL8168dp/8111dp" },
    { 0x7cf, 0x28b, RTL_GIGA_MAC_VER_31, "RTL8168dp/8111dp" },
    /* 8168C family. */
    { 0x7cf, 0x3c9, RTL_GIGA_MAC_VER_23, "RTL8168cp/8111cp" },
    { 0x7cf, 0x3c8, RTL_GIGA_MAC_VER_18, "RTL8168cp/8111cp" },
    { 0x7c8, 0x3c8, RTL_GIGA_MAC_VER_24, "RTL8168cp/8111cp" },
    { 0x7cf, 0x3c0, RTL_GIGA_MAC_VER_19, "RTL8168c/8111c" },
    { 0x7cf, 0x3c2, RTL_GIGA_MAC_VER_20, "RTL8168c/8111c" },
    { 0x7cf, 0x3c3, RTL_GIGA_MAC_VER_21, "RTL8168c/8111c" },
    { 0x7c8, 0x3c0, RTL_GIGA_MAC_VER_22, "RTL8168c/8111c" },
    /* 8168B family. */
    { 0x7c8, 0x380, RTL_GIGA_MAC_VER_17, "RTL8168b/8111b" },
    /* This one is very old and rare, support has been removed.
     * { 0x7c8, 0x300, RTL_GIGA_MAC_VER_11, "RTL8168b/8111b" },
     */
    /* 8101 family. */
    { 0x7c8, 0x448, RTL_GIGA_MAC_VER_39, "RTL8106e" },
    { 0x7c8, 0x440, RTL_GIGA_MAC_VER_37, "RTL8402" },
    { 0x7cf, 0x409, RTL_GIGA_MAC_VER_29, "RTL8105e" },
    { 0x7c8, 0x408, RTL_GIGA_MAC_VER_30, "RTL8105e" },
    { 0x7cf, 0x349, RTL_GIGA_MAC_VER_08, "RTL8102e" },
    { 0x7cf, 0x249, RTL_GIGA_MAC_VER_08, "RTL8102e" },
    { 0x7cf, 0x348, RTL_GIGA_MAC_VER_07, "RTL8102e" },
    { 0x7cf, 0x248, RTL_GIGA_MAC_VER_07, "RTL8102e" },
    { 0x7cf, 0x240, RTL_GIGA_MAC_VER_14, "RTL8401" },
    { 0x7c8, 0x348, RTL_GIGA_MAC_VER_09, "RTL8102e/RTL8103e" },
    { 0x7c8, 0x248, RTL_GIGA_MAC_VER_09, "RTL8102e/RTL8103e" },
    { 0x7c8, 0x340, RTL_GIGA_MAC_VER_10, "RTL8101e/RTL8100e" },
    /* 8110 family. */
    { 0xfc8, 0x980, RTL_GIGA_MAC_VER_06, "RTL8169sc/8110sc" },
    { 0xfc8, 0x180, RTL_GIGA_MAC_VER_05, "RTL8169sc/8110sc" },
    { 0xfc8, 0x100, RTL_GIGA_MAC_VER_04, "RTL8169sb/8110sb" },
    { 0xfc8, 0x040, RTL_GIGA_MAC_VER_03, "RTL8110s" },
    { 0xfc8, 0x008, RTL_GIGA_MAC_VER_02, "RTL8169s" },
    /* extended chip version（name=nullptr：命中后要读 TX_CONFIG_V2 再查
     * CHIP_INFOS_EXTENDED） */
    { 0x7cf, 0x7c8, RTL_GIGA_MAC_VER_EXTENDED, nullptr },
    /* Catch-all（必然兜底命中） */
    { 0x000, 0x000, RTL_GIGA_MAC_NONE, nullptr }
};
inline constexpr uint32_t CHIP_INFOS_COUNT =
    sizeof(CHIP_INFOS) / sizeof(CHIP_INFOS[0]);

// rtl_chip_infos_extended[]（r8169_main.c:220..226）
inline constexpr chip_info CHIP_INFOS_EXTENDED[] = {
    { 0x7fffffff, 0x00000000, RTL_GIGA_MAC_VER_64, "RTL9151AS" },
    /* Catch-all */
    { 0x00000000, 0x00000000, RTL_GIGA_MAC_NONE, nullptr }
};
inline constexpr uint32_t CHIP_INFOS_EXTENDED_COUNT =
    sizeof(CHIP_INFOS_EXTENDED) / sizeof(CHIP_INFOS_EXTENDED[0]);

/// XID 提取（r8169_main.c:5660：`xid = (txconfig >> 20) & 0xfcf`）。
constexpr uint32_t xid_from_txconfig(uint32_t txconfig)
{
    return (txconfig >> 20) & 0xfcfu;
}

/// gmii 判定（r8169_main.c:5627：`RTL_CFG_NO_GBIT` 只给 0x8136）。
constexpr bool gmii_from_pci_device(uint16_t device_id)
{
    return device_id != 0x8136u;
}

/// Linux `rtl8169_get_chip_version()`（r8169_main.c:2447）的 constexpr 移植。
/// 返回 nullptr 仅在表被改坏时发生（源表尾有 catch-all，正常必然命中）。
constexpr const chip_info* get_chip_version(uint32_t xid, bool gmii)
{
    for (uint32_t i = 0; i < CHIP_INFOS_COUNT; ++i) {
        const chip_info* p = &CHIP_INFOS[i];
        if ((xid & p->mask) != p->val) continue;
        /* Chips combining a 1Gbps MAC with a 100Mbps PHY（!gmii 特例） */
        if (p->version == RTL_GIGA_MAC_VER_42 && !gmii)
            return &CHIP_8106EUS_INFO;
        if (p->version == RTL_GIGA_MAC_VER_46 && !gmii)
            return &CHIP_8107E_INFO;
        return p;
    }
    return nullptr;
}

/// Linux `rtl_is_8168evl_up()`（r8169_main.c:871）：VER_34..VER_52（不含 39）。
/// 只决定 `MaxTxPacketSize` 写不写 `EarlySize`（`rtl_hw_start_8168` 的写法）。
///
/// 为什么放在 defs.h（2026-11-04）：原来是 controller.cpp 内部的一个函数，
/// 现在 W-C1 的实验要复现同一条 bring-up 路径。规则只该有一处 ——
/// 这是**纯芯片表判定，不碰硬件**，所以能 constexpr 进这里。
constexpr bool is_8168evl_up(uint32_t xid)
{
    const chip_info* c = get_chip_version(xid, true);
    return c != nullptr && c->version >= RTL_GIGA_MAC_VER_34 &&
           c->version != RTL_GIGA_MAC_VER_39 &&
           c->version <= RTL_GIGA_MAC_VER_52;
}

/// Linux `rtl8169_get_extended_chip_version()`（r8169_main.c:2473）。
constexpr const chip_info* get_extended_chip_version(uint32_t xid2)
{
    for (uint32_t i = 0; i < CHIP_INFOS_EXTENDED_COUNT; ++i) {
        const chip_info* p = &CHIP_INFOS_EXTENDED[i];
        if ((xid2 & p->mask) == p->val) return p;
    }
    return nullptr;
}

/// Linux `rtl8169_pci_tbl[]`（r8169_main.c:228）里 **Realtek vendor** 的条目。
/// 裁剪理由：scan filter 只放行 vendor 0x10ec，DLINK/AT/USR/LINKSYS/NCUBE/
/// 0001:8168 这些非 Realtek 条目在本探针的过滤下永远不可见，收进来反而
/// 造成“这些 vendor 也会被扫到”的错觉。
inline constexpr uint16_t R8169_REALTEK_DEVICE_IDS[] = {
    0x2502, 0x2600, 0x8129, 0x8136, 0x8161, 0x8162, 0x8167,
    0x8168, 0x8169, 0x8125, 0x8126, 0x8127, 0x3000, 0x5000, 0x0e10
};

/// 这颗 device id 是否是 Linux r8169 驱动认领的 Realtek 网卡。
constexpr bool is_claimed_realtek_device(uint16_t device_id)
{
    for (uint32_t i = 0;
         i < sizeof(R8169_REALTEK_DEVICE_IDS) /
             sizeof(R8169_REALTEK_DEVICE_IDS[0]);
         ++i) {
        if (R8169_REALTEK_DEVICE_IDS[i] == device_id) return true;
    }
    return false;
}

// ════════════════════════════════════════════════════════════════
// 与 Linux 同值的编译期钉死
// ════════════════════════════════════════════════════════════════
static_assert(CmdReset == 0x10u, "ChipCmd.CmdReset");
static_assert(CmdRxEnb == 0x08u, "ChipCmd.CmdRxEnb");
static_assert(CmdTxEnb == 0x04u, "ChipCmd.CmdTxEnb");
static_assert(LinkStatus == 0x02u, "PHYstatus.LinkStatus");
static_assert(FullDup == 0x01u, "PHYstatus.FullDup");
static_assert(_1000bpsF == 0x10u, "PHYstatus._1000bpsF");
static_assert(Cfg9346_Unlock == 0xc0u, "Cfg9346.Unlock");
static_assert(CounterReset == 0x01u, "DumpCounterCommand.CounterReset");
static_assert(CounterDump == 0x08u, "DumpCounterCommand.CounterDump");
static_assert(TallyBytes == 64u, "tally counter block bytes");
static_assert(TallyTxOkOffset == 0u, "tally TxOk offset");
static_assert(TallyTxErrorOffset == 16u, "tally TxER offset");
static_assert(TallyTxAbortOffset == 60u, "tally TxAbt offset");
static_assert(TallyTxUnderrunOffset == 62u, "tally TxUndrn offset");
static_assert(TallyTxOkOffset + 8u <= TallyBytes, "tally TxOk 在块内");
static_assert(TallyTxErrorOffset + 8u <= TallyBytes, "tally TxER 在块内");
static_assert(TallyTxUnderrunOffset + 2u <= TallyBytes, "tally TxUndrn 在块内");
static_assert((TallyBytes & (TallyBytes - 1u)) == 0u, "tally 块 64 B 对齐");
static_assert(DescOwn == 0x80000000u, "tx desc DescOwn");
static_assert(RingEnd == 0x40000000u, "tx desc RingEnd");
static_assert(FirstFrag == 0x20000000u, "tx desc FirstFrag");
static_assert(LastFrag == 0x10000000u, "tx desc LastFrag");
static_assert(TX_DMA_BURST == 7u, "TX_DMA_BURST");
static_assert(InterFrameGap == 0x03u, "InterFrameGap");
static_assert(EriarFlag == 0x80000000u, "ERIAR.FLAG");
static_assert(EriarMask1111 == 0xf000u, "ERIAR mask 1111");
static_assert(EriFifoRx == 0xc8u && EriFifoTx == 0xe8u, "ERI FIFO 地址");
static_assert(EriFifoPauseLow == 0xccu && EriFifoPauseHigh == 0xd0u,
              "ERI pause 阈值地址");
static_assert(TxPacketMax == 0x3fu, "TxPacketMax");
static_assert(EarlySize == 0x27u, "EarlySize");
static_assert(xid_from_txconfig(0x54100000u) == 0x541u, "XID 提取");
static_assert(gmii_from_pci_device(0x8168), "8168 是 gigabit");
static_assert(!gmii_from_pci_device(0x8136), "8136 是 RTL_CFG_NO_GBIT");
static_assert(get_chip_version(0x541u, true) != nullptr, "8168H XID 命中");
static_assert(get_chip_version(0x541u, true)->version ==
                  RTL_GIGA_MAC_VER_46,
              "8168H XID → VER_46");
static_assert(get_chip_version(0x541u, true)->name[0] == 'R', "芯片名非空");
static_assert(get_chip_version(0x7c8u, true)->version ==
                  RTL_GIGA_MAC_VER_EXTENDED,
              "0x7c8 → 扩展 XID 路径");

} // namespace defs
} // namespace r8169
