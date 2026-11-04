/**
 * r8169_init_env.cpp — init.elf 的 r8169 平台实现（scan 面）
 *
 * 说明见 r8169_init_env.h。这里只做“把 nvme::scan_platform 接到 init 世界”：
 *   · ECAM/BAR0 → mmu_partition P1 的 UC 映射（与 e1000e_init_env 同一手法）；
 *   · 日志 → init_printk。
 *
 * 第二跳（纯轮询驱动）需要 DMA / now_us 时在此扩展，扩展前先过设计方。
 */
#include "init/core_hardwares/r8169/r8169_init_env.h"

#include "init/kernel_mmu.h"          /* mmu_partition / vm_interval / PHYACC_VA */
#include "init/util/printk.h"         /* init_printk */
#include "memory/memory_base.h"       /* KSPACE_RW_UC_ACCESS */

#include "log/vprintkv2.h"            /* vprintkv2（唯一 formatter） */

#include <stdarg.h>

namespace r8169 {

namespace {

void log_va(const char* fmt, va_list ap)
{
    char buf[256];
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    init_printk("r8169: %s", buf);
}

} // namespace

init_platform::init_platform(mmu_partition& mmio_partition)
    : mmio_(mmio_partition)
{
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

void init_platform::log(nvme::log_level level, const char* fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    log_va(fmt, ap);
    va_end(ap);
}

} // namespace r8169
