/**
 * nvme_pci_scan.cpp — XSDT → MCFG → ECAM → class 过滤 → BAR0 探测
 *
 * 来源：原本长在 `nvme_init_env.cpp` 里（init.elf 专用）。panic.elf 需要同一条
 * 路去摸自己的盘，于是按 kernel_mmu 的先例拆成"平台中立 core + 各自绑平台"：
 * 行为逐条保持原样（同样的日志、同样的探测顺序、同样的失败降级）。
 *
 * 2026-11-02：同一套 MCFG/ECAM 扫描开始服务 e1000e（class 02/00, vendor Intel）。
 * 类码/厂商/BAR0 兜底/日志前缀由 `pci_scan_filter` 传进来；`scan_pcie_nvme`
 * 保持原来的 01/08 口径，行为不变。
 *
 * 参考来源（本文件只抄"做法"，不链 kernel 的运行时对象）：
 *   · DMAR 关闭：src/arch/x86_64/core_hardwares/x86_arch/DMAR.cpp
 *       dmar::driver::command_disable_traslation()
 *       dmar::driver::set_command_disable_iremap()
 *   · PCIe 扫描：src/arch/x86_64/core_hardwares/PCIe/PCIe.cpp (pcie_bus_scan)
 *   · NVMe BAR0 探测：src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp
 *       NVMe_Controller::pre_init() 的 64-bit BAR probe
 *
 * 环境差异（全部关在 scan_platform 后面）：
 *   · init.elf 非恒等窗口：ACPI 表经 PHYACC_VA，MMIO 经 P1 分区 UC 映射；
 *   · panic.elf：ACPI 表经 bbs 物理访问窗（vbase + pa），MMIO 经运行期分区。
 */
#include "init/core_hardwares/nvme/nvme_pci_scan.h"

#include "init/core_hardwares/nvme/nvme_hw_contract.h"

#include "firmware/gSTResloveAPIs.h"   // ACPI_Table_Header / XSDT_Table / *_SIGNATURE
#include "firmware/ACPI_MCFG.h"

namespace nvme {

namespace {

// ── PCI class code ────────────────────────────────────────────────
constexpr uint8_t PCI_CLASS_MASS_STORAGE = 0x01;
constexpr uint8_t PCI_SUBCLASS_NVM       = 0x08;

// 每 bus 的 ECAM 窗口：32 dev × 8 func × 4 KiB
constexpr uint64_t ECAM_BUS_BYTES = 32ull * 8ull * 0x1000ull;

// ── ECAM config 访问 ──────────────────────────────────────────────
uint16_t cfg_read16(const volatile uint8_t* base, uint32_t off)
{
    return mmio_read16(base, off);
}
uint32_t cfg_read32(const volatile uint8_t* base, uint32_t off)
{
    return mmio_read32(base, off);
}
void cfg_write16(volatile uint8_t* base, uint32_t off, uint16_t v)
{
    mmio_write16(base, off, v);
}
void cfg_write32(volatile uint8_t* base, uint32_t off, uint32_t v)
{
    mmio_write32(base, off, v);
}

// ── ACPI 表定位（XSDT 的 PA 由调用方给：init 是 Phase 1a 定格值，
//    panic 是 bbs 交接值；本文件不持有任何全局）────────────────────
const ACPI_Table_Header* find_acpi_table(scan_platform& host, uint64_t xsdt_pa,
                                        uint32_t signature)
{
    if (xsdt_pa == 0) return nullptr;

    const auto* xsdt = reinterpret_cast<const XSDT_Table*>(
        host.ram_va(xsdt_pa));
    if (xsdt == nullptr) return nullptr;
    if (xsdt->Header.Length < sizeof(ACPI_Table_Header)) return nullptr;

    const uint64_t count =
        (xsdt->Header.Length - sizeof(ACPI_Table_Header)) / sizeof(uint64_t);
    for (uint64_t i = 0; i < count; ++i) {
        const auto* h = reinterpret_cast<const ACPI_Table_Header*>(
            host.ram_va(xsdt->Entry[i]));
        if (h == nullptr) continue;
        if (*reinterpret_cast<const uint32_t*>(h->Signature) == signature)
            return h;
    }
    return nullptr;
}

// ── DMAR 子表（只取关闭所需的 DRHD）──────────────────────────────
struct dmar_table {
    ACPI_Table_Header header;
    uint8_t           host_addr_width;
    uint8_t           flags;
    uint8_t           reserved[10];
} __attribute__((packed));

struct dmar_sub_header {
    uint16_t type;
    uint16_t length;
} __attribute__((packed));

struct dmar_drhd {
    uint16_t type;
    uint16_t length;
    uint8_t  flags;
    uint8_t  mmio_size_specify;
    uint16_t segment;
    uint64_t register_base;
} __attribute__((packed));

constexpr uint32_t DMAR_GCMD = 0x18;
constexpr uint32_t DMAR_GSTS = 0x1C;
constexpr uint32_t DMAR_GCMD_TE  = 1u << 31;   // DMA remapping enable
constexpr uint32_t DMAR_GCMD_IRE = 1u << 25;   // interrupt remapping enable
constexpr uint32_t DMAR_GCMD_QIE = 1u << 26;   // queued invalidation enable
constexpr uint32_t DMAR_DISABLE_MASK = DMAR_GCMD_TE | DMAR_GCMD_IRE | DMAR_GCMD_QIE;

// BAR0 探测的诊断面：固件把 64-bit BAR 放到 4GiB 以上时，低 dword 完全可能
// 是 0（例如 OVMF 的 MMIO64 窗口基址天然 4GiB 对齐）。判断"未分配"必须看
// **合成后的 64 位地址**，只看 lo 会把正常的 64-bit BAR 当成没分配而跳过。
struct bar_probe_diag {
    uint16_t cmd;
    uint32_t lo;
    uint32_t hi;
    uint32_t mask_lo;
    uint32_t mask_hi;
    uint64_t size;
};

// 参考 kernel pre_init：先禁 MEM/IO/BM，再探 64-bit BAR0，最后原样恢复。
// fallback_bytes：尺寸探测失败时的兜底（NVMe 16K / I219 128K），只影响映射页数。
bool probe_bar0(volatile uint8_t* cfg, uint64_t* pa_out, uint64_t* bytes_out,
                bar_probe_diag* dg, uint64_t fallback_bytes)
{
    const uint16_t cmd = cfg_read16(cfg, 0x04);
    cfg_write16(cfg, 0x04, static_cast<uint16_t>(cmd & ~0x7u));   // IO/MEM/BM 全停

    const uint32_t lo = cfg_read32(cfg, 0x10);
    const uint32_t hi = cfg_read32(cfg, 0x14);

    if (dg != nullptr) {
        dg->cmd = cmd;
        dg->lo = lo;
        dg->hi = hi;
        dg->mask_lo = 0;
        dg->mask_hi = 0;
        dg->size = 0;
    }

    if ((lo & 0x1u) != 0) {              // I/O BAR：NVMe 不用
        cfg_write16(cfg, 0x04, cmd);
        return false;
    }

    const bool is64 = ((lo >> 1) & 0x3u) == 0x2u;
    const uint64_t pa_before = static_cast<uint64_t>(lo & ~0xFu) |
                               (is64 ? (static_cast<uint64_t>(hi) << 32) : 0ull);
    if (pa_before == 0) {                // 真正未分配（lo/hi 合成后为 0）
        cfg_write16(cfg, 0x04, cmd);
        return false;
    }

    cfg_write32(cfg, 0x10, 0xFFFFFFFFu);
    if (is64) cfg_write32(cfg, 0x14, 0xFFFFFFFFu);

    const uint32_t mask_lo = cfg_read32(cfg, 0x10) & ~0xFu;
    const uint32_t mask_hi = is64 ? cfg_read32(cfg, 0x14) : 0u;

    cfg_write32(cfg, 0x10, lo);
    if (is64) cfg_write32(cfg, 0x14, hi);
    cfg_write16(cfg, 0x04, cmd);

    if (dg != nullptr) {
        dg->mask_lo = mask_lo;
        dg->mask_hi = mask_hi;
    }

    const uint64_t mask = static_cast<uint64_t>(mask_lo) |
                          (static_cast<uint64_t>(mask_hi) << 32);
    uint64_t size = (~mask) + 1ull;

    if (size < 0x1000 || (size & (size - 1ull)) != 0 || size > (1ull << 20)) {
        size = fallback_bytes;           // NVMe 常见 16K；I219 常见 128K
    }

    if (dg != nullptr) dg->size = size;
    *pa_out = pa_before;
    *bytes_out = size;
    return true;
}

} // namespace

// ════════════════════════════════════════════════════════════════
// DMAR
// ════════════════════════════════════════════════════════════════

bool dmar_disable(scan_platform& host, uint64_t xsdt_pa)
{
    const auto* head = reinterpret_cast<const dmar_table*>(
        find_acpi_table(host, xsdt_pa, DMAR_SIGNATURE_UINT32));
    if (head == nullptr) {
        host.log(log_level::info, "DMAR: no ACPI table (IOMMU not described)");
        return true;
    }
    if (head->header.Length < sizeof(dmar_table)) {
        host.log(log_level::warn, "DMAR: table too short (%u)",
                 (unsigned)head->header.Length);
        return false;
    }

    const uint8_t* p   = reinterpret_cast<const uint8_t*>(head) + sizeof(dmar_table);
    const uint8_t* end = reinterpret_cast<const uint8_t*>(head) + head->header.Length;
    uint32_t unit = 0;

    while (p + sizeof(dmar_sub_header) <= end) {
        const auto* sub = reinterpret_cast<const dmar_sub_header*>(p);
        if (sub->length < sizeof(dmar_sub_header) || p + sub->length > end) {
            host.log(log_level::warn, "DMAR: bad sub-table length");
            break;
        }

        if (sub->type == 0 && sub->length >= sizeof(dmar_drhd)) {
            const auto* drhd = reinterpret_cast<const dmar_drhd*>(p);
            const uint64_t bytes = 1ull << (12u + (drhd->mmio_size_specify & 0x0Fu));

            uint64_t map_base = 0;
            volatile uint8_t* regs = reinterpret_cast<volatile uint8_t*>(
                uintptr_t(host.map_region(drhd->register_base, bytes, &map_base)));
            if (regs == nullptr) {
                host.log(log_level::warn,
                         "DMAR unit %u: map regs 0x%lx failed",
                         (unsigned)unit, (unsigned long)drhd->register_base);
            } else {
                const uint32_t gcmd = mmio_read32(regs, DMAR_GCMD);
                mmio_write32(regs, DMAR_GCMD, gcmd & ~DMAR_DISABLE_MASK);

                bool cleared = false;
                for (uint32_t i = 0; i < 1000000u; ++i) {
                    const uint32_t sts = mmio_read32(regs, DMAR_GSTS);
                    if ((sts & DMAR_DISABLE_MASK) == 0) {
                        cleared = true;
                        break;
                    }
                }
                host.log(cleared ? log_level::info : log_level::warn,
                         "DMAR unit %u: regs=0x%lx size=0x%lx TE/IRE/QIE %s",
                         (unsigned)unit, (unsigned long)drhd->register_base,
                         (unsigned long)bytes,
                         cleared ? "cleared" : "still set (timeout)");
                host.unmap_region(map_base);
            }
            ++unit;
        }
        p += sub->length;
    }

    if (unit == 0) {
        host.log(log_level::info, "DMAR: table has no DRHD unit");
    }
    return true;
}

// ════════════════════════════════════════════════════════════════
// MCFG / ECAM / BAR0
// ════════════════════════════════════════════════════════════════

bool scan_pcie_class(scan_platform& host, uint64_t xsdt_pa,
                     const pci_scan_filter& filter, scan_result* out)
{
    if (out == nullptr) return false;
    out->device_count = 0;
    out->ecam_count = 0;

    const char* tag = (filter.tag != nullptr) ? filter.tag : "pci";

    const auto* mcfg = reinterpret_cast<const MCFG_Table*>(
        find_acpi_table(host, xsdt_pa, MCFG_SIGNATURE_UINT32));
    if (mcfg == nullptr) {
        host.log(log_level::error, "MCFG: no ACPI table");
        return false;
    }
    if (mcfg->Header.Length < sizeof(MCFG_Table)) {
        host.log(log_level::error, "MCFG: table too short");
        return false;
    }

    struct mcfg_entry {
        uint64_t base_address;
        uint16_t segment;
        uint8_t  start_bus;
        uint8_t  end_bus;
        uint8_t  reserved[4];
    } __attribute__((packed));

    const auto* entries = reinterpret_cast<const mcfg_entry*>(
        reinterpret_cast<const uint8_t*>(mcfg) + sizeof(MCFG_Table));
    const uint64_t entry_count =
        (mcfg->Header.Length - sizeof(MCFG_Table)) / sizeof(mcfg_entry);

    for (uint64_t e = 0; e < entry_count; ++e) {
        const mcfg_entry& ent = entries[e];
        if (ent.end_bus < ent.start_bus) continue;

        const uint64_t bus_count = static_cast<uint64_t>(ent.end_bus) - ent.start_bus + 1ull;
        const uint64_t bytes = bus_count * ECAM_BUS_BYTES;

        uint64_t map_base = 0;
        volatile uint8_t* ecam = reinterpret_cast<volatile uint8_t*>(
            uintptr_t(host.map_region(ent.base_address, bytes, &map_base)));
        if (ecam == nullptr) {
            host.log(log_level::warn,
                     "MCFG seg=%u bus=%u..%u: map ECAM 0x%lx failed",
                     (unsigned)ent.segment, (unsigned)ent.start_bus,
                     (unsigned)ent.end_bus, (unsigned long)ent.base_address);
            continue;
        }
        if (out->ecam_count < scan_result::MAX_ECAM) {
            out->ecam_bases[out->ecam_count++] = map_base;
        }

        for (uint32_t bus = ent.start_bus; bus <= ent.end_bus; ++bus) {
            for (uint32_t dev = 0; dev < 32u; ++dev) {
                for (uint32_t func = 0; func < 8u; ++func) {
                    const uint64_t off =
                        (static_cast<uint64_t>(bus - ent.start_bus) * 32u * 8u +
                         dev * 8u + func) * 0x1000ull;
                    volatile uint8_t* cfg = ecam + off;

                    if (cfg_read16(cfg, 0x00) == 0xFFFFu) continue;

                    const uint32_t class_rev = cfg_read32(cfg, 0x08);
                    const uint8_t base_class = static_cast<uint8_t>(class_rev >> 24);
                    const uint8_t sub_class  = static_cast<uint8_t>(class_rev >> 16);
                    if (base_class != filter.base_class ||
                        sub_class != filter.sub_class) {
                        continue;
                    }
                    if (filter.vendor_id != 0 &&
                        cfg_read16(cfg, 0x00) != filter.vendor_id) {
                        continue;
                    }

                    bar_probe_diag dg{};
                    uint64_t bar_pa = 0;
                    uint64_t bar_bytes = 0;
                    if (!probe_bar0(cfg, &bar_pa, &bar_bytes, &dg,
                                    filter.bar0_fallback_bytes)) {
                        host.log(log_level::warn,
                                 "%s %u:%u.%u: BAR0 unassigned/unsupported "
                                 "(id=%04x:%04x cmd=0x%04x lo=0x%08x hi=0x%08x)",
                                 tag,
                                 (unsigned)bus, (unsigned)dev, (unsigned)func,
                                 (unsigned)cfg_read16(cfg, 0x00),
                                 (unsigned)cfg_read16(cfg, 0x02),
                                 (unsigned)dg.cmd, (unsigned)dg.lo,
                                 (unsigned)dg.hi);
                        /* 调用方要自己枚举 BAR（r8169：BAR0 是 I/O 窗口，
                         * 寄存器窗口在第一个内存 BAR）时，设备照样交出去，
                         * bar0_* 置 0 表示“扫描器没给答案”。 */
                        if (!filter.keep_on_bar0_fail) continue;
                        bar_pa    = 0;
                        bar_bytes = 0;
                    }
                    host.log(log_level::info,
                             "%s %u:%u.%u: id=%04x:%04x cmd=0x%04x "
                             "BAR0 pa=0x%lx bytes=0x%lx (lo=0x%08x hi=0x%08x "
                             "mask=0x%08x:%08x)",
                             tag,
                             (unsigned)bus, (unsigned)dev, (unsigned)func,
                             (unsigned)cfg_read16(cfg, 0x00),
                             (unsigned)cfg_read16(cfg, 0x02),
                             (unsigned)dg.cmd, (unsigned long)bar_pa,
                             (unsigned long)bar_bytes,
                             (unsigned)dg.lo, (unsigned)dg.hi,
                             (unsigned)dg.mask_lo, (unsigned)dg.mask_hi);
                    if (out->device_count >= scan_result::MAX_DEVICES) {
                        host.log(log_level::warn,
                                 "%s %u:%u.%u: beyond MAX_DEVICES(%u), skip",
                                 tag,
                                 (unsigned)bus, (unsigned)dev, (unsigned)func,
                                 (unsigned)scan_result::MAX_DEVICES);
                        continue;
                    }

                    pci_device_info& d = out->devices[out->device_count++];
                    d.location.segment  = ent.segment;
                    d.location.bus      = static_cast<uint8_t>(bus);
                    d.location.device   = static_cast<uint8_t>(dev);
                    d.location.function = static_cast<uint8_t>(func);
                    d.config     = cfg;
                    d.bar0_pa    = bar_pa;
                    d.bar0_bytes = bar_bytes;
                }
            }
        }
    }

    return out->device_count != 0;
}

bool scan_pcie_nvme(scan_platform& host, uint64_t xsdt_pa, scan_result* out)
{
    // NVMe 的既有口径保持不变：class 01/08、不按 vendor 过滤、BAR0 兜底 16K。
    const pci_scan_filter filter = {
        PCI_CLASS_MASS_STORAGE,
        PCI_SUBCLASS_NVM,
        0,
        0x4000,
        "NVMe",
        false,       // NVMe 的寄存器就在 BAR0；探测失败 = 这盘不能用
    };
    return scan_pcie_class(host, xsdt_pa, filter, out);
}

void release_ecam(scan_platform& host, scan_result* out)
{
    if (out == nullptr) return;
    for (uint32_t i = 0; i < out->ecam_count; ++i) {
        host.unmap_region(out->ecam_bases[i]);
        out->ecam_bases[i] = 0;
    }
    out->ecam_count = 0;
    out->device_count = 0;
}

} // namespace nvme
