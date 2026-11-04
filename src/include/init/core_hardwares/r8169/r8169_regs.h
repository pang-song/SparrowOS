#pragma once
/**
 * r8169_regs.h — Realtek RTL8169/8168/8101 MAC 寄存器偏移（硬件契约）
 *
 * 来源：Linux 7.2.10 `drivers/net/ethernet/realtek/r8169_main.c` 的四个
 *   `enum rtl_registers` / `enum rtl8168_8101_registers` /
 *   `enum rtl8168_registers` / `enum rtl8125_registers`（L256..L447），
 *   逐条机械移植。
 *   · 名称 1:1 保留（与 Linux 源可 grep 对拍）；
 *   · 语法改成 SparrowOS 风格：`#pragma once` + namespace + `uint32_t`；
 *   · 嵌在 enum 里的 `#define` 位语义不在本文件——全部在 r8169_defs.h。
 *
 * 范围与边界：
 *   · 本文件只放 **BAR0 内的寄存器字节偏移**，不解释位语义（r8169_defs.h）；
 *   · 偏移是「BAR0 + offset」，不是绝对物理地址；
 *   · 同一偏移在不同子家族有别名（如 0xd0 = DLLPR@8168d+ / RDSAR1@8168c、
 *     0xec = EarlyTxThres@8169 / MaxTxPacketSize@8101/8168、0xf8 =
 *     FuncPresetState / IBCR0）——两个名字都收进来并注释，不做合并：
 *     合并会让下一个人无法判断“这颗芯片上该信哪个名字”；
 *   · 0x60b0 及 0xe0xx 是**扩展空间**寄存器（需 BAR0 ≥ 0xe0a6）；
 *     BAR 尺寸由真机探测决定，probe 对越界读会先查 bar0_bytes 再读
 *     （2026-11-04 第一跳的目标就是把这台机器的真实 BAR 尺寸打出来）。
 *
 * 可靠性：
 *   · 关键偏移在文件末尾用 static_assert 钉死（与 Linux r8169 同值）；
 *   · 移植时源 enum 里有什么就收进来，不做“只留用得到的”裁剪——
 *     裁剪会让下一个人无法判断“没有这个寄存器”还是“移植时漏了”。
 *
 * 第一跳读取纪律（r8169_probe.cpp）：
 *   · 本家族寄存器的读基本无副作用；IntrStatus(0x3e) 是 **W1C**（写 1 清零），
 *     读不清——与 e1000e 的 ICR（R/clr）不同，无需放最后；
 *   · EPHYAR/CSIAR/EFUSEAR/OCPAR/PHYAR/ERIAR 是**间接窗口的地址寄存器**，
 *     纯读只是回读上次窗口状态，不触发访问（触发要写 FLAG 位）——第一跳
 *     只读不写，绝不发起 ERI/CSI/OCP/PHY 访问；
 *   · FLASH(0x30)/ERSR(0x36) 在 Linux r8169 里只写不读（无读先例），
 *     第一跳仍然读并把值打出来——这正是“探测版面”要的实测数据，
 *     若真机回读异常，日志里会直接看到。
 */
#include <stdint.h>

namespace r8169 {
namespace regs {

// ── 通用（rtl_registers，r8169_main.c:256）────────────────────────
inline constexpr uint32_t MAC0 = 0x00000;   // Ethernet hardware address（低 4 字节）
inline constexpr uint32_t MAC4 = 0x00004;   // MAC 高字节区（8168 写 W32，站址只用低 2 字节）
inline constexpr uint32_t MAR0 = 0x00008;   // Multicast filter（首 dword）
inline constexpr uint32_t CounterAddrLow = 0x00010;   // 统计计数器 DMA 地址低
inline constexpr uint32_t CounterAddrHigh = 0x00014;  // 统计计数器 DMA 地址高
inline constexpr uint32_t TxDescStartAddrLow = 0x00020;   // TX 描述符环基址低
inline constexpr uint32_t TxDescStartAddrHigh = 0x00024;  // TX 描述符环基址高
inline constexpr uint32_t TxHDescStartAddrLow = 0x00028;  // 高优先级 TX 环基址低（8169）
inline constexpr uint32_t TxHDescStartAddrHigh = 0x0002c; // 高优先级 TX 环基址高（8169）
inline constexpr uint32_t FLASH = 0x00030;   // FLASH 访问（Linux 只写；第一跳试读）
inline constexpr uint32_t ERSR = 0x00036;    // Early Rx status（Linux 只写；第一跳试读）
inline constexpr uint32_t ChipCmd = 0x00037; // Chip command（8 位：reset/rx/tx enable）
inline constexpr uint32_t TxPoll = 0x00038;  // TX poll 命令（读回 pending 位，r8169_main.c:2715）
inline constexpr uint32_t IntrMask = 0x0003c;   // 中断屏蔽（16 位）
inline constexpr uint32_t IntrStatus = 0x0003e; // 中断状态（16 位，W1C——读不清）
inline constexpr uint32_t TxConfig = 0x00040;   // TX 配置；**XID 芯片识别源**
inline constexpr uint32_t TX_CONFIG_V2 = 0x60b0; // 扩展芯片版本 id（XID2）
inline constexpr uint32_t RxConfig = 0x00044;   // RX 配置（accept 模式 / burst）
inline constexpr uint32_t Cfg9346 = 0x00050;    // 93C46 访问窗口锁（8 位）
inline constexpr uint32_t Config0 = 0x00051;
inline constexpr uint32_t Config1 = 0x00052;
inline constexpr uint32_t Config2 = 0x00053;
inline constexpr uint32_t Config3 = 0x00054;
inline constexpr uint32_t Config4 = 0x00055;
inline constexpr uint32_t Config5 = 0x00056;
inline constexpr uint32_t PHYAR = 0x00060;    // PHY 访问窗口（地址/数据一体；读不触发）
inline constexpr uint32_t PHYstatus = 0x0006c; // PHY 状态（8 位：链路/速率/双工/流控）
inline constexpr uint32_t RxMaxSize = 0x000da; // RX 最大包长（16 位）
inline constexpr uint32_t CPlusCmd = 0x000e0;  // C+ 命令（VLAN/校验和卸载）
inline constexpr uint32_t IntrMitigate = 0x000e2; // 中断抑制（16 位）
inline constexpr uint32_t RxDescAddrLow = 0x000e4;   // RX 描述符环基址低
inline constexpr uint32_t RxDescAddrHigh = 0x000e8;  // RX 描述符环基址高
inline constexpr uint32_t EarlyTxThres = 0x000ec;    // 8169：early TX 阈值（32B 单位，8 位）
inline constexpr uint32_t MaxTxPacketSize = 0x000ec; // 8101/8168：TX 包长上限（128B 单位，8 位）
inline constexpr uint32_t FuncEvent = 0x000f0;      // 功能事件（W32）
inline constexpr uint32_t FuncEventMask = 0x000f4;
inline constexpr uint32_t FuncPresetState = 0x000f8; // 别名 IBCR0（8169 内部总线）
inline constexpr uint32_t IBCR0 = 0x000f8;
inline constexpr uint32_t IBCR2 = 0x000f9;
inline constexpr uint32_t IBIMR0 = 0x000fa;
inline constexpr uint32_t IBISR0 = 0x000fb;
inline constexpr uint32_t FuncForceEvent = 0x000fc;
inline constexpr uint32_t ALDPS_LTR = 0xe0a2;      // 扩展空间：ALDPS/LTR 控制
inline constexpr uint32_t LTR_OBFF_LOCK = 0xe032;  // 扩展空间：OBFF lock
inline constexpr uint32_t LTR_SNOOP = 0xe034;      // 扩展空间：snoop mode

// ── 8168/8101 家族（rtl8168_8101_registers，r8169_main.c:344）─────
inline constexpr uint32_t CSIDR = 0x00064;   // CSI 数据窗口（读不触发）
inline constexpr uint32_t CSIAR = 0x00068;   // CSI 地址窗口（读不触发）
inline constexpr uint32_t PMCH = 0x0006f;    // 电源管理时钟（8 位）
inline constexpr uint32_t EPHYAR = 0x00080;  // EPHY 访问窗口（读不触发）
inline constexpr uint32_t DLLPR = 0x000d0;   // 8168d+：DLL power saving（8 位）
inline constexpr uint32_t DBG_REG = 0x000d1; // 调试（8 位）
inline constexpr uint32_t TWSI = 0x000d2;    // TWI/I2C（8 位）
inline constexpr uint32_t MCU = 0x000d3;     // MCU 状态（8 位，LINK_LIST_RDY 等）
inline constexpr uint32_t EFUSEAR = 0x000dc; // EFUSE 访问窗口（读不触发）
inline constexpr uint32_t MISC_1 = 0x000f2;  // 杂项 1（8 位）

// ── 8168 家族（rtl8168_registers，r8169_main.c:387）───────────────
inline constexpr uint32_t LED_CTRL = 0x00018;
inline constexpr uint32_t LED_FREQ = 0x0001a;
inline constexpr uint32_t EEE_LED = 0x0001b;
inline constexpr uint32_t ERIDR = 0x00070;   // ERI 数据窗口（读不触发）
inline constexpr uint32_t ERIAR = 0x00074;   // ERI 地址窗口（读不触发；写 FLAG 才访问）
inline constexpr uint32_t EPHY_RXER_NUM = 0x0007c;
inline constexpr uint32_t OCPDR = 0x000b0;   // OCP GPHY 访问（读不触发）
inline constexpr uint32_t OCPAR = 0x000b4;
inline constexpr uint32_t GPHY_OCP = 0x000b8;
inline constexpr uint32_t COMBO_LTR_EXTEND = 0x000b6;
inline constexpr uint32_t RDSAR1 = 0x000d0;  // 8168c only：未文档化（与 DLLPR 同偏移）
inline constexpr uint32_t MISC = 0x000f0;    // 8168e only：杂项（与 FuncEvent 同偏移）

// ── 8125 家族（rtl8125_registers，r8169_main.c:431）───────────────
// LpVice 的 8168H 用不到；收进来只为“源 enum 有什么就有什么”。
inline constexpr uint32_t LEDSEL0 = 0x00018;
inline constexpr uint32_t INT_CFG0_8125 = 0x00034;
inline constexpr uint32_t IntrMask_8125 = 0x00038;
inline constexpr uint32_t IntrStatus_8125 = 0x0003c;
inline constexpr uint32_t INT_CFG1_8125 = 0x0007a;
inline constexpr uint32_t LEDSEL2 = 0x00084;
inline constexpr uint32_t LEDSEL1 = 0x00086;
inline constexpr uint32_t TxPoll_8125 = 0x00090;
inline constexpr uint32_t LEDSEL3 = 0x00096;
inline constexpr uint32_t MAC0_BKP = 0x019e0;
inline constexpr uint32_t RSS_CTRL_8125 = 0x04500;
inline constexpr uint32_t EEE_TXIDLE_TIMER_8125 = 0x6048;

// ════════════════════════════════════════════════════════════════
// 与 Linux 源同值的编译期钉死（移植错 = 编译不过）
// ════════════════════════════════════════════════════════════════
static_assert(MAC0 == 0x00000u, "MAC0");
static_assert(MAR0 == 0x00008u, "MAR0");
static_assert(TxDescStartAddrLow == 0x00020u, "TxDescStartAddrLow");
static_assert(ChipCmd == 0x00037u, "ChipCmd");
static_assert(TxPoll == 0x00038u, "TxPoll");
static_assert(IntrMask == 0x0003cu, "IntrMask");
static_assert(IntrStatus == 0x0003eu, "IntrStatus");
static_assert(TxConfig == 0x00040u, "TxConfig");
static_assert(RxConfig == 0x00044u, "RxConfig");
static_assert(Cfg9346 == 0x00050u, "Cfg9346");
static_assert(Config1 == 0x00052u, "Config1");
static_assert(PHYAR == 0x00060u, "PHYAR");
static_assert(CSIDR == 0x00064u, "CSIDR");
static_assert(CSIAR == 0x00068u, "CSIAR");
static_assert(PHYstatus == 0x0006cu, "PHYstatus");
static_assert(ERIDR == 0x00070u, "ERIDR");
static_assert(ERIAR == 0x00074u, "ERIAR");
static_assert(EPHYAR == 0x00080u, "EPHYAR");
static_assert(OCPDR == 0x000b0u, "OCPDR");
static_assert(RxMaxSize == 0x000dau, "RxMaxSize");
static_assert(EFUSEAR == 0x000dcu, "EFUSEAR");
static_assert(CPlusCmd == 0x000e0u, "CPlusCmd");
static_assert(IntrMitigate == 0x000e2u, "IntrMitigate");
static_assert(RxDescAddrLow == 0x000e4u, "RxDescAddrLow");
static_assert(MaxTxPacketSize == 0x000ecu, "MaxTxPacketSize");
static_assert(FuncEvent == 0x000f0u, "FuncEvent");
static_assert(TX_CONFIG_V2 == 0x60b0u, "TX_CONFIG_V2");
static_assert(LTR_OBFF_LOCK == 0xe032u, "LTR_OBFF_LOCK");
static_assert(LTR_SNOOP == 0xe034u, "LTR_SNOOP");
static_assert(ALDPS_LTR == 0xe0a2u, "ALDPS_LTR");

} // namespace regs
} // namespace r8169
