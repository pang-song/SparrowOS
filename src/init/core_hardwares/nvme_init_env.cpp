/**
 * nvme_init_env.cpp — init.elf 的 NVMe 平台实现 + 全局找盘
 *
 * 参考来源（kernel.elf，本文件只抄“做法”，不链 kernel 的运行时对象）：
 *   · DMAR 关闭：src/arch/x86_64/core_hardwares/x86_arch/DMAR.cpp
 *       dmar::driver::command_disable_traslation()
 *       dmar::driver::set_command_disable_iremap()
 *   · PCIe 扫描：src/arch/x86_64/core_hardwares/PCIe/PCIe.cpp (pcie_bus_scan)
 *   · NVMe BAR0 探测：src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp
 *       NVMe_Controller::pre_init() 的 64-bit BAR probe
 *   · 控制器初始化：nvme::controller（本仓 src/init/core_hardwares/nvme_controller.cpp）
 *
 * 环境差异：
 *   · init.elf 非恒等窗口：DMA 一律 free_ram_explore + PHYACC_VA；
 *     MMIO 一律 P1.vbase_alloc_map(UC)，PA 不当指针；
 *   · 没有线程/锁/中断：控制器 init/shutdown 全同步；
 *   · HPET 不可用时 now_us 退化为单调假时钟（只保证超时能触发，不保证真实微秒）。
 */
#include "init/core_hardwares/nvme_init_env.h"

#include "init/core_hardwares/nvme/nvme_hw_contract.h"
#include "init/kernel_mmu.h"
#include "init/page_allocator_v2.h"
#include "init/init_xsdt.h"
#include "init/util/printk.h"

#include "firmware/gSTResloveAPIs.h"   // ACPI_Table_Header / XSDT_Table / *_SIGNATURE
#include "firmware/ACPI_MCFG.h"
#include "log/vprintkv2.h"

// RavenFS 盘结构真值（公共盘面头：ravenfs-dkms → /usr/include/ravenfs/）
#include <ravenfs/disk_struct_v2.0.h>

extern "C" uint64_t now_ts_us();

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

// ── ACPI 表定位（XSDT 已由 Phase 1a 定格为 PA）────────────────────
const ACPI_Table_Header* find_acpi_table(uint32_t signature)
{
    if (g_init_xsdt_pbase == 0) return nullptr;

    const auto* xsdt = reinterpret_cast<const XSDT_Table*>(
        uintptr_t(PHYACC_VA(g_init_xsdt_pbase)));
    if (xsdt->Header.Length < sizeof(ACPI_Table_Header)) return nullptr;

    const uint64_t count =
        (xsdt->Header.Length - sizeof(ACPI_Table_Header)) / sizeof(uint64_t);
    for (uint64_t i = 0; i < count; ++i) {
        const auto* h = reinterpret_cast<const ACPI_Table_Header*>(
            uintptr_t(PHYACC_VA(xsdt->Entry[i])));
        if (h == nullptr) continue;
        if (*reinterpret_cast<const uint32_t*>(h->Signature) == signature)
            return h;
    }
    return nullptr;
}

// ── UUID 文本（8-4-4-4-12）→ 16B ─────────────────────────────────
int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_uuid_text(const char* text, uint8_t out[16])
{
    if (text == nullptr) return false;

    // 严格 36 字符 + 4 个 '-' 的位置；其余必须成对是 hex。
    uint32_t len = 0;
    while (text[len] != '\0') ++len;
    if (len != 36) return false;
    if (text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-')
        return false;

    uint32_t oi = 0;
    for (uint32_t i = 0; i < 36; ) {
        if (text[i] == '-') { ++i; continue; }
        const int hi = hex_nibble(text[i]);
        const int lo = (i + 1 < 36) ? hex_nibble(text[i + 1]) : -1;
        if (hi < 0 || lo < 0 || oi >= 16) return false;
        out[oi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return oi == 16;
}

bool bytes_equal(const uint8_t* a, const uint8_t* b, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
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

// 参考 kernel pre_init：先禁 MEM/IO decode，再探 64-bit BAR0，最后原样恢复。
bool probe_bar0(volatile uint8_t* cfg, uint64_t* pa_out, uint64_t* bytes_out,
                bar_probe_diag* dg)
{
    const uint16_t cmd = cfg_read16(cfg, 0x04);
    cfg_write16(cfg, 0x04, static_cast<uint16_t>(cmd & ~0x3u));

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
        size = 0x4000;                   // NVMe 常见 16K；仅探测失败时兜底
    }

    if (dg != nullptr) dg->size = size;
    *pa_out = pa_before;
    *bytes_out = size;
    return true;
}

} // namespace

// ════════════════════════════════════════════════════════════════
// init_platform
// ════════════════════════════════════════════════════════════════

init_platform::init_platform(mmu_partition& mmio_partition)
    : mmio_(mmio_partition)
{
    hpet_ok_ = (now_ts_us() != 0);
}

dma_buffer init_platform::dma_alloc(uint64_t bytes, uint32_t align)
{
    dma_buffer out{};
    if (bytes == 0) return out;

    const uint64_t pages = (bytes + 0xFFFull) >> 12;
    uint32_t align_log2 = 12;
    uint64_t a = 1ull << align_log2;
    while (a < align && align_log2 < 30) {
        ++align_log2;
        a <<= 1;
    }

    const phyaddr_t pa = page_allocator_v2::free_ram_explore(pages, align_log2);
    if (pa == 0) {
        log(log_level::error, "dma_alloc: no %lu contiguous pages", (unsigned long)pages);
        return out;
    }
    if (page_allocator_v2::pages_set({pa, pages << 12}, page_state_t::dma) != 0) {
        log(log_level::error, "dma_alloc: pages_set(dma) failed pa=0x%lx",
            (unsigned long)pa);
        return out;
    }

    void* va = reinterpret_cast<void*>(uintptr_t(PHYACC_VA(pa)));
    auto* z = static_cast<volatile uint8_t*>(va);
    for (uint64_t i = 0; i < (pages << 12); ++i) z[i] = 0;

    out.va = va;
    out.pa = pa;
    out.bytes = pages << 12;
    return out;
}

void init_platform::dma_free(dma_buffer buffer)
{
    if (!buffer.valid()) return;
    const uint64_t pages = (buffer.bytes + 0xFFFull) >> 12;
    (void)page_allocator_v2::pages_set({buffer.pa, pages << 12}, page_state_t::free);
}

uint64_t init_platform::map_region(uint64_t pa, uint64_t bytes, uint64_t* base_out)
{
    if (bytes == 0) return 0;

    const uint64_t pa_lo = pa & ~0xFFFull;
    const uint64_t delta = pa - pa_lo;
    const uint64_t npages = (delta + bytes + 0xFFFull) >> 12;

    vm_interval req = {};
    req.vpn = 0;                          // VA 由 partition 选
    req.ppn = pa_lo >> 12;
    req.npages = npages;
    req.access = KSPACE_RW_UC_ACCESS;

    vaddr_t va = 0;
    if (mmio_.vbase_alloc_map(req, &va) != 0) {
        return 0;
    }
    if (base_out != nullptr) *base_out = va;
    return va + delta;
}

void init_platform::unmap_region(uint64_t base)
{
    if (base != 0) (void)mmio_.unmap(base);
}

volatile void* init_platform::map_mmio(uint64_t pa, uint64_t bytes)
{
    return reinterpret_cast<volatile void*>(
        uintptr_t(map_region(pa, bytes, nullptr)));
}

void init_platform::unmap_mmio(volatile void* va, uint64_t bytes)
{
    (void)bytes;
    unmap_region(reinterpret_cast<uint64_t>(const_cast<void*>(
        reinterpret_cast<const volatile void*>(va))));
}

uint64_t init_platform::now_us()
{
    if (hpet_ok_) {
        const uint64_t t = now_ts_us();
        if (t != 0) return t;
    }
    fake_us_ += 1000;                     // 仅保证超时能触发
    return fake_us_;
}

void init_platform::delay_us(uint64_t us)
{
    if (us == 0) return;
    if (hpet_ok_) {
        const uint64_t start = now_ts_us();
        if (start != 0) {
            while ((now_ts_us() - start) < us) {
                // busy wait；HPET 正常时这是真实微秒
            }
            return;
        }
    }
    const uint64_t spin = us * 1000ull;
    for (uint64_t i = 0; i < spin; ++i) {
        asm volatile("" ::: "memory");
    }
}

void init_platform::log(log_level level, const char* fmt, ...)
{
    (void)level;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    va_end(ap);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    init_printk("nvme: %s", buf);
}

// ════════════════════════════════════════════════════════════════
// init_env
// ════════════════════════════════════════════════════════════════

init_env::init_env(mmu_partition& mmio_partition)
    : platform_(mmio_partition)
{
}

init_env::~init_env()
{
    shutdown();
}

bool init_env::startup()
{
    if (started_) return true;

    // 血泪史：任何 NVMe DMA 之前先关 DMAR。失败只记录，不阻断找盘。
    (void)disable_dmar();

    if (!scan_pcie()) {
        platform_.log(log_level::error, "no NVMe controller found on PCIe");
        return false;
    }
    if (!init_controllers()) {
        platform_.log(log_level::error, "all NVMe controller init failed");
        return false;
    }

    started_ = true;
    return true;
}

void init_env::shutdown()
{
    for (uint32_t i = 0; i < ctrl_count_; ++i) {
        if (ctrls_[i] == nullptr) continue;
        (void)ctrls_[i]->shutdown();
        delete ctrls_[i];
        ctrls_[i] = nullptr;
    }
    ctrl_count_ = 0;
    device_count_ = 0;
    release_ecam();
    started_ = false;
}

bool init_env::disable_dmar()
{
    const auto* head = reinterpret_cast<const dmar_table*>(
        find_acpi_table(DMAR_SIGNATURE_UINT32));
    if (head == nullptr) {
        platform_.log(log_level::info, "DMAR: no ACPI table (IOMMU not described)");
        return true;
    }
    if (head->header.Length < sizeof(dmar_table)) {
        platform_.log(log_level::warn, "DMAR: table too short (%u)",
                      (unsigned)head->header.Length);
        return false;
    }

    const uint8_t* p   = reinterpret_cast<const uint8_t*>(head) + sizeof(dmar_table);
    const uint8_t* end = reinterpret_cast<const uint8_t*>(head) + head->header.Length;
    uint32_t unit = 0;

    while (p + sizeof(dmar_sub_header) <= end) {
        const auto* sub = reinterpret_cast<const dmar_sub_header*>(p);
        if (sub->length < sizeof(dmar_sub_header) || p + sub->length > end) {
            platform_.log(log_level::warn, "DMAR: bad sub-table length");
            break;
        }

        if (sub->type == 0 && sub->length >= sizeof(dmar_drhd)) {
            const auto* drhd = reinterpret_cast<const dmar_drhd*>(p);
            const uint64_t bytes = 1ull << (12u + (drhd->mmio_size_specify & 0x0Fu));

            uint64_t map_base = 0;
            volatile uint8_t* regs = reinterpret_cast<volatile uint8_t*>(
                uintptr_t(platform_.map_region(drhd->register_base, bytes, &map_base)));
            if (regs == nullptr) {
                platform_.log(log_level::warn,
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
                platform_.log(cleared ? log_level::info : log_level::warn,
                              "DMAR unit %u: regs=0x%lx size=0x%lx TE/IRE/QIE %s",
                              (unsigned)unit, (unsigned long)drhd->register_base,
                              (unsigned long)bytes,
                              cleared ? "cleared" : "still set (timeout)");
                platform_.unmap_region(map_base);
            }
            ++unit;
        }
        p += sub->length;
    }

    if (unit == 0) {
        platform_.log(log_level::info, "DMAR: table has no DRHD unit");
    }
    return true;
}

bool init_env::scan_pcie()
{
    const auto* mcfg = reinterpret_cast<const MCFG_Table*>(
        find_acpi_table(MCFG_SIGNATURE_UINT32));
    if (mcfg == nullptr) {
        platform_.log(log_level::error, "MCFG: no ACPI table");
        return false;
    }
    if (mcfg->Header.Length < sizeof(MCFG_Table)) {
        platform_.log(log_level::error, "MCFG: table too short");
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
            uintptr_t(platform_.map_region(ent.base_address, bytes, &map_base)));
        if (ecam == nullptr) {
            platform_.log(log_level::warn,
                          "MCFG seg=%u bus=%u..%u: map ECAM 0x%lx failed",
                          (unsigned)ent.segment, (unsigned)ent.start_bus,
                          (unsigned)ent.end_bus, (unsigned long)ent.base_address);
            continue;
        }
        if (ecam_count_ < MAX_ECAM) {
            ecam_bases_[ecam_count_++] = map_base;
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
                    if (base_class != PCI_CLASS_MASS_STORAGE ||
                        sub_class != PCI_SUBCLASS_NVM) {
                        continue;
                    }

                    bar_probe_diag dg{};
                    uint64_t bar_pa = 0;
                    uint64_t bar_bytes = 0;
                    if (!probe_bar0(cfg, &bar_pa, &bar_bytes, &dg)) {
                        platform_.log(log_level::warn,
                                      "NVMe %u:%u.%u: BAR0 unassigned/unsupported "
                                      "(id=%04x:%04x cmd=0x%04x lo=0x%08x hi=0x%08x)",
                                      (unsigned)bus, (unsigned)dev, (unsigned)func,
                                      (unsigned)cfg_read16(cfg, 0x00),
                                      (unsigned)cfg_read16(cfg, 0x02),
                                      (unsigned)dg.cmd, (unsigned)dg.lo,
                                      (unsigned)dg.hi);
                        continue;
                    }
                    platform_.log(log_level::info,
                                  "NVMe %u:%u.%u: id=%04x:%04x cmd=0x%04x "
                                  "BAR0 pa=0x%lx bytes=0x%lx (lo=0x%08x hi=0x%08x "
                                  "mask=0x%08x:%08x)",
                                  (unsigned)bus, (unsigned)dev, (unsigned)func,
                                  (unsigned)cfg_read16(cfg, 0x00),
                                  (unsigned)cfg_read16(cfg, 0x02),
                                  (unsigned)dg.cmd, (unsigned long)bar_pa,
                                  (unsigned long)bar_bytes,
                                  (unsigned)dg.lo, (unsigned)dg.hi,
                                  (unsigned)dg.mask_lo, (unsigned)dg.mask_hi);
                    if (device_count_ >= MAX_CONTROLLERS) {
                        platform_.log(log_level::warn,
                                      "NVMe %u:%u.%u: beyond MAX_CONTROLLERS(%u), skip",
                                      (unsigned)bus, (unsigned)dev, (unsigned)func,
                                      (unsigned)MAX_CONTROLLERS);
                        continue;
                    }

                    pci_device_info& d = devices_[device_count_++];
                    d.location.segment  = ent.segment;
                    d.location.bus      = static_cast<uint8_t>(bus);
                    d.location.device   = static_cast<uint8_t>(dev);
                    d.location.function = static_cast<uint8_t>(func);
                    d.config    = cfg;
                    d.bar0_pa   = bar_pa;
                    d.bar0_bytes = bar_bytes;
                }
            }
        }
    }

    return device_count_ != 0;
}

bool init_env::init_controllers()
{
    for (uint32_t i = 0; i < device_count_; ++i) {
        char name[8] = { 'n', 'v', 'm', 'e', '0', '\0', '\0', '\0' };
        if (i < 10u) {
            name[4] = static_cast<char>('0' + i);
        } else {
            name[4] = '1';
            name[5] = static_cast<char>('0' + (i - 10u));
            name[6] = '\0';
        }

        controller* c = new controller();
        const blk::result r = c->init(platform_, devices_[i], name);
        if (!r.ok()) {
            platform_.log(log_level::error,
                          "%s init failed: %s stage=%u detail=0x%x",
                          name, blk::status_name(r.code), (unsigned)r.stage,
                          (unsigned)r.detail);
            delete c;
            continue;
        }

        ctrls_[ctrl_count_++] = c;
        platform_.log(log_level::info, "%s: %u namespace(s)", name,
                      (unsigned)c->namespace_count());
    }
    return ctrl_count_ != 0;
}

blk::device* init_env::find_ravenfs_uuid(const char* uuid_text)
{
    uint8_t want[16];
    if (!parse_uuid_text(uuid_text, want)) {
        platform_.log(log_level::error, "bad RavenFS uuid text '%s'",
                      uuid_text != nullptr ? uuid_text : "(null)");
        return nullptr;
    }

    // 首块最多 64KiB：覆盖 512B..64KiB 逻辑块，读 4KiB 语义的头。
    dma_buffer buf = platform_.dma_alloc(65536, 4096);
    if (!buf.valid()) {
        platform_.log(log_level::error, "find_ravenfs: scratch dma_alloc failed");
        return nullptr;
    }

    blk::device* found = nullptr;
    for (uint32_t ci = 0; ci < ctrl_count_ && found == nullptr; ++ci) {
        controller* c = ctrls_[ci];
        for (uint32_t ni = 0; ni < c->namespace_count(); ++ni) {
            blk::device* ns = c->namespace_at(ni);
            if (ns == nullptr) continue;

            const uint32_t bs = ns->logical_block_size();
            if (bs == 0) continue;

            uint64_t count = 1;
            if (bs < 4096u) {
                if ((4096u % bs) != 0) continue;
                count = 4096u / bs;
            }
            const uint64_t bytes = count * bs;
            if (bytes > buf.bytes) continue;

            const blk::result r = ns->read(0, count, buf.pa);
            if (!r.ok()) {
                platform_.log(log_level::warn,
                              "%s: read LBA0 failed: %s detail=0x%x",
                              ns->name(), blk::status_name(r.code),
                              (unsigned)r.detail);
                continue;
            }

            const auto* sb = static_cast<const RavenSuperblock*>(buf.va);
            const bool magic_ok = (sb->magic[0] == RFS_SB_MAGIC_W0);
            const bool version_ok = (sb->version == RAVENFS_VERSION);
            const bool uuid_ok = magic_ok && version_ok &&
                                 bytes_equal(sb->uuid, want, 16);

            platform_.log(log_level::info,
                          "%s: bs=%u magic=%u version=%u uuid_match=%u",
                          ns->name(), (unsigned)bs,
                          (unsigned)(magic_ok ? 1 : 0),
                          (unsigned)sb->version,
                          (unsigned)(uuid_ok ? 1 : 0));

            if (uuid_ok) {
                found = ns;
                break;
            }
        }
    }

    platform_.dma_free(buf);
    return found;
}

void init_env::release_ecam()
{
    for (uint32_t i = 0; i < ecam_count_; ++i) {
        platform_.unmap_region(ecam_bases_[i]);
        ecam_bases_[i] = 0;
    }
    ecam_count_ = 0;
}

} // namespace nvme
