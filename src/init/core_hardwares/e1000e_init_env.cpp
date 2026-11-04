/**
 * e1000e_init_env.cpp — init.elf 的 e1000e 平台实现 + PCIe 定位
 *
 * 说明见 e1000e_init_env.h。这里只做“把平台服务接到 init 世界”：
 *   · ECAM/BAR0 → mmu_partition P1 的 UC 映射；
 *   · DMA → page_allocator_v2::free_ram_explore + PHYACC_VA（非恒等窗口）；
 *   · 时间 → HPET now_ts_us（不可用时单调假时钟，只保证超时能触发）；
 *   · 日志 → init_printk。
 *
 * 为什么 DMA 必须走 page_allocator_v2 + PHYACC_VA：
 *   init.elf 不是恒等映射；裸 `new`/BSS 的虚拟地址不是设备能用的物理地址。
 *   只有 page_allocator_v2 拿到的物理页 + PHYACC_VA 才有“VA 与 PA 同时已知、
 *   物理连续”的保证。e1000e 的 ring 和每个 entry 的缓冲区都依赖这一点。
 */
#include "init/core_hardwares/e1000e/e1000e_init_env.h"

#include "init/kernel_mmu.h"          /* mmu_partition / vm_interval / PHYACC_VA */
#include "init/page_allocator_v2.h"  /* free_ram_explore / pages_set */
#include "init/util/printk.h"         /* init_printk */
#include "memory/memory_base.h"       /* KSPACE_RW_UC_ACCESS */

#include "log/vprintkv2.h"            /* vprintkv2（唯一 formatter） */

#include <stdarg.h>

extern "C" uint64_t now_ts_us();

namespace e1000e {

namespace {

void log_va(const char* fmt, va_list ap)
{
    char buf[256];
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    init_printk("e1000e: %s", buf);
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
    uint32_t align_log2 = 12;                 // 至少按页对齐
    uint64_t a = 1ull << align_log2;
    while (a < align && align_log2 < 30) {
        ++align_log2;
        a <<= 1;
    }

    const phyaddr_t pa = page_allocator_v2::free_ram_explore(pages, align_log2);
    if (pa == 0) {
        log(log_level::error, "dma_alloc: no %lu contiguous pages (align=0x%x)",
            (unsigned long)pages, (unsigned)align);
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
    ++resources_.dma_allocs;
    return out;
}

void init_platform::dma_free(dma_buffer buffer)
{
    if (!buffer.valid()) return;
    const uint64_t pages = (buffer.bytes + 0xFFFull) >> 12;
    (void)page_allocator_v2::pages_set({buffer.pa, pages << 12},
                                       page_state_t::free);
    ++resources_.dma_frees;
}

uint64_t init_platform::map_region(uint64_t pa, uint64_t bytes,
                                   uint64_t* base_out)
{
    if (bytes == 0) return 0;

    const uint64_t pa_lo = pa & ~0xFFFull;
    const uint64_t delta = pa - pa_lo;
    const uint64_t npages = (delta + bytes + 0xFFFull) >> 12;

    vm_interval req = {};
    req.vpn    = 0;                       // 0 = 由分区选 VA
    req.ppn    = pa_lo >> 12;
    req.npages = npages;
    req.access = KSPACE_RW_UC_ACCESS;

    vaddr_t va = 0;
    if (mmio_.vbase_alloc_map(req, &va) != 0) return 0;
    if (base_out != nullptr) *base_out = va;
    return va + delta;
}

void init_platform::unmap_region(uint64_t base)
{
    if (base != 0) (void)mmio_.unmap(base);
}

void* init_platform::ram_va(uint64_t pa)
{
    if (pa == 0) return nullptr;
    return reinterpret_cast<void*>(uintptr_t(PHYACC_VA(pa)));
}

volatile void* init_platform::map_mmio(uint64_t pa, uint64_t bytes)
{
    volatile void* va = reinterpret_cast<volatile void*>(
        uintptr_t(map_region(pa, bytes, nullptr)));
    if (va != nullptr) ++resources_.mmio_maps;
    return va;
}

void init_platform::unmap_mmio(volatile void* va, uint64_t bytes)
{
    (void)bytes;
    if (va == nullptr) return;
    // BAR0 的 PA 是页对齐的（MCFG/ECAM 读出来的 BAR），因此 map_region 的
    // 返回值就是映射起点；与 nvme_init_env 的约定一致。
    unmap_region(reinterpret_cast<uint64_t>(const_cast<void*>(
        reinterpret_cast<const volatile void*>(va))));
    ++resources_.mmio_unmaps;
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
    va_list ap;
    va_start(ap, fmt);
    log_va(fmt, ap);
    va_end(ap);
}

void init_platform::log(nvme::log_level level, const char* fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    log_va(fmt, ap);
    va_end(ap);
}

// ════════════════════════════════════════════════════════════════
// PCIe 定位
// ════════════════════════════════════════════════════════════════

bool locate_pcie_device(init_platform& host, uint64_t xsdt_pa,
                        pci_device* dev, nvme::scan_result* scan)
{
    if (dev == nullptr || scan == nullptr) return false;

    *dev = pci_device{};
    *scan = nvme::scan_result{};

    // 与第一跳探针同一过滤条件：class 02/00，vendor 只认 Intel。
    // bar0_fallback_bytes 取 I219 的 128 KiB；扫描失败时只影响“BAR 尺寸未知”，
    // 不会把别的设备当成 e1000e。
    const nvme::pci_scan_filter filter = {
        0x02,        // base class: Network controller
        0x00,        // sub class: Ethernet
        0x8086,      // vendor: Intel
        0x20000,     // BAR0 fallback: I219 = 128 KiB
        "PCIe",      // 日志 tag
        false,       // I219 寄存器就在 BAR0；探测失败 = 这颗网卡不能用
    };

    if (!nvme::scan_pcie_class(host, xsdt_pa, filter, scan) ||
        scan->device_count == 0) {
        return false;
    }

    const nvme::pci_device_info& src = scan->devices[0];
    dev->segment    = src.location.segment;
    dev->bus        = src.location.bus;
    dev->device     = src.location.device;
    dev->function   = src.location.function;
    dev->config     = src.config;
    dev->bar0_pa    = src.bar0_pa;
    dev->bar0_bytes = src.bar0_bytes;
    return true;
}

} // namespace e1000e
