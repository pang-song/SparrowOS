/**
 * nvme_init_env.cpp — init.elf 的 NVMe 平台实现 + 全局找盘
 *
 * 2026-11-01 拆分：ACPI/PCIe 探查（DMAR 关闭 + MCFG→ECAM→BAR0 探测）已经搬到
 * 平台中立的 `nvme_pci_scan.cpp`，init 与 panic.elf 共用同一份实现。本文件只剩：
 *   1) init 侧平台绑定（KMMU / page_allocator_v2 / HPET / init_printk）；
 *   2) 控制器生命周期（new + init + shutdown）；
 *   3) 在所有 namespace 首块里找 RavenFS v2.0 超级块并按 volume UUID 匹配。
 *
 * 复用边界：
 *   · 驱动本体 nvme::controller / namespace_device 在 nvme_controller.cpp，
 *     通过 nvme::platform 接 init 的 KMMU / page_allocator_v2 / HPET；
 *   · 设备定位走 nvme::scan_platform（本文件的 init_platform 同时实现两个面）；
 *   · 不碰 kernel.elf 的 NVMe_Controller（线程/锁/MSI-X 世界）。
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

#include "log/vprintkv2.h"

// RavenFS 盘结构真值（公共盘面头：ravenfs-dkms → /usr/include/ravenfs/）
#include <ravenfs/disk_struct_v2.0.h>

extern "C" uint64_t now_ts_us();

namespace nvme {

namespace {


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

// ACPI 表是 RAM，不是 MMIO：init 世界经固定物理访问窗（PHYACC_VA）读写，
// 不另开映射。窗覆盖不到返回 nullptr（共用 TU 会当成"表不存在"）。
void* init_platform::ram_va(uint64_t pa)
{
    if (pa == 0) return nullptr;
    return reinterpret_cast<void*>(uintptr_t(PHYACC_VA(pa)));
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
    // XSDT 的 PA 由 Phase 1a 定格（g_init_xsdt_pbase）；探查本身在
    // 平台中立的 nvme_pci_scan.cpp 里，panic.elf 走同一份实现。
    (void)dmar_disable(platform_, g_init_xsdt_pbase);

    if (!scan_pcie_nvme(platform_, g_init_xsdt_pbase, &scan_)) {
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
    release_ecam();
    started_ = false;
}

bool init_env::init_controllers()
{
    for (uint32_t i = 0; i < scan_.device_count; ++i) {
        char name[8] = { 'n', 'v', 'm', 'e', '0', '\0', '\0', '\0' };
        if (i < 10u) {
            name[4] = static_cast<char>('0' + i);
        } else {
            name[4] = '1';
            name[5] = static_cast<char>('0' + (i - 10u));
            name[6] = '\0';
        }

        controller* c = new controller();
        const blk::result r = c->init(platform_, scan_.devices[i], name);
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
    nvme::release_ecam(platform_, &scan_);
}

} // namespace nvme
