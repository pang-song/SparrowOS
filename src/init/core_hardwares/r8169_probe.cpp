/**
 * r8169_probe.cpp — 第一跳：硬件契约探针（init.elf / RTL8168 家族）
 *
 * 设计方 2026-11-04 定：以实机的 Realtek RTL8168H 为起点征服网络栈，
 * 第一轮**只探测实体机上的寄存器版面**，全部沉淀进 ring_log（sink 落成
 * init_log_<salt>.txt）。结构照 e1000e_probe.cpp（同一条业务总线、同一套
 * verdict 手法），移植源是 Linux 7.2.10 `drivers/net/ethernet/realtek/
 * r8169_main.c`。
 *
 * PCIe 访问路径（沿用 e1000e 的 2026-11-02 结论）
 * ----------------------------------------------
 *   设备寄存器是纯 MMIO；PCI 配置空间走 **ACPI MCFG → ECAM** 的 MMIO 路径
 *   （`nvme::scan_pcie_class`），不用 CF8/CFC legacy I/O 口。
 *
 *   ⚠️ **寄存器窗口 ≠ BAR0**（2026-11-04 实机教训）：RTL8168H 的
 *   BAR0 是 256B **I/O 窗口**（`lo=0x00003001`），寄存器在第一个**内存
 *   BAR**（本机是 BAR2，4 KiB）。选窗语义与 BAR 枚举已抽到
 *   `r8169_locate.cpp`（第二跳的复位实验/TX 共用同一份，不再各抄一遍），
 *   本文件只负责「打印版面 + 对账契约」。
 *
 * 为什么现在不写驱动
 * ------------------
 *   偏移抄错在“读寄存器”阶段只会看到怪值，在 TX 阶段却会变成“网卡没反应”。
 *   先把契约和真机对账（XID→芯片表、MAC、复位位、BAR 尺寸），第二跳再写
 *   纯轮询驱动的队列/DMA。
 *
 * 安全边界（第一跳 = 只读）
 * ------------------------
 *   · 配置空间只做 BAR 尺寸探测（`r8169::locate`：临时禁 MEM/IO/BM →
 *     每个 BAR 写全 1 读 mask → 写回原值 → 恢复 Command）；
 *   · 寄存器窗口只读。IntrStatus 是 W1C（写 1 清零），读不清，无副作用；
 *   · EPHYAR/CSIAR/EFUSEAR/OCPAR/PHYAR/ERIAR 只回读窗口地址寄存器本身，
 *     **不写 FLAG、不发起任何间接访问**（第一跳的硬规矩）；
 *   · 读完立即 unmap 窗口与 ECAM，P1 台账不残留；
 *   · 唯一的写：为读窗口临时打开 PCI Command.Memory Space（need_mse 时），
 *     返回前恢复原值（`r8169::open_window` / `close_window`）。
 *
 * 平台边界
 * --------
 *   本文件只绑 init 世界（r8169::init_platform = scan 面 + init_printk）。
 */
#include "init/core_hardwares/r8169/r8169_probe.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"  /* 共用 init 平台适配器 */
#include "init/core_hardwares/r8169/r8169_locate.h"    /* 定位 + BAR 版面 + 开窗 */
#include "init/init_xsdt.h"                           /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"                          /* mmu_partition */
#include "init/util/printk.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

// ════════════════════════════════════════════════════════════════
// 窗口读（8/16/32 按寄存器自然宽度；PCIe memory BAR 全宽度合法）
// ════════════════════════════════════════════════════════════════
inline uint8_t rd8(volatile uint8_t* bar, uint32_t off)
{
    return *reinterpret_cast<volatile uint8_t*>(bar + off);
}

inline uint16_t rd16(volatile uint8_t* bar, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(bar + off);
}

inline uint32_t rd32(volatile uint8_t* bar, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(bar + off);
}

// PHYstatus(0x6c) 的速率字段 → 人话（1000 优先于 100 优先于 10）。
const char* phy_speed_name(uint8_t ps)
{
    if (ps & D::_1000bpsF) return "1000";
    if (ps & D::_100bps)   return "100";
    if (ps & D::_10bps)    return "10";
    return "none";
}

// MAC 的 6 个字节：MAC0 = MAC[0..3]，MAC4 低 16 位 = MAC[4..5]
// （与 Linux rtl_read_mac_from_reg(tp, mac, MAC0) 同序）。
void mac_from_regs(uint32_t mac0, uint32_t mac4, uint8_t mac[6])
{
    mac[0] = static_cast<uint8_t>(mac0);
    mac[1] = static_cast<uint8_t>(mac0 >> 8);
    mac[2] = static_cast<uint8_t>(mac0 >> 16);
    mac[3] = static_cast<uint8_t>(mac0 >> 24);
    mac[4] = static_cast<uint8_t>(mac4);
    mac[5] = static_cast<uint8_t>(mac4 >> 8);
}

bool mac_is_valid_unicast(const uint8_t mac[6])
{
    bool all_zero = true;
    bool all_ff   = true;
    for (uint32_t i = 0; i < 6; ++i) {
        if (mac[i] != 0x00) all_zero = false;
        if (mac[i] != 0xFF) all_ff   = false;
    }
    if (all_zero || all_ff) return false;
    if ((mac[0] & 0x01u) != 0) return false;   // 组播/广播位
    return true;
}

// 注意：**不内嵌任何具体机器的 MAC**（仓库分工，见 CONSTITUTION §7.8）。
// 探针只判“是不是合法单播”，具体站址由调用方的实验记录去比对。
} // namespace

bool r8169_probe(mmu_partition& mmio)
{
    init_printk("r8169: probe: begin (contract headers: regs/defs; "
                "chip table entries=%u)",
                static_cast<unsigned>(D::CHIP_INFOS_COUNT));

    // ── 1. 走 ACPI MCFG → ECAM 找 Realtek Ethernet，并枚举 BAR ──
    r8169::init_platform host(mmio);
    r8169::device d{};
    if (!r8169::locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: probe: no Realtek Ethernet (class 02/00) on PCIe/ECAM");
        return false;
    }

    volatile uint8_t* cfg = d.config;
    const uint16_t vendor   = d.vendor;
    const uint16_t device   = d.device_id;
    const uint16_t cmd      = d.cmd;
    const uint16_t status   = d.status;
    const uint8_t  revision = d.revision;
    const uint16_t subsys_v = d.subsys_vendor;
    const uint16_t subsys_d = d.subsys_device;

    init_printk("r8169: pci %02x:%02x.%u id=%04x:%04x rev=%02x class=%02x%02x "
                "cmd=0x%04x status=0x%04x subsys=%04x:%04x",
                static_cast<unsigned>(d.bus),
                static_cast<unsigned>(d.dev),
                static_cast<unsigned>(d.fn),
                static_cast<unsigned>(vendor), static_cast<unsigned>(device),
                static_cast<unsigned>(revision),
                static_cast<unsigned>(d.class_base),
                static_cast<unsigned>(d.class_sub),
                static_cast<unsigned>(cmd), static_cast<unsigned>(status),
                static_cast<unsigned>(subsys_v), static_cast<unsigned>(subsys_d));

    // device id 只做记录，不参与 verdict（换一块 Realtek 不等于头文件错，
    // 与 e1000e 探针的 class-based 立场一致）。
    if (device == 0x8168) {
        init_printk("r8169: device id 0x8168 (RTL8168 family; the 8168H/8111H "
                    "member is the bring-up target)");
    } else if (D::is_claimed_realtek_device(device)) {
        init_printk("r8169: device id 0x%04x is claimed by Linux r8169 but is "
                    "not 0x8168; continuing with class-based contract probe",
                    static_cast<unsigned>(device));
    } else {
        init_printk("r8169: device id 0x%04x is NOT in the Linux r8169 pci "
                    "table; continuing with class-based contract probe",
                    static_cast<unsigned>(device));
    }

    // ── 2. BAR 版面（由 r8169::locate 枚举；这里只打印）──
    //      第一轮只认 BAR0 → 在实机上被 I/O BAR 挡下，扫空。
    //      真机版面：BAR0=I/O 256B、BAR2=MEM 4KiB（寄存器窗口）、BAR4=MEM 16KiB。
    //      选法照抄 Linux：`ffs(pci_select_bars(MEM)) - 1`。
    init_printk("r8169: BAR table (%u memory BAR(s), %u word(s) read):",
                static_cast<unsigned>(d.mem_bars), 6u);
    for (uint32_t i = 0; i < 6; ++i) {
        const r8169::bar_desc& b = d.bars[i];
        if (b.upper_half) {
            init_printk("r8169:   BAR%u  <upper 32 bits of BAR%u>      = 0x%08x",
                        static_cast<unsigned>(i),
                        static_cast<unsigned>(i - 1u),
                        static_cast<unsigned>(b.raw_lo));
            continue;
        }
        const char* kind = b.is_io ? "I/O  " : (b.is_64 ? "MEM64" : "MEM32");
        if (!b.assigned) {
            init_printk("r8169:   BAR%u  %s <unassigned>", static_cast<unsigned>(i), kind);
        } else if (b.bytes == 0) {
            init_printk("r8169:   BAR%u  %s pa=0x%lx bytes=<not sized: "
                        "all-ones mask=0x%08x:%08x>",
                        static_cast<unsigned>(i), kind,
                        static_cast<unsigned long>(b.pa),
                        static_cast<unsigned>(b.raw_mask_lo),
                        static_cast<unsigned>(b.raw_mask_hi));
        } else {
            init_printk("r8169:   BAR%u  %s pa=0x%lx bytes=0x%lx%s",
                        static_cast<unsigned>(i), kind,
                        static_cast<unsigned long>(b.pa),
                        static_cast<unsigned long>(b.bytes),
                        (static_cast<int>(i) == d.window_bar) ? "   <-- register window" : "");
        }
    }

    if (!d.has_window()) {
        init_printk("r8169: probe: no usable memory BAR (no MMIO register "
                    "window) — this board is I/O-mapped only; nothing to dump");
        r8169::release_ecam(host, &d);
        init_printk("r8169: probe: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }

    const int      first_mem = d.window_bar;
    const uint64_t win_pa    = d.window_pa;
    const uint64_t win_bytes = d.window_bytes;
    init_printk("r8169: register window = BAR%d pa=0x%lx bytes=0x%lx "
                "(Linux: first memory BAR; BAR0 may be the legacy I/O window)",
                first_mem, static_cast<unsigned long>(win_pa),
                static_cast<unsigned long>(win_bytes));

    // ── 2.1 映射窗口（UC；固件没开 Command.MEM 时由 open_window 临时打开）──
    r8169::window w{};
    if (!r8169::open_window(host, d, &w)) {
        r8169::release_ecam(host, &d);
        init_printk("r8169: probe: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }
    volatile uint8_t* bar_va = w.bar;

    // ── 2.2 设备应答自检：TxConfig 是第一跳身份识别的根，先确认窗口活着 ──
    //      （PCIe 读不到 = 全 0xFFFFFFFF；基本空间都读不到时后面的 dump
    //       毫无意义，直接判 FAIL 收摊。）
    if (win_bytes < 0x44) {
        init_printk("r8169: probe: register window too small (0x%lx < 0x44) to "
                    "read TxConfig — device layout unexpected",
                    static_cast<unsigned long>(win_bytes));
        r8169::close_window(host, d, &w);
        r8169::release_ecam(host, &d);
        init_printk("r8169: probe: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }
    const uint32_t txconfig_alive = rd32(bar_va, R::TxConfig);
    if (txconfig_alive == 0xFFFFFFFFu) {
        init_printk("r8169: probe: TxConfig reads 0xffffffff — device not "
                    "responding on BAR%d (MSE=%u)",
                    first_mem,
                    static_cast<unsigned>((cmd & 0x0002u) ? 1u : 0u));
        r8169::close_window(host, d, &w);
        r8169::release_ecam(host, &d);
        init_printk("r8169: probe: verdict FAIL (0 pass / 1 fail / 0 skip)");
        return false;
    }

    // ── 3. 基线 dump（固件/上一任驱动留下的值，不是硅片复位值）──
    //      每个寄存器按自然宽度读（Linux RTL_R8/R16/R32 的用法为准）；
    //      越出实测窗口尺寸的条目不读、单独打一行——这正是第一轮
    //      “探测实体机寄存器版面”要暴露的事实。
    init_printk("r8169: baseline: firmware/previous-driver register values "
                "(not silicon reset defaults)");

    struct reg_entry {
        const char* name;
        uint32_t    off;
        uint8_t     width;   // 8 / 16 / 32
    };
    constexpr reg_entry kDump[] = {
        { "MAC0",               R::MAC0,               32 },
        { "MAC4",               R::MAC4,               32 },
        { "MAR0",               R::MAR0,               32 },
        { "CounterAddrLow",     R::CounterAddrLow,     32 },
        { "CounterAddrHigh",    R::CounterAddrHigh,    32 },
        { "TxDescStartAddrLow", R::TxDescStartAddrLow, 32 },
        { "TxDescStartAddrHigh",R::TxDescStartAddrHigh,32 },
        { "TxHDescStartAddrLow",R::TxHDescStartAddrLow,32 },
        { "TxHDescStartAddrHigh",R::TxHDescStartAddrHigh,32 },
        { "FLASH",              R::FLASH,              32 },
        { "ERSR",               R::ERSR,                8 },
        { "ChipCmd",            R::ChipCmd,             8 },
        { "TxPoll",             R::TxPoll,              8 },
        { "IntrMask",           R::IntrMask,           16 },
        { "IntrStatus",         R::IntrStatus,         16 },  // W1C：读不清
        { "TxConfig",           R::TxConfig,           32 },  // XID 源
        { "RxConfig",           R::RxConfig,           32 },
        { "Cfg9346",            R::Cfg9346,             8 },
        { "Config0",            R::Config0,             8 },
        { "Config1",            R::Config1,             8 },
        { "Config2",            R::Config2,             8 },
        { "Config3",            R::Config3,             8 },
        { "Config4",            R::Config4,             8 },
        { "Config5",            R::Config5,             8 },
        { "PHYAR",              R::PHYAR,              32 },
        { "CSIDR",              R::CSIDR,              32 },
        { "CSIAR",              R::CSIAR,              32 },
        { "PHYstatus",          R::PHYstatus,           8 },
        { "PMCH",               R::PMCH,                8 },
        { "ERIDR",              R::ERIDR,              32 },
        { "ERIAR",              R::ERIAR,              32 },
        { "EPHYAR",             R::EPHYAR,             32 },
        { "OCPDR",              R::OCPDR,              32 },
        { "OCPAR",              R::OCPAR,              32 },
        { "GPHY_OCP",           R::GPHY_OCP,           32 },
        { "COMBO_LTR_EXTEND",   R::COMBO_LTR_EXTEND,    8 },
        { "DLLPR/RDSAR1",       R::DLLPR,              32 },
        { "DBG_REG",            R::DBG_REG,             8 },
        { "TWSI",               R::TWSI,                8 },
        { "MCU",                R::MCU,                 8 },
        { "RxMaxSize",          R::RxMaxSize,          16 },
        { "EFUSEAR",            R::EFUSEAR,            32 },
        { "CPlusCmd",           R::CPlusCmd,           16 },
        { "IntrMitigate",       R::IntrMitigate,       16 },
        { "RxDescAddrLow",      R::RxDescAddrLow,      32 },
        { "RxDescAddrHigh",     R::RxDescAddrHigh,     32 },
        { "MaxTxPacketSize",    R::MaxTxPacketSize,     8 },
        { "FuncEvent",          R::FuncEvent,          32 },
        { "MISC_1",             R::MISC_1,              8 },
        { "FuncEventMask",      R::FuncEventMask,      32 },
        { "FuncPresetState",    R::FuncPresetState,    32 },
        { "FuncForceEvent",     R::FuncForceEvent,     32 },
        { "TX_CONFIG_V2",       R::TX_CONFIG_V2,       32 },  // 扩展 XID
        { "LTR_OBFF_LOCK",      R::LTR_OBFF_LOCK,      32 },
        { "LTR_SNOOP",          R::LTR_SNOOP,          32 },
        { "ALDPS_LTR",          R::ALDPS_LTR,          32 },
    };
    constexpr uint32_t kDumpN = sizeof(kDump) / sizeof(kDump[0]);

    uint32_t vals[kDumpN];
    for (uint32_t i = 0; i < kDumpN; ++i) vals[i] = 0;

    uint32_t n_out_of_bar = 0;
    for (uint32_t i = 0; i < kDumpN; ++i) {
        const uint32_t bytes = kDump[i].width / 8u;
        if (kDump[i].off + bytes > win_bytes) {
            init_printk("r8169:   BAR%d+0x%05x %-18s = <out of window "
                        "(window=0x%lx) — not read>",
                        first_mem,
                        static_cast<unsigned>(kDump[i].off), kDump[i].name,
                        static_cast<unsigned long>(win_bytes));
            ++n_out_of_bar;
            continue;
        }
        uint32_t v = 0;
        switch (kDump[i].width) {
            case 8:  v = rd8(bar_va, kDump[i].off);  break;
            case 16: v = rd16(bar_va, kDump[i].off); break;
            default: v = rd32(bar_va, kDump[i].off); break;
        }
        vals[i] = v;
        if (kDump[i].width == 8) {
            init_printk("r8169:   BAR%d+0x%05x %-18s = 0x%02x",
                        first_mem,
                        static_cast<unsigned>(kDump[i].off), kDump[i].name,
                        static_cast<unsigned>(v));
        } else if (kDump[i].width == 16) {
            init_printk("r8169:   BAR%d+0x%05x %-18s = 0x%04x",
                        first_mem,
                        static_cast<unsigned>(kDump[i].off), kDump[i].name,
                        static_cast<unsigned>(v));
        } else {
            init_printk("r8169:   BAR%d+0x%05x %-18s = 0x%08x",
                        first_mem,
                        static_cast<unsigned>(kDump[i].off), kDump[i].name,
                        static_cast<unsigned>(v));
        }
    }
    if (n_out_of_bar != 0) {
        init_printk("r8169: baseline: %u register(s) beyond the measured window "
                    "(BAR%d, 0x%lx) — layout fact, not a porting error",
                    static_cast<unsigned>(n_out_of_bar), first_mem,
                    static_cast<unsigned long>(win_bytes));
    }

    // 按偏移取 dump 值（没读到 = 0；调用方自己负责“是否覆盖”的判定）。
    auto val = [&](uint32_t off) -> uint32_t {
        for (uint32_t i = 0; i < kDumpN; ++i) {
            if (kDump[i].off == off) return vals[i];
        }
        return 0u;
    };

    // ── 4. 解码：把关键位翻译成人能读的句子 ──
    const uint32_t txconfig  = val(R::TxConfig);
    const uint32_t rxconfig  = val(R::RxConfig);
    const uint32_t chipcmd   = val(R::ChipCmd);
    const uint32_t phys      = val(R::PHYstatus);
    const uint32_t cfg9346   = val(R::Cfg9346);
    const uint32_t config1   = val(R::Config1);
    const uint32_t cpcmd     = val(R::CPlusCmd);
    const uint32_t intr_st   = val(R::IntrStatus);
    const uint32_t intr_mask = val(R::IntrMask);
    const uint32_t mac0      = val(R::MAC0);
    const uint32_t mac4      = val(R::MAC4);

    // 芯片识别（Linux r8169_main.c:5656..5674 的路径）：
    //   xid = (TxConfig >> 20) & 0xfcf → 主表；命中 VER_EXTENDED 再读
    //   TX_CONFIG_V2(0x60b0) → 扩展表。gmii 由 PCI device id 决定。
    // 注意（Linux enum 的坑）：RTL_GIGA_MAC_VER_EXTENDED 与 RTL_GIGA_MAC_NONE
    // **同值**（VER_LAST = NONE-1，EXTENDED = LAST+1），表尾 catch-all 的
    // version 也等于 EXTENDED 值——所以“进扩展路径”这一步**故意**沿用
    // Linux 的 version 比较（未知主 XID 也会去试 XID2，与源码行为一致）；
    // 但“这是什么芯片”的终态分类只看 name/mask，否则未知芯片会被误标成
    // 扩展芯片（见下面三个终态的注释）。
    const uint32_t xid = D::xid_from_txconfig(txconfig);
    const bool gmii = D::gmii_from_pci_device(device);
    const D::chip_info* chip = D::get_chip_version(xid, gmii);
    uint32_t xid2 = 0;
    const bool ext_covered = (R::TX_CONFIG_V2 + 4) <= win_bytes;
    bool used_extended = false;
    if (chip != nullptr &&
        chip->version == D::RTL_GIGA_MAC_VER_EXTENDED) {
        if (ext_covered) {
            xid2 = val(R::TX_CONFIG_V2);
            const D::chip_info* ext = D::get_extended_chip_version(xid2);
            if (ext != nullptr) {
                chip = ext;
                used_extended = true;
            }
        }
    }

    // 终态分类（decode 与 verdict 共用同一组判据）：
    //   name 非空          → chip_known：已识别（含 !gmii 特例条目）
    //   name 空且 mask != 0 → chip_ext_unresolved：真扩展条目但窗口没盖住
    //                         0x60b0（或扩展表防御性返回空）
    //   name 空且 mask == 0 → 未知芯片（主表/扩展表 catch-all）
    const bool chip_known = (chip != nullptr && chip->name != nullptr);
    const bool chip_ext_unresolved =
        !chip_known && chip != nullptr && chip->mask != 0;

    init_printk("r8169: decode TxConfig: xid=0x%x (raw=0x%08x) gmii=%u "
                "dma_burst=%u",
                static_cast<unsigned>(xid), static_cast<unsigned>(txconfig),
                gmii ? 1u : 0u,
                static_cast<unsigned>((txconfig >> D::TxDMAShift) & 0x7u));

    if (chip_known) {
        init_printk("r8169: decode chip: %s (xid=0x%x%s)",
                    chip->name,
                    static_cast<unsigned>(xid),
                    used_extended ? ", identified via TX_CONFIG_V2 xid2"
                                  : "");
    } else if (chip_ext_unresolved) {
        init_printk("r8169: decode chip: extended XID xid=0x%x but the "
                    "register window does not cover TX_CONFIG_V2(0x60b0) "
                    "— xid2 unavailable",
                    static_cast<unsigned>(xid));
    } else {
        init_printk("r8169: decode chip: UNKNOWN (xid=0x%x xid2=0x%08x, "
                    "table catch-all)",
                    static_cast<unsigned>(xid), static_cast<unsigned>(xid2));
    }

    init_printk("r8169: decode ChipCmd: reset=%u rx_enb=%u tx_enb=%u "
                "stop_req=%u rx_buf_empty=%u",
                (chipcmd & D::CmdReset) ? 1u : 0u,
                (chipcmd & D::CmdRxEnb) ? 1u : 0u,
                (chipcmd & D::CmdTxEnb) ? 1u : 0u,
                (chipcmd & D::StopReq) ? 1u : 0u,
                (chipcmd & D::RxBufEmpty) ? 1u : 0u);

    const bool link_up = (phys & D::LinkStatus) != 0;
    init_printk("r8169: decode PHYstatus: link=%u speed=%s duplex=%s "
                "tx_fc=%u rx_fc=%u tbi=%u (raw=0x%02x)",
                link_up ? 1u : 0u,
                link_up ? phy_speed_name(static_cast<uint8_t>(phys)) : "n/a",
                (phys & D::FullDup) ? "full" : ((phys & D::LinkStatus)
                                                    ? "half" : "n/a"),
                (phys & D::TxFlowCtrl) ? 1u : 0u,
                (phys & D::RxFlowCtrl) ? 1u : 0u,
                (phys & D::TBI_Enable) ? 1u : 0u,
                static_cast<unsigned>(phys));

    init_printk("r8169: decode Cfg9346: raw=0x%02x window=%s "
                "(locked = firmware left the 93C46 window shut)",
                static_cast<unsigned>(cfg9346),
                ((cfg9346 & 0xC0u) == D::Cfg9346_Unlock) ? "UNLOCKED"
                                                          : "locked");

    init_printk("r8169: decode Config1: raw=0x%02x led1=%u led0=%u "
                "speed_down=%u memmap=%u iomap=%u vpd=%u pm=%u",
                static_cast<unsigned>(config1),
                (config1 & D::LEDS1) ? 1u : 0u,
                (config1 & D::LEDS0) ? 1u : 0u,
                (config1 & D::Speed_down) ? 1u : 0u,
                (config1 & D::MEMMAP) ? 1u : 0u,
                (config1 & D::IOMAP) ? 1u : 0u,
                (config1 & D::VPD) ? 1u : 0u,
                (config1 & D::PMEnable) ? 1u : 0u);

    init_printk("r8169: decode RxConfig: accept(ab=%u am=%u ap=%u ae=%u "
                "ar=%u) dma_burst=%u fifo_thresh=%u (raw=0x%08x)",
                (rxconfig & D::AcceptBroadcast) ? 1u : 0u,
                (rxconfig & D::AcceptMulticast) ? 1u : 0u,
                (rxconfig & D::AcceptMyPhys) ? 1u : 0u,
                (rxconfig & D::AcceptAllPhys) ? 1u : 0u,
                (rxconfig & D::AcceptRunt) ? 1u : 0u,
                static_cast<unsigned>((rxconfig >> D::RXCFG_DMA_SHIFT) & 0x7u),
                static_cast<unsigned>((rxconfig >> D::RXCFG_FIFO_SHIFT) & 0x7u),
                static_cast<unsigned>(rxconfig));

    init_printk("r8169: decode CPlusCmd: vlan=%u csum=%u intt=%u "
                "normal=%u (raw=0x%04x)",
                (cpcmd & D::RxVlan) ? 1u : 0u,
                (cpcmd & D::RxChkSum) ? 1u : 0u,
                static_cast<unsigned>(cpcmd & D::INTT_MASK),
                (cpcmd & D::Normal_mode) ? 1u : 0u,
                static_cast<unsigned>(cpcmd));

    const uint64_t tx_ring = static_cast<uint64_t>(val(R::TxDescStartAddrLow)) |
        (static_cast<uint64_t>(val(R::TxDescStartAddrHigh)) << 32);
    const uint64_t rx_ring = static_cast<uint64_t>(val(R::RxDescAddrLow)) |
        (static_cast<uint64_t>(val(R::RxDescAddrHigh)) << 32);
    init_printk("r8169: rings (firmware-left): TX base=0x%lx RX base=0x%lx",
                static_cast<unsigned long>(tx_ring),
                static_cast<unsigned long>(rx_ring));

    uint8_t mac[6];
    mac_from_regs(mac0, mac4, mac);
    init_printk("r8169: decode MAC0/MAC4: mac=%02x:%02x:%02x:%02x:%02x:%02x",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    // IntrStatus 是 W1C（写 1 清零）——读到的挂起位只回显、不清除。
    struct irq_bit { const char* name; uint32_t mask; };
    constexpr irq_bit kIrqBits[] = {
        { "SYSErr", D::SYSErr },         { "PCSTimeout", D::PCSTimeout },
        { "SWInt", D::SWInt },           { "TxDescUnavail", D::TxDescUnavail },
        { "RxFIFOOver", D::RxFIFOOver }, { "LinkChg", D::LinkChg },
        { "RxOverflow", D::RxOverflow }, { "TxErr", D::TxErr },
        { "TxOK", D::TxOK },             { "RxErr", D::RxErr },
        { "RxOK", D::RxOK },
    };
    char irq_set[96];
    uint32_t irq_n = 0;
    irq_set[0] = '\0';
    for (uint32_t i = 0;
         i < sizeof(kIrqBits) / sizeof(kIrqBits[0]); ++i) {
        if ((intr_st & kIrqBits[i].mask) == 0) continue;
        const char* sep = (irq_n == 0) ? "" : ",";
        for (uint32_t j = 0; sep[j] != '\0' && irq_n < sizeof(irq_set) - 1u;
             ++j) {
            irq_set[irq_n++] = sep[j];
        }
        for (uint32_t j = 0;
             kIrqBits[i].name[j] != '\0' && irq_n < sizeof(irq_set) - 1u;
             ++j) {
            irq_set[irq_n++] = kIrqBits[i].name[j];
        }
    }
    irq_set[irq_n] = '\0';
    init_printk("r8169: decode IntrStatus=0x%04x set[%s] IntrMask=0x%04x "
                "(W1C register — read does not clear)",
                static_cast<unsigned>(intr_st),
                (irq_n != 0) ? irq_set : "none",
                static_cast<unsigned>(intr_mask));

    // ── 5. 契约自检：只做“与具体板子无关 / 有据可查”的判定 ──
    uint32_t n_pass = 0, n_fail = 0, n_skip = 0;

    auto verdict = [&](const char* what, int result, const char* detail) {
        // result: 1 = PASS, 0 = FAIL, -1 = SKIP
        if (result > 0) {
            ++n_pass;
            init_printk("r8169: check %-28s PASS  %s", what, detail);
        } else if (result == 0) {
            ++n_fail;
            init_printk("r8169: check %-28s FAIL  %s", what, detail);
        } else {
            ++n_skip;
            init_printk("r8169: check %-28s SKIP  %s", what, detail);
        }
    };

    // 5.1 XID → 芯片表：移植头可信度的核心判据（终态分类见第 4 节注释）
    if (chip_known) {
        char detail[80];
        uint32_t n = 0;
        const char* prefix = "xid=0x";
        while (prefix[n] != '\0') { detail[n] = prefix[n]; ++n; }
        const char* hexd = "0123456789abcdef";
        detail[n++] = hexd[(xid >> 8) & 0xFu];
        detail[n++] = hexd[(xid >> 4) & 0xFu];
        detail[n++] = hexd[xid & 0xFu];
        detail[n++] = ' ';
        for (uint32_t i = 0;
             chip->name[i] != '\0' && n < sizeof(detail) - 1u; ++i) {
            detail[n++] = chip->name[i];
        }
        detail[n] = '\0';
        verdict("XID decodes to known chip", 1, detail);
    } else if (chip_ext_unresolved) {
        verdict("XID decodes to known chip", 0,
                "extended XID but the window does not cover 0x60b0 "
                "(layout fact: window too small)");
    } else {
        char detail[64];
        uint32_t n = 0;
        const char* prefix = "unknown XID 0x";
        while (prefix[n] != '\0') { detail[n] = prefix[n]; ++n; }
        const char* hexd = "0123456789abcdef";
        detail[n++] = hexd[(xid >> 8) & 0xFu];
        detail[n++] = hexd[(xid >> 4) & 0xFu];
        detail[n++] = hexd[xid & 0xFu];
        detail[n] = '\0';
        verdict("XID decodes to known chip", 0, detail);
    }

    // 5.2 MAC0 是合法单播（RTL 无 AV 位，站址就住在 MAC0）
    const bool mac_ok = mac_is_valid_unicast(mac);
    verdict("MAC0 valid unicast", mac_ok ? 1 : 0,
            mac_ok ? "MAC0 is a valid unicast"
                   : "MAC0 is broadcast/multicast/all-zero (not loaded?)");

    // 5.3 不在复位中：ChipCmd.CmdReset 清掉后寄存器基线才可信
    const bool not_reset = (chipcmd & D::CmdReset) == 0;
    verdict("ChipCmd reset clear", not_reset ? 1 : 0,
            not_reset ? "CmdReset=0" : "MAC reset still asserted");

    // 5.4 寄存器窗口必须覆盖基本空间（0x00..0xff：MAC/环/中断/配置/PHYstatus）
    const bool basic_covered = win_bytes >= 0x100;
    verdict("window covers basic space", basic_covered ? 1 : 0,
            basic_covered ? "window >= 0x100"
                          : "window < 0x100 — basic dump incomplete");

    // 5.5 窗口是否覆盖扩展空间（0xe0a6 以内：TX_CONFIG_V2 + LTR 寄存器）。
    //     8168H 用不到这些（Linux 只在主表 XID 落到 EXTENDED 时才读 0x60b0），
    //     所以「窗口只有 4 KiB」是版面事实而不是移植错误 → SKIP。
    const bool ext_full = win_bytes >= (R::ALDPS_LTR + 4);
    if (ext_full) {
        verdict("window covers extended space", 1,
                "window >= 0xe0a6 (TX_CONFIG_V2 + LTR readable)");
    } else if (ext_covered) {
        verdict("window covers extended space", -1,
                "covers TX_CONFIG_V2 (0x60b0) but not 0xe0a2+ "
                "(partial extended layout)");
    } else {
        verdict("window covers extended space", -1,
                "window too small for extended regs — XID2 path unavailable "
                "(expected for 8168H)");
    }

    // 5.6 链路状态与速率自洽（不要求一定 link up：没插线时 SKIP）
    if (!link_up) {
        verdict("PHYstatus link/speed", -1, "link=0 (no link): speed n/a");
    } else {
        const char* sp = phy_speed_name(static_cast<uint8_t>(phys));
        if (sp[0] == 'n') {
            verdict("PHYstatus link/speed", 0,
                    "link=1 but no speed bit set (reserved/invalid)");
        } else {
            char detail[64];
            uint32_t n = 0;
            const char* prefix = "link=1 speed=";
            while (prefix[n] != '\0') { detail[n] = prefix[n]; ++n; }
            for (uint32_t i = 0; sp[i] != '\0' && n < sizeof(detail) - 1u;
                 ++i) {
                detail[n++] = sp[i];
            }
            const char* suffix =
                ((phys & D::FullDup) ? " full-duplex" : " half-duplex");
            for (uint32_t i = 0;
                 suffix[i] != '\0' && n < sizeof(detail) - 1u; ++i) {
                detail[n++] = suffix[i];
            }
            detail[n] = '\0';
            verdict("PHYstatus link/speed", 1, detail);
        }
    }

    // 5.7 固件/上一任驱动留下的环：没有 = 正常（UEFI 不起网）；有 = 打出来，
    //     但对齐契约第二跳才钉（Linux 用 dma_alloc_coherent，天然页对齐，
    //     datasheet 的硬性要求这轮不凭记忆下结论）。
    if (tx_ring == 0 && rx_ring == 0) {
        verdict("firmware-left rings", -1,
                "TX=0 and RX=0 (UEFI did not init the NIC rings)");
    } else {
        verdict("firmware-left rings", -1,
                "non-zero base(s) recorded; alignment contract pinned in "
                "round 2");
    }

    // ── 6. 收尾：解除窗口/ECAM 映射、恢复 Command ──
    r8169::close_window(host, d, &w);
    r8169::release_ecam(host, &d);

    init_printk("r8169: probe: verdict %s (%u pass / %u fail / %u skip)",
                (n_fail == 0) ? "PASS" : "FAIL",
                static_cast<unsigned>(n_pass),
                static_cast<unsigned>(n_fail),
                static_cast<unsigned>(n_skip));

    return n_fail == 0;
}
