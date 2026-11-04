/**
 * r8169_init_env.cpp — init.elf 的 r8169 平台实现（scan 面 + 驱动面）
 *
 * 说明见 r8169_init_env.h。这里只做“把平台服务接到 init 世界”：
 *   · ECAM/BAR 窗口 → mmu_partition P1 的 UC 映射（与 e1000e_init_env 同一手法）；
 *   · DMA     → page_allocator_v2::free_ram_explore + PHYACC_VA（非恒等窗口）；
 *   · 时间    → HPET now_ts_us（不可用时单调假时钟，只保证超时能触发）；
 *   · 日志    → init_printk。
 *
 * 为什么 DMA 必须走 page_allocator_v2 + PHYACC_VA：
 *   init.elf 不是恒等映射；裸 `new`/BSS 的虚拟地址不是设备能用的物理地址。
 *   只有 page_allocator_v2 拿到的物理页 + PHYACC_VA 才有“VA 与 PA 同时已知、
 *   物理连续”的保证。第二跳的 TX 描述符环和帧缓冲都依赖这一点。
 */
#include "init/core_hardwares/r8169/r8169_init_env.h"

#include "init/kernel_mmu.h"          /* mmu_partition / vm_interval / PHYACC_VA */
#include "init/page_allocator_v2.h"   /* free_ram_explore / pages_set */
#include "init/util/init_time.h"      /* init_tsc_fs_per_tick（时基体检） */
#include "init/util/printk.h"         /* init_printk */
#include "memory/memory_base.h"       /* KSPACE_RW_UC_ACCESS */

#include "log/vprintkv2.h"            /* vprintkv2（唯一 formatter） */

#include <stdarg.h>

extern "C" uint64_t now_ts_us();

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

// ════════════════════════════════════════════════════════════════
// init_platform
// ════════════════════════════════════════════════════════════════

init_platform::init_platform(mmu_partition& mmio_partition)
    : mmio_(mmio_partition)
{
    hpet_ok_ = (now_ts_us() != 0);
}

// ── 驱动面：DMA ──────────────────────────────────────────────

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

// ── 扫描面：映射 ────────────────────────────────────────────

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

// ── 驱动面：MMIO ────────────────────────────────────────────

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
    // 窗口 PA 页对齐（探针枚举出来的内存 BAR），因此 map_region 的返回值
    // 就是映射起点；与 nvme_init_env / e1000e_init_env 的约定一致。
    unmap_region(reinterpret_cast<uint64_t>(const_cast<void*>(
        reinterpret_cast<const volatile void*>(va))));
    ++resources_.mmio_unmaps;
}

// ── 驱动面：时间 ────────────────────────────────────────────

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

// 时基体检（W-E1）。两个来源分别来自哪：
//   · hpet/fake —— 构造时 `now_ts_us() != 0` 的探测结果（与 now_us 同一判据）；
//   · tsc       —— init_tsc_fs_per_tick()，内部幂等 probe_tsc_once()，
//                  未标定/缺 invariant 时返回 0（TCG 就是这一路）。
// 这里只回答"可不可信"，不参与任何超时判定，也不改变 now_us 的行为。
timebase_health init_platform::timebase()
{
    timebase_health h{};
    h.source = hpet_ok_ ? timebase_source::hpet : timebase_source::fake;
    h.tsc_calibrated = (init_tsc_fs_per_tick() != 0);
    return h;
}

// ── 驱动面：微观时基（实验用）────────────────────────────────
// 见 r8169_init_env.h 的 init_tsc_counter 头注释：fs 每次现问，不能冻结。

uint64_t init_tsc_counter::get_count() const
{
    return init_tsc_now();
}

uint64_t init_tsc_counter::fs_per_tick() const
{
    return init_tsc_fs_per_tick();      // 0 = 本环境不可用（ns_timer 判废）
}

// ── 日志（两个面共用一个出口）────────────────────────────────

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

} // namespace r8169
