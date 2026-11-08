/**
 * r8169_kernel_env.cpp — kernel.elf 的 r8169 平台实现
 *
 * 说明见 r8169_kernel_env.h。这里只做「把平台服务接到 kernel 世界」：
 *   · DMA     → FreePagesAllocator（kernel_pinned）+ PHYACC_VA；
 *   · MMIO    → Kspace_pinterval_alloc_and_map（KSPACE_RW_UC_ACCESS）；
 *   · 时间    → ktime（TCG 走 HPET，KVM/BARE 走 TSC）；
 *   · 日志    → vprintkv2 → 栈缓冲 → exec_log_slice / printk。
 *
 * 日志前缀统一 `[r8169] `，与 kshell 命令输出同一族；只允许在阶段边界打印，
 * 不得进每帧/每轮询的热路径。
 */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_env.h"

#include "abi/os_error_definitions.h"            /* error_kurd */
#include "ktime.h"                               /* get_microsecond_stamp / tsc_fs_per_cycle */
#include "log/exec_log_slice.h"                  /* kshell 命令执行期日志切片 */
#include "log/printk.h"                          /* klog::printk / level */
#include "log/vprintkv2.h"                       /* klog::vprintkv2 / LOG_LINE_MAX */
#include "memory/FreePagesAllocator.h"           /* FreePagesAllocator::alloc/free */
#include "memory/AddresSpace.h"                  /* Kspace_pinterval_alloc_and_map / unmap */
#include "memory/main_phyaddr_access_window.h"   /* PHYACC_VA */
#include "memory/memory_base.h"                  /* KSPACE_RW_UC_ACCESS / vm_interval */

#include <stdarg.h>

namespace r8169 {
namespace kernel {

namespace {

/// r8169::log_level → klog::level_code
klog::level_t to_klog_level(log_level level)
{
    switch (level) {
    case log_level::error: return klog::level::ERROR;
    case log_level::warn:  return klog::level::WARNING;
    case log_level::debug:
    case log_level::info:
    default:               return klog::level::INFO;
    }
}

}  // namespace

kernel_platform::kernel_platform(exec_log_slice* sink)
    : sink_(sink)
{
}

// ── DMA ─────────────────────────────────────────────────────

dma_buffer kernel_platform::dma_alloc(uint64_t bytes, uint32_t align)
{
    dma_buffer out{};
    if (bytes == 0)
        return out;

    const uint64_t pages = (bytes + 0xFFFull) >> 12;

    uint32_t align_log2 = 12;                  // 分配器下限：页对齐
    while ((1ull << align_log2) < (uint64_t)align && align_log2 < 30)
        ++align_log2;

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = (uint8_t)align_log2;

    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        pages << 12, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        log(log_level::error,
            "dma_alloc: no %lu contiguous page(s) (align=0x%x)",
            (unsigned long)pages, (unsigned)align);
        return out;
    }

    void* va = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    auto* z = static_cast<volatile uint8_t*>(va);
    for (uint64_t i = 0; i < (pages << 12); ++i)
        z[i] = 0;

    out.va = va;
    out.pa = pa;
    out.bytes = pages << 12;
    ++resources_.dma_allocs;
    return out;
}

void kernel_platform::dma_free(dma_buffer buffer)
{
    if (!buffer.valid() || buffer.bytes == 0)
        return;

    const KURD_t kurd = FreePagesAllocator::free(buffer.pa, buffer.bytes);
    if (error_kurd(kurd))
        log(log_level::error, "dma_free: FreePagesAllocator::free failed pa=0x%lx",
            (unsigned long)buffer.pa);
    ++resources_.dma_frees;
}

// ── MMIO ────────────────────────────────────────────────────

volatile void* kernel_platform::map_mmio(uint64_t pa, uint64_t bytes)
{
    if (bytes == 0)
        return nullptr;

    const uint64_t pa_lo = pa & ~0xFFFull;
    const uint64_t delta = pa - pa_lo;
    const uint64_t npages = (delta + bytes + 0xFFFull) >> 12;

    vm_interval iv = {};
    iv.vpn    = 0;                             // 0 = 由内核 VA 分配器选窗
    iv.ppn    = pa_lo >> 12;
    iv.npages = npages;
    iv.access = KSPACE_RW_UC_ACCESS;

    KURD_t kurd{};
    const vaddr_t vbase = Kspace_pinterval_alloc_and_map(iv, &kurd);
    if (vbase == 0 || error_kurd(kurd)) {
        log(log_level::error,
            "map_mmio: Kspace_pinterval_alloc_and_map failed pa=0x%lx pages=%lu",
            (unsigned long)pa_lo, (unsigned long)npages);
        return nullptr;
    }

    ++resources_.mmio_maps;
    return reinterpret_cast<volatile void*>(static_cast<uintptr_t>(vbase + delta));
}

void kernel_platform::unmap_mmio(volatile void* va, uint64_t bytes)
{
    if (va == nullptr || bytes == 0)
        return;

    // 映射起点 = va 所在页的页首（map_mmio 的 delta < 4 KiB）。
    const uint64_t vbase = reinterpret_cast<uintptr_t>(va) & ~0xFFFull;
    const uint64_t delta = reinterpret_cast<uintptr_t>(va) - vbase;
    const uint64_t npages = (delta + bytes + 0xFFFull) >> 12;

    vm_interval iv = {};
    iv.vpn    = vbase >> 12;
    iv.ppn    = 0;                             // 解映射只用 vpn/npages，ppn 不参与
    iv.npages = npages;
    iv.access = KSPACE_RW_UC_ACCESS;

    const KURD_t kurd = Kspace_phyaddr_direct_unmap(iv);
    if (error_kurd(kurd))
        log(log_level::error,
            "unmap_mmio: Kspace_phyaddr_direct_unmap failed va=0x%lx pages=%lu",
            (unsigned long)vbase, (unsigned long)npages);
    ++resources_.mmio_unmaps;
}

// ── 时间 ────────────────────────────────────────────────────

uint64_t kernel_platform::now_us()
{
    return ktime::get_microsecond_stamp();
}

void kernel_platform::delay_us(uint64_t us)
{
    if (us == 0)
        return;
    ktime::microsecond_polling(us);            // 忙等，可被调度器抢占：超时都是上界
}

timebase_health kernel_platform::timebase()
{
    timebase_health h{};
    // kernel 世界没有「假时钟」档：微秒刻度由 ktime 分派（TCG=HPET，
    // KVM/BARE=TSC），所以 source 恒为真实刻度。
    h.source = timebase_source::hpet;
    h.tsc_calibrated = (tsc_fs_per_cycle != 0);
    return h;
}

// ── 日志 ────────────────────────────────────────────────────

void kernel_platform::log(log_level level, const char* fmt, ...)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(body))
        n = (uint32_t)sizeof(body) - 1u;
    body[n] = '\0';

    if (sink_ != nullptr)
        sink_->print(to_klog_level(level), "[r8169] %s", body);
    else
        klog::printk(to_klog_level(level), "[r8169] %s", body);
}

}  // namespace kernel
}  // namespace r8169
