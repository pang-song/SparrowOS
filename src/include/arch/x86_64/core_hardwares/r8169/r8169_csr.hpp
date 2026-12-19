#pragma once
/**
 * r8169_csr.hpp — Realtek RTL8169/8168/8101/8125 BAR0 寄存器偏移（硬件契约）
 *
 * 定位
 * ----
 *   本文件是 r8169_abi 契约家族的一员：**叶子头**，只 include <stdint.h>，
 *   不依赖内核错误码 / 平台抽象 / 驱动实现。init.elf / kernel.elf / panic.elf 以及
 *   将来任何一份 Realtek 千兆驱动都从同一份偏移表取数。
 *
 * 来源（逐条可 grep 对拍）
 * ----------------------
 *   · Linux 7.3.5 `drivers/net/ethernet/realtek/r8169_main.c`
 *     `enum rtl_registers`（L256）/ `rtl8168_8101_registers`（L344）/
 *     `rtl8168_registers`（L387）/ `rtl8125_registers`（L431）；
 *   · Realtek RTL8111B/RTL8168B Registers Datasheet Rev.1.0 §2.1（偏移表）
 *     与 §2.2..§2.21（逐寄存器说明）交叉核对：
 *       DTCCR 0010h、TNPDS 0020h、THPDS 0028h、CR 0037h、TPPoll 0038h、
 *       IMR 003Ch、ISR 003Eh、TCR 0040h、RCR 0044h、9346CR 0050h、
 *       CONFIG0..5 0051h..0056h、PHYAR 0060h、PHYStatus 006Ch、
 *       RMS 00DAh、C+CR 00E0h、RDSAR 00E4h、MTPS 00ECh。
 *
 * 边界
 * ----
 *   · 只放 **BAR0 内字节偏移**，不放位语义（→ r8169_csr_bits.hpp）；
 *   · 偏移是 `BAR0 + offset`，不是绝对物理地址；
 *   · RTL8168 家族的寄存器窗口**不是 BAR0**：`Config1.MEMMAP=0` 时 BAR0 是
 *     256 B I/O 窗口，寄存器在第一个 **内存** BAR。选 BAR 是驱动策略，
 *     但“这组偏移相对寄存器窗口”这一事实属于契约；
 *   · 同一偏移在不同子家族有别名（0xd0 = DLLPR@8168d+ / RDSAR1@8168c，
 *     0xec = EarlyTxThres@8169 / MaxTxPacketSize@8101+，0xf8 =
 *     FuncPresetState / IBCR0，0xf0 = FuncEvent / MISC@8168e）——
 *     两个名字都保留，不做合并：合并会让下一个人无法判断“这颗芯片上该信
 *     哪个名字”；
 *   · `0x60b0` 与 `0xe0xx` 是**扩展空间**寄存器：只有寄存器窗口足够大
 *     （真机 8168H 为 4 KiB，但旧 8168B 更小）时才可访问，越界读由调用侧
 *     先查窗口尺寸；
 *   · 8125 专有偏移随 Linux 收进来保持移植完整，8168H 用不到。
 *
 * 访问宽度提示（写进行尾注释，不放代码）
 * ------------------------------------
 *   · `IntrStatus`(0x3e) 是 **W1C**（写 1 清零），读不清；
 *   · `PHYAR`/`CSIDR`/`CSIAR`/`EPHYAR`/`EFUSEAR`/`ERIDR`/`ERIAR`/
 *     `OCPDR`/`OCPAR`/`GPHY_OCP` 是**间接窗口**：纯读只回读上次窗口状态，
 *     触发访问要写地址寄存器（编码见 r8169_csr_bits.hpp）；
 *   · `FLASH`(0x30)/`ERSR`(0x36) 在 Linux 里只写不读（无读先例）。
 */
#include <stdint.h>

namespace r8169_abi {
namespace regs {

// ════════════════════════════════════════════════════════════════
// 通用寄存器（Linux enum rtl_registers）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t MAC0                   = 0x0000; // IDR0：站址低 4 字节 - RW
inline constexpr uint32_t MAC4                   = 0x0004; // IDR4/IDR5：站址高 2 字节 - RW
inline constexpr uint32_t MAR0                   = 0x0008; // 组播哈希 dword0（MAR0/MAR0+4 两个 dword，只许 32 位访问）- RW
inline constexpr uint32_t CounterAddrLow         = 0x0010; // DTCCR 低 32 位；低 6 位是命令 - RW
inline constexpr uint32_t CounterAddrHigh        = 0x0014; // DTCCR 高 32 位 - RW
inline constexpr uint32_t TxDescStartAddrLow     = 0x0020; // TNPDS 低（256 B 对齐）- RW
inline constexpr uint32_t TxDescStartAddrHigh    = 0x0024; // TNPDS 高 - RW
inline constexpr uint32_t TxHDescStartAddrLow    = 0x0028; // THPDS 低（高优先级环，8169）- RW
inline constexpr uint32_t TxHDescStartAddrHigh   = 0x002c; // THPDS 高 - RW
inline constexpr uint32_t FLASH                   = 0x0030; // Flash 访问（Linux 只写）
inline constexpr uint32_t ERSR                    = 0x0036; // Early Rx status（Linux 只写）
inline constexpr uint32_t ChipCmd                 = 0x0037; // CR：reset / Rx enable / Tx enable - RW(8)
inline constexpr uint32_t TxPoll                  = 0x0038; // TPPoll：队列级门铃 - W(8)，硬件自清
inline constexpr uint32_t IntrMask                = 0x003c; // IMR - RW(16)
inline constexpr uint32_t IntrStatus              = 0x003e; // ISR - RW1C(16)，读不清
inline constexpr uint32_t TxConfig                = 0x0040; // TCR；高 16 位是 **XID 芯片识别源** - RW
inline constexpr uint32_t TX_CONFIG_V2            = 0x60b0; // 扩展空间：XID2 - RO
inline constexpr uint32_t RxConfig                = 0x0044; // RCR：accept 模式 / FIFO / DMA burst - RW
inline constexpr uint32_t Cfg9346                 = 0x0050; // 9346CR：配置寄存器写保护窗口 - RW(8)
inline constexpr uint32_t Config0                 = 0x0051; // CONFIG0 - RW(8)
inline constexpr uint32_t Config1                 = 0x0052; // CONFIG1（MEMMAP/IOMAP/LEDS…）- RW(8)
inline constexpr uint32_t Config2                 = 0x0053; // CONFIG2 - RW(8)
inline constexpr uint32_t Config3                 = 0x0054; // CONFIG3 - RW(8)
inline constexpr uint32_t Config4                 = 0x0055; // CONFIG4 - RW(8)
inline constexpr uint32_t Config5                 = 0x0056; // CONFIG5 - RW(8)
inline constexpr uint32_t PHYAR                   = 0x0060; // PHY 访问窗口（地址+数据一体，读不触发）- RW
inline constexpr uint32_t PHYstatus               = 0x006c; // PHYStatus：链路/速率/双工/流控 - RO(8)
inline constexpr uint32_t RxMaxSize               = 0x00da; // RMS：RX 最大包长 - RW(16)
inline constexpr uint32_t CPlusCmd                = 0x00e0; // C+CR：VLAN/校验和卸载 - RW(16)
inline constexpr uint32_t IntrMitigate            = 0x00e2; // 中断抑制（8168 后续代才有；8168B 此址保留）- RW(16)
inline constexpr uint32_t RxDescAddrLow           = 0x00e4; // RDSAR 低（256 B 对齐）- RW
inline constexpr uint32_t RxDescAddrHigh          = 0x00e8; // RDSAR 高 - RW
inline constexpr uint32_t EarlyTxThres            = 0x00ec; // 8169：early TX 阈值（32 B 单位）- RW(8)
inline constexpr uint32_t MaxTxPacketSize         = 0x00ec; // 8101/8168：MTPS（128 B 单位，6 位）- RW(8)
inline constexpr uint32_t FuncEvent               = 0x00f0; // 功能事件 - W32
inline constexpr uint32_t FuncEventMask           = 0x00f4; // - RW32
inline constexpr uint32_t FuncPresetState         = 0x00f8; // 8169 内部总线状态；别名 IBCR0
inline constexpr uint32_t IBCR0                   = 0x00f8;
inline constexpr uint32_t IBCR2                   = 0x00f9;
inline constexpr uint32_t IBIMR0                  = 0x00fa;
inline constexpr uint32_t IBISR0                  = 0x00fb;
inline constexpr uint32_t FuncForceEvent          = 0x00fc; // - W32
inline constexpr uint32_t ALDPS_LTR               = 0xe0a2; // 扩展空间：ALDPS/LTR 控制
inline constexpr uint32_t LTR_OBFF_LOCK           = 0xe032; // 扩展空间：OBFF lock
inline constexpr uint32_t LTR_SNOOP               = 0xe034; // 扩展空间：snoop mode

// ════════════════════════════════════════════════════════════════
// 8168/8101 家族（Linux enum rtl8168_8101_registers）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t CSIDR                   = 0x0064; // CSI 数据窗口（读不触发）
inline constexpr uint32_t CSIAR                   = 0x0068; // CSI 地址窗口（读不触发）
inline constexpr uint32_t PMCH                    = 0x006f; // 电源管理时钟 - RW(8)
inline constexpr uint32_t EPHYAR                  = 0x0080; // EPHY 访问窗口（读不触发）
inline constexpr uint32_t DLLPR                   = 0x00d0; // 8168d+：DLL power saving - RW(8)
inline constexpr uint32_t DBG_REG                 = 0x00d1; // 调试 - RW(8)
inline constexpr uint32_t TWSI                    = 0x00d2; // TWI/I2C - RW(8)
inline constexpr uint32_t MCU                     = 0x00d3; // MCU 状态（LINK_LIST_RDY 等）- RO(8)
inline constexpr uint32_t EFUSEAR                 = 0x00dc; // EFUSE 访问窗口（读不触发）
inline constexpr uint32_t MISC_1                  = 0x00f2; // 杂项 1 - RW(8)

// ════════════════════════════════════════════════════════════════
// 8168 家族（Linux enum rtl8168_registers）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t LED_CTRL                = 0x0018; // - RW(16)
inline constexpr uint32_t LED_FREQ                = 0x001a; // - RW(16)
inline constexpr uint32_t EEE_LED                 = 0x001b; // - RW(8)
inline constexpr uint32_t ERIDR                   = 0x0070; // ERI 数据窗口（读不触发）
inline constexpr uint32_t ERIAR                   = 0x0074; // ERI 地址窗口（写 FLAG 才访问）
inline constexpr uint32_t EPHY_RXER_NUM           = 0x007c; // - RW
inline constexpr uint32_t OCPDR                   = 0x00b0; // MAC OCP 数据窗口（单次写完成，无 FLAG）
inline constexpr uint32_t OCPAR                   = 0x00b4; // MAC OCP 地址窗口（带 FLAG）
inline constexpr uint32_t GPHY_OCP                = 0x00b8; // GPHY OCP 窗口（地址+数据+FLAG）
inline constexpr uint32_t COMBO_LTR_EXTEND        = 0x00b6; // - RW
inline constexpr uint32_t RDSAR1                  = 0x00d0; // 8168c only：未文档化（与 DLLPR 同偏移）
inline constexpr uint32_t MISC                    = 0x00f0; // 8168e only：杂项（与 FuncEvent 同偏移）

// ════════════════════════════════════════════════════════════════
// 8125 家族（Linux enum rtl8125_registers）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t LEDSEL0                 = 0x0018;
inline constexpr uint32_t INT_CFG0_8125           = 0x0034;
inline constexpr uint32_t IntrMask_8125           = 0x0038;
inline constexpr uint32_t IntrStatus_8125         = 0x003c;
inline constexpr uint32_t INT_CFG1_8125           = 0x007a;
inline constexpr uint32_t LEDSEL2                 = 0x0084;
inline constexpr uint32_t LEDSEL1                 = 0x0086;
inline constexpr uint32_t TxPoll_8125             = 0x0090;
inline constexpr uint32_t LEDSEL3                 = 0x0096;
inline constexpr uint32_t MAC0_BKP                = 0x19e0;
inline constexpr uint32_t RSS_CTRL_8125           = 0x4500;
inline constexpr uint32_t Q_NUM_CTRL_8125         = 0x4800;
inline constexpr uint32_t EEE_TXIDLE_TIMER_8125   = 0x6048;

// ════════════════════════════════════════════════════════════════
// PCI 配置空间（type-0 头；不是 BAR0）
// ════════════════════════════════════════════════════════════════
// 只收驱动定位/使能真正要用的偏移；MSI-X 能力结构属于通用 PCIe，
// 不放这里（它不是 Realtek 专属契约）。
namespace pci_cfg {
inline constexpr uint16_t VENDOR_ID   = 0x00; // RO16
inline constexpr uint16_t DEVICE_ID   = 0x02; // RO16
inline constexpr uint16_t COMMAND     = 0x04; // RW16（MEM/BusMaster/INTx disable）
inline constexpr uint16_t STATUS      = 0x06; // RW1C16（CapList 位 4）
inline constexpr uint16_t REVISION_ID = 0x08; // RO8
inline constexpr uint16_t HEADER_TYPE = 0x0e; // RO8
inline constexpr uint16_t BAR0        = 0x10; // 6 个 BAR，每个 4 B
inline constexpr uint16_t SUBSYS_ID   = 0x2c;
inline constexpr uint16_t CAP_PTR     = 0x34; // RO8（低 2 位保留）
} // namespace pci_cfg

// ════════════════════════════════════════════════════════════════
// PCI Command 位（pci_cfg::COMMAND）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t PCI_COMMAND_IO          = 0x0001;
inline constexpr uint16_t PCI_COMMAND_MEMORY      = 0x0002;
inline constexpr uint16_t PCI_COMMAND_MASTER      = 0x0004;
inline constexpr uint16_t PCI_COMMAND_INTX_DISABLE = 0x0400;

// ════════════════════════════════════════════════════════════════
// 编译期钉死（移植错 = 编译不过）
// ════════════════════════════════════════════════════════════════
static_assert(MAC0 == 0x0000u, "MAC0");
static_assert(MAR0 == 0x0008u, "MAR0");
static_assert(CounterAddrLow == 0x0010u, "DTCCR");
static_assert(TxDescStartAddrLow == 0x0020u, "TNPDS");
static_assert(ChipCmd == 0x0037u, "CR");
static_assert(TxPoll == 0x0038u, "TPPoll");
static_assert(IntrMask == 0x003cu, "IMR");
static_assert(IntrStatus == 0x003eu, "ISR");
static_assert(TxConfig == 0x0040u, "TCR");
static_assert(RxConfig == 0x0044u, "RCR");
static_assert(Cfg9346 == 0x0050u, "9346CR");
static_assert(PHYAR == 0x0060u, "PHYAR");
static_assert(PHYstatus == 0x006cu, "PHYStatus");
static_assert(RxMaxSize == 0x00dau, "RMS");
static_assert(CPlusCmd == 0x00e0u, "C+CR");
static_assert(RxDescAddrLow == 0x00e4u, "RDSAR");
static_assert(MaxTxPacketSize == 0x00ecu, "MTPS");
static_assert(CSIDR == 0x0064u, "CSIDR");
static_assert(CSIAR == 0x0068u, "CSIAR");
static_assert(ERIDR == 0x0070u, "ERIDR");
static_assert(ERIAR == 0x0074u, "ERIAR");
static_assert(EPHYAR == 0x0080u, "EPHYAR");
static_assert(OCPDR == 0x00b0u, "OCPDR");
static_assert(OCPAR == 0x00b4u, "OCPAR");
static_assert(GPHY_OCP == 0x00b8u, "GPHY_OCP");
static_assert(EFUSEAR == 0x00dcu, "EFUSEAR");
static_assert(TX_CONFIG_V2 == 0x60b0u, "TX_CONFIG_V2");
static_assert(ALDPS_LTR == 0xe0a2u, "ALDPS_LTR");
static_assert(LTR_OBFF_LOCK == 0xe032u, "LTR_OBFF_LOCK");
static_assert(LTR_SNOOP == 0xe034u, "LTR_SNOOP");
static_assert(Q_NUM_CTRL_8125 == 0x4800u, "Q_NUM_CTRL_8125");

} // namespace regs
} // namespace r8169_abi
