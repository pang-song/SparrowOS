/**
 * e1000e_probe.cpp — 第一跳：硬件契约探针（init.elf / 实体机）
 *
 * 设计方 2026-11-02 定：第一跳只移植硬件契约（寄存器 + TX/RX 描述符），
 * 然后在 `init_leave_with_log()` 的业务总线上跑一个**只读**探针：
 *   · 找到 I219（PCIe class 02/00, vendor 8086）；
 *   · 映射 BAR0，打印固件留下的寄存器基线；
 *   · 用可判定的现象反验移植头（MAC/AV、链路速率、环对齐、描述符尺寸）。
 *
 * PCIe 访问路径（2026-11-02 设计方纠正）
 * -----------------------------------
 *   设备寄存器（BAR0）是纯 MMIO；PCI 配置空间也走 **ACPI MCFG → ECAM** 的
 *   MMIO 路径（`nvme::scan_pcie_class`），**不用** CF8/CFC 的 legacy I/O 口。
 *   这台机器是 PCIe 机器，CF8/CFC 只是兼容路径，不该成为新代码的默认。
 *
 * 为什么现在不写驱动
 * ------------------
 *   偏移抄错在“读寄存器”阶段只会看到怪值，在 TX 阶段却会变成“网卡没反应”。
 *   先把契约和真机对账，再写队列/DMA；第一跳不写 MAC 寄存器（除 PCI 配置空间
 *   里为读 BAR 临时开关 Memory Space），不启动 RX/TX，不碰中断/DMA。
 *
 * 安全边界
 * --------
 *   · 配置空间只做 BAR0 尺寸探测（`scan_pcie_class` 内：临时禁 MEM/IO/BM →
 *     写全 1 → 恢复），属于 bring-up 语境，与 NVMe 找盘共用同一份实现；
 *   · BAR0 只读：统计寄存器（0x04000..0x04124）是 R/clr，**故意不读**；
 *     ICR 是 R/clr，放在最后读并标注；
 *   · 读完立即 unmap BAR0 与 ECAM，P1 台账不残留。
 *
 * 平台边界
 * --------
 *   本文件暂时只绑 init 世界（P1 UC 映射 + init_printk）。E1 引入驱动核心时，
 *   再把“映射/日志”抽成 e1000e::platform（对照 nvme_platform.h）。
 */
#include "init/core_hardwares/e1000e/e1000e_probe.h"

#include "init/core_hardwares/e1000e/e1000e_defs.h"
#include "init/core_hardwares/e1000e/e1000e_desc.h"
#include "init/core_hardwares/e1000e/e1000e_regs.h"

#include "init/core_hardwares/nvme/nvme_pci_scan.h"   /* ACPI MCFG → ECAM 扫描 */
#include "init/core_hardwares/e1000e/e1000e_init_env.h" /* 共用 init 平台适配器 */
#include "init/init_xsdt.h"                          /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"                         /* mmu_partition */
#include "init/util/printk.h"

namespace R = e1000e::regs;
namespace D = e1000e::defs;

namespace {

// ════════════════════════════════════════════════════════════════
// ECAM 配置空间读取（BAR0 已由 scan_pcie_class 探好，这里只读 identity/Command）
// ════════════════════════════════════════════════════════════════
inline uint8_t cfg_read8(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint8_t*>(cfg + off);
}

inline uint16_t cfg_read16(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(cfg + off);
}

inline uint32_t cfg_read32(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(cfg + off);
}

// 16 位 RMW：有些 ECAM 实现只保证 32 位访问，不直接写 16 位。
void cfg_write16(volatile uint8_t* cfg, uint32_t off, uint16_t value)
{
    const uint32_t aligned = off & ~3u;
    const uint32_t shift   = (off & 2u) * 8u;
    uint32_t v = cfg_read32(cfg, aligned);
    v = (v & ~(0xFFFFu << shift)) | (static_cast<uint32_t>(value) << shift);
    *reinterpret_cast<volatile uint32_t*>(cfg + aligned) = v;
}

// ════════════════════════════════════════════════════════════════
// MMIO 读（BAR0 的 UC 映射）
// ════════════════════════════════════════════════════════════════
inline uint32_t rd32(volatile uint8_t* bar, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(bar + off);
}

const char* speed_name(uint32_t status)
{
    switch (status & D::STATUS_SPEED_MASK) {
        case D::STATUS_SPEED_10:   return "10";
        case D::STATUS_SPEED_100:  return "100";
        case D::STATUS_SPEED_1000: return "1000";
        default:                   return "reserved";
    }
}

// MAC 的 6 个字节：RAL0 = MAC[0..3]，RAH0[15:0] = MAC[4..5]（与 Linux mac.c 同序）。
void mac_from_rars(uint32_t ral, uint32_t rah, uint8_t mac[6])
{
    mac[0] = static_cast<uint8_t>(ral);
    mac[1] = static_cast<uint8_t>(ral >> 8);
    mac[2] = static_cast<uint8_t>(ral >> 16);
    mac[3] = static_cast<uint8_t>(ral >> 24);
    mac[4] = static_cast<uint8_t>(rah);
    mac[5] = static_cast<uint8_t>(rah >> 8);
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

// 2026-11-02 PSLaptop I219-V18 实测（`ip link`：40:c2:ba:4c:cb:64）。
// 只用于日志标注；换机器时 MAC 不同不是“头文件错了”，所以不参与 FAIL。
constexpr uint8_t KNOWN_PSLAPTOP_MAC[6] = { 0x40, 0xC2, 0xBA, 0x4C, 0xCB, 0x64 };

bool mac_equals_known(const uint8_t mac[6])
{
    for (uint32_t i = 0; i < 6; ++i) {
        if (mac[i] != KNOWN_PSLAPTOP_MAC[i]) return false;
    }
    return true;
}

} // namespace

bool e1000e_probe(mmu_partition& mmio)
{
    init_printk("e1000e: probe: begin (contract headers: regs/defs/desc)");

    // ── 0. 先证明编译期契约真的生效 ──
    init_printk("e1000e: desc sizeof: tx=%u rx_ext=%u rx_ps=%u ctx=%u data=%u "
                "(static_assert locked)",
                static_cast<unsigned>(sizeof(e1000e::desc::tx_desc)),
                static_cast<unsigned>(sizeof(e1000e::desc::rx_desc_extended)),
                static_cast<unsigned>(sizeof(e1000e::desc::rx_desc_packet_split)),
                static_cast<unsigned>(sizeof(e1000e::desc::context_desc)),
                static_cast<unsigned>(sizeof(e1000e::desc::data_desc)));

    // ── 1. 走 ACPI MCFG → ECAM 找 Intel Ethernet ──
    e1000e::init_platform host(mmio);
    nvme::scan_result scan{};
    const nvme::pci_scan_filter filter = {
        0x02,        // base class: Network controller
        0x00,        // sub class: Ethernet
        0x8086,      // vendor: Intel（只要 Intel 的 02/00）
        0x20000,     // BAR0 探测失败兜底：I219 的 128 KiB
        "PCIe",      // 日志 tag（适配器再加 e1000e: 前缀）
        false,       // I219 寄存器就在 BAR0；探测失败 = 这颗网卡不能用
    };

    if (!nvme::scan_pcie_class(host, g_init_xsdt_pbase, filter, &scan)) {
        init_printk("e1000e: probe: no Intel Ethernet (class 02/00) on PCIe/ECAM");
        nvme::release_ecam(host, &scan);
        return false;
    }

    nvme::pci_device_info& dev = scan.devices[0];
    volatile uint8_t* cfg = dev.config;

    const uint16_t vendor   = cfg_read16(cfg, 0x00);
    const uint16_t device   = cfg_read16(cfg, 0x02);
    const uint16_t cmd      = cfg_read16(cfg, 0x04);
    const uint16_t status   = cfg_read16(cfg, 0x06);
    const uint8_t  revision = cfg_read8(cfg, 0x08);
    const uint32_t class_rev = cfg_read32(cfg, 0x08);
    const uint16_t subsys_v = cfg_read16(cfg, 0x2C);
    const uint16_t subsys_d = cfg_read16(cfg, 0x2E);

    init_printk("e1000e: pci %02x:%02x.%u id=%04x:%04x rev=%02x class=%02x%02x "
                "cmd=0x%04x status=0x%04x subsys=%04x:%04x",
                static_cast<unsigned>(dev.location.bus),
                static_cast<unsigned>(dev.location.device),
                static_cast<unsigned>(dev.location.function),
                static_cast<unsigned>(vendor), static_cast<unsigned>(device),
                static_cast<unsigned>(revision),
                static_cast<unsigned>((class_rev >> 24) & 0xFFu),
                static_cast<unsigned>((class_rev >> 16) & 0xFFu),
                static_cast<unsigned>(cmd), static_cast<unsigned>(status),
                static_cast<unsigned>(subsys_v), static_cast<unsigned>(subsys_d));

    if (device == e1000e::dev_id::E1000_DEV_ID_PCH_MTP_I219_V18) {
        init_printk("e1000e: device id matches dev_id::E1000_DEV_ID_PCH_MTP_I219_V18 (0x550b)");
    } else {
        init_printk("e1000e: device id 0x%04x is not the recorded I219-V18; "
                    "continuing with class-based contract probe",
                    static_cast<unsigned>(device));
    }

    init_printk("e1000e: BAR0 pa=0x%lx bytes=0x%lx (ECAM probe)",
                static_cast<unsigned long>(dev.bar0_pa),
                static_cast<unsigned long>(dev.bar0_bytes));

    // ── 2. 映射 BAR0（scan 已探好 PA/尺寸；这里只做 UC 映射）──
    const bool need_mse = (cmd & 0x0002u) == 0;
    if (need_mse) {
        cfg_write16(cfg, 0x04, static_cast<uint16_t>(cmd | 0x0002u));
    }

    uint64_t bar_map_base = 0;
    auto* bar_va = reinterpret_cast<volatile uint8_t*>(
        uintptr_t(host.map_region(dev.bar0_pa, dev.bar0_bytes, &bar_map_base)));
    if (bar_va == nullptr) {
        if (need_mse) cfg_write16(cfg, 0x04, cmd);
        nvme::release_ecam(host, &scan);
        init_printk("e1000e: probe: map BAR0 0x%lx failed",
                    static_cast<unsigned long>(dev.bar0_pa));
        return false;
    }

    // ── 3. 基线 dump（固件留下的值，不是硅片复位值）──
    init_printk("e1000e: baseline: firmware-left register values "
                "(not silicon reset defaults)");

    struct reg_entry {
        const char* name;
        uint32_t    off;
    };
    constexpr reg_entry kDump[] = {
        { "CTRL",     R::CTRL     },
        { "STATUS",   R::STATUS   },
        { "CTRL_EXT", R::CTRL_EXT },
        { "EECD",     R::EECD     },
        { "EERD",     R::EERD     },
        { "MDIC",     R::MDIC     },
        { "RCTL",     R::RCTL     },
        { "TCTL",     R::TCTL     },
        { "TIPG",     R::TIPG     },
        { "PBA",      R::PBA      },
        { "PBS",      R::PBS      },
        { "RDBAL0",   R::RDBAL(0) },
        { "RDBAH0",   R::RDBAH(0) },
        { "RDLEN0",   R::RDLEN(0) },
        { "RDH0",     R::RDH(0)   },
        { "RDT0",     R::RDT(0)   },
        { "RXDCTL0",  R::RXDCTL(0)},
        { "TDBAL0",   R::TDBAL(0) },
        { "TDBAH0",   R::TDBAH(0) },
        { "TDLEN0",   R::TDLEN(0) },
        { "TDH0",     R::TDH(0)   },
        { "TDT0",     R::TDT(0)   },
        { "TXDCTL0",  R::TXDCTL(0)},
        { "RAL0",     R::RAL(0)   },
        { "RAH0",     R::RAH(0)   },
        { "MTA0",     R::MTA      },
        { "VFTA0",    R::VFTA     },
        { "RXCSUM",   R::RXCSUM   },
        { "RFCTL",    R::RFCTL    },
        { "GCR",      R::GCR      },
        { "FWSM",     R::FWSM     },
        { "SWSM",     R::SWSM     },
        { "IMS",      R::IMS      },
    };

    uint32_t regs[sizeof(kDump) / sizeof(kDump[0])];
    for (uint32_t i = 0; i < sizeof(kDump) / sizeof(kDump[0]); ++i) {
        regs[i] = rd32(bar_va, kDump[i].off);
        init_printk("e1000e:   BAR0+0x%05x %-8s = 0x%08x",
                    static_cast<unsigned>(kDump[i].off), kDump[i].name,
                    static_cast<unsigned>(regs[i]));
    }

    // ICR 是 R/clr：放在最后读，读到就清掉挂起位（本探针不依赖它）。
    const uint32_t icr = rd32(bar_va, R::ICR);
    init_printk("e1000e:   BAR0+0x%05x %-8s = 0x%08x  (R/clr, read last)",
                static_cast<unsigned>(R::ICR), "ICR",
                static_cast<unsigned>(icr));

    // ── 4. 解码：把关键位翻译成人能读的句子 ──
    const uint32_t ctrl   = regs[0];
    const uint32_t st     = regs[1];
    const uint32_t eecd   = regs[3];
    const uint32_t rctl   = regs[6];
    const uint32_t tctl   = regs[7];
    const uint32_t tipg   = regs[8];
    const uint32_t pba    = regs[9];
    const uint32_t rdbal  = regs[11];
    const uint32_t rdbah  = regs[12];
    const uint32_t rdlen  = regs[13];
    const uint32_t tdbal  = regs[17];
    const uint32_t tdbah  = regs[18];
    const uint32_t tdlen  = regs[19];
    const uint32_t ral    = regs[23];
    const uint32_t rah    = regs[24];

    init_printk("e1000e: decode STATUS: lu=%u fd=%u speed=%s txoff=%u "
                "lan_init_done=%u phyra=%u gio_master=%u pcim_state=%u",
                (st & D::STATUS_LU) ? 1u : 0u,
                (st & D::STATUS_FD) ? 1u : 0u,
                speed_name(st),
                (st & D::STATUS_TXOFF) ? 1u : 0u,
                (st & D::STATUS_LAN_INIT_DONE) ? 1u : 0u,
                (st & D::STATUS_PHYRA) ? 1u : 0u,
                (st & D::STATUS_GIO_MASTER_ENABLE) ? 1u : 0u,
                (st & D::STATUS_PCIM_STATE) ? 1u : 0u);

    init_printk("e1000e: decode CTRL: rst=%u phy_rst=%u slu=%u asde=%u "
                "frcspd=%u frcdpx=%u rfce=%u tfce=%u vme=%u",
                (ctrl & D::CTRL_RST) ? 1u : 0u,
                (ctrl & D::CTRL_PHY_RST) ? 1u : 0u,
                (ctrl & D::CTRL_SLU) ? 1u : 0u,
                (ctrl & D::CTRL_ASDE) ? 1u : 0u,
                (ctrl & D::CTRL_FRCSPD) ? 1u : 0u,
                (ctrl & D::CTRL_FRCDPX) ? 1u : 0u,
                (ctrl & D::CTRL_RFCE) ? 1u : 0u,
                (ctrl & D::CTRL_TFCE) ? 1u : 0u,
                (ctrl & D::CTRL_VME) ? 1u : 0u);

    init_printk("e1000e: decode RCTL: en=%u bam=%u upe=%u mpe=%u lpe=%u "
                "secrc=%u bsex=%u vfe=%u dpf=%u pmcf=%u mo=0x%x bsize=0x%x",
                (rctl & D::RCTL_EN) ? 1u : 0u,
                (rctl & D::RCTL_BAM) ? 1u : 0u,
                (rctl & D::RCTL_UPE) ? 1u : 0u,
                (rctl & D::RCTL_MPE) ? 1u : 0u,
                (rctl & D::RCTL_LPE) ? 1u : 0u,
                (rctl & D::RCTL_SECRC) ? 1u : 0u,
                (rctl & D::RCTL_BSEX) ? 1u : 0u,
                (rctl & D::RCTL_VFE) ? 1u : 0u,
                (rctl & D::RCTL_DPF) ? 1u : 0u,
                (rctl & D::RCTL_PMCF) ? 1u : 0u,
                static_cast<unsigned>((rctl >> D::RCTL_MO_SHIFT) & 0x3u),
                static_cast<unsigned>((rctl >> 16) & 0x3u));

    init_printk("e1000e: decode TCTL: en=%u psp=%u rtlc=%u mulr=%u ct=%u cold=%u",
                (tctl & D::TCTL_EN) ? 1u : 0u,
                (tctl & D::TCTL_PSP) ? 1u : 0u,
                (tctl & D::TCTL_RTLC) ? 1u : 0u,
                (tctl & D::TCTL_MULR) ? 1u : 0u,
                static_cast<unsigned>((tctl & D::TCTL_CT) >> 4),
                static_cast<unsigned>((tctl & D::TCTL_COLD) >> 12));

    init_printk("e1000e: decode TIPG: ipgt=%u ipgr1=%u ipgr2=%u (raw=0x%08x)",
                static_cast<unsigned>(tipg & D::TIPG_IPGT_MASK),
                static_cast<unsigned>((tipg >> D::TIPG_IPGR1_SHIFT) & 0x3FFu),
                static_cast<unsigned>((tipg >> D::TIPG_IPGR2_SHIFT) & 0x3FFu),
                static_cast<unsigned>(tipg));

    init_printk("e1000e: decode PBA=0x%08x (rxa=0x%04x txa=0x%04x) PBS=0x%08x",
                static_cast<unsigned>(pba),
                static_cast<unsigned>(pba & 0xFFFFu),
                static_cast<unsigned>((pba >> 16) & 0xFFFFu),
                static_cast<unsigned>(regs[10]));

    const uint64_t rdba = static_cast<uint64_t>(rdbal) |
                          (static_cast<uint64_t>(rdbah) << 32);
    const uint64_t tdba = static_cast<uint64_t>(tdbal) |
                          (static_cast<uint64_t>(tdbah) << 32);
    init_printk("e1000e: rings: RX base=0x%lx len=0x%x (%u entries of 16B) "
                "head=%u tail=%u | TX base=0x%lx len=0x%x (%u entries) "
                "head=%u tail=%u",
                static_cast<unsigned long>(rdba), static_cast<unsigned>(rdlen),
                static_cast<unsigned>(rdlen / 16u),
                static_cast<unsigned>(regs[14]), static_cast<unsigned>(regs[15]),
                static_cast<unsigned long>(tdba), static_cast<unsigned>(tdlen),
                static_cast<unsigned>(tdlen / 16u),
                static_cast<unsigned>(regs[20]), static_cast<unsigned>(regs[21]));

    uint8_t mac[6];
    mac_from_rars(ral, rah, mac);
    init_printk("e1000e: decode RAH0/RAL0: av=%u asel=0x%x mac=%02x:%02x:%02x:%02x:%02x:%02x",
                (rah & 0x80000000u) ? 1u : 0u,
                static_cast<unsigned>((rah >> 16) & 0x3u),
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    init_printk("e1000e: decode EECD: pres=%u auto_rd=%u size_ex=0x%x "
                "(nvm presence is board-specific, INFO only)",
                (eecd & D::EECD_PRES) ? 1u : 0u,
                (eecd & D::EECD_AUTO_RD) ? 1u : 0u,
                static_cast<unsigned>((eecd & D::EECD_SIZE_EX_MASK) >>
                                      D::EECD_SIZE_EX_SHIFT));

    // ── 5. 契约自检：只做“与具体板子无关”的判定 ──
    uint32_t n_pass = 0, n_fail = 0, n_skip = 0;

    auto verdict = [&](const char* what, int result, const char* detail) {
        // result: 1 = PASS, 0 = FAIL, -1 = SKIP
        if (result > 0) {
            ++n_pass;
            init_printk("e1000e: check %-28s PASS  %s", what, detail);
        } else if (result == 0) {
            ++n_fail;
            init_printk("e1000e: check %-28s FAIL  %s", what, detail);
        } else {
            ++n_skip;
            init_printk("e1000e: check %-28s SKIP  %s", what, detail);
        }
    };

    // 5.1 MAC 过滤器：AV=1 且是合法单播（广播/组播/全 0 都不算“本机 MAC”）
    const bool av = (rah & 0x80000000u) != 0;
    const bool mac_ok = av && mac_is_valid_unicast(mac);
    verdict("RAH0.AV + unicast MAC", mac_ok ? 1 : 0,
            av ? (mac_is_valid_unicast(mac) ? "AV=1, MAC is a valid unicast"
                                            : "AV=1 but MAC is not a valid unicast")
               : "AV=0: RAR0 not loaded (flashless part or UEFI did not program it)");

    if (mac_ok) {
        if (mac_equals_known(mac)) {
            init_printk("e1000e: MAC matches recorded PSLaptop MAC 40:c2:ba:4c:cb:64");
        } else {
            init_printk("e1000e: MAC differs from recorded PSLaptop MAC "
                        "40:c2:ba:4c:cb:64 (expected on another board)");
        }
    }

    // 5.2 MAC 不在复位中：CTRL.RST/PHY_RST 清掉后寄存器基线才可信
    const bool not_reset = (ctrl & (D::CTRL_RST | D::CTRL_PHY_RST)) == 0;
    verdict("CTRL reset bits clear", not_reset ? 1 : 0,
            not_reset ? "RST=0, PHY_RST=0" : "MAC/PHY reset still asserted");

    // 5.3 链路状态与速度自洽（不要求一定 link up：没插线时 SKIP）
    const uint32_t spd = st & D::STATUS_SPEED_MASK;
    if ((st & D::STATUS_LU) == 0) {
        verdict("STATUS link/speed", -1, "LU=0 (no link): speed not meaningful");
    } else if (spd == 0xC0u) {
        verdict("STATUS link/speed", 0, "LU=1 but speed field is reserved");
    } else {
        char detail[64];
        const char* sp = speed_name(st);
        uint32_t n = 0;
        const char* prefix = "LU=1 speed=";
        while (prefix[n] != '\0') { detail[n] = prefix[n]; ++n; }
        for (uint32_t i = 0; sp[i] != '\0' && n < sizeof(detail) - 1u; ++i) {
            detail[n++] = sp[i];
        }
        const char* suffix = ((st & D::STATUS_FD) ? " full-duplex" : " half-duplex");
        for (uint32_t i = 0; suffix[i] != '\0' && n < sizeof(detail) - 1u; ++i) {
            detail[n++] = suffix[i];
        }
        detail[n] = '\0';
        verdict("STATUS link/speed", 1, detail);
    }

    // 5.4 环对齐：如果 UEFI 留了环，base 至少 16B 对齐、len 必须是 128B 的倍数。
    //     这是保守 sanity check；e1000e 驱动自己分配时把 ring size ALIGN 到 4KB，
    //     并用 dma_alloc_coherent 拿页对齐基址（见 netdev.c setup_*_resources）。
    const bool rx_ring = (rdlen != 0);
    const bool tx_ring = (tdlen != 0);
    if (!rx_ring && !tx_ring) {
        verdict("ring alignment", -1, "RDLEN=0 and TDLEN=0 (no firmware ring)");
    } else {
        const bool rx_ok = !rx_ring ||
            ((rdba & (e1000e::desc::DESC_ALIGN - 1u)) == 0 &&
             (rdlen & (e1000e::desc::RING_LEN_ALIGN - 1u)) == 0);
        const bool tx_ok = !tx_ring ||
            ((tdba & (e1000e::desc::DESC_ALIGN - 1u)) == 0 &&
             (tdlen & (e1000e::desc::RING_LEN_ALIGN - 1u)) == 0);
        verdict("ring alignment", (rx_ok && tx_ok) ? 1 : 0,
                (rx_ok && tx_ok)
                    ? "base 16B aligned, len multiple of 128B "
                      "(e1000e driver allocs 4K)"
                    : "base/len violates descriptor-ring alignment");
    }

    // ── 6. 收尾：解除 BAR0/ECAM 映射、恢复 Command ──
    host.unmap_region(bar_map_base);
    if (need_mse) {
        cfg_write16(cfg, 0x04, cmd);
    }
    nvme::release_ecam(host, &scan);

    init_printk("e1000e: probe: verdict %s (%u pass / %u fail / %u skip)",
                (n_fail == 0) ? "PASS" : "FAIL",
                static_cast<unsigned>(n_pass),
                static_cast<unsigned>(n_fail),
                static_cast<unsigned>(n_skip));

    return n_fail == 0;
}
