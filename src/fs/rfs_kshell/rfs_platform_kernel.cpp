/**
 * rfs_platform_kernel.cpp — 裁剪版 RavenFS 的平台钩子（kernel.elf 世界）
 *
 * 与 init.elf / panic.elf 的实现是同一份契约（init/ravenfs/rfs_platform.h）：
 *   · platform_dma_alloc — FPA 分配物理连续页（kernel_pinned），PHYACC_VA 取
 *     CPU 窗口地址，返回前整段清零；
 *   · platform_dma_free  — 原样归还；无效值 no-op；
 *   · platform_log       — klog::vprintkv2 格式化到栈缓冲，再交内核 printk
 *     （不直写串口：kernel.elf 的唯一日志面是 printk/ring）；
 *   · platform_time_now  — 复用内核既有墙钟 ktime::GetTime_in_os()
 *     （RTC 锚定 + HPET/TSC 外推，见 src/arch/x86_64/time.cpp）。
 *
 * 纪律：单线程、不重试；失败只表示「没拿到」，回滚归调用方。分配与 printk
 * 都要求可睡眠/非 IRQ 上下文——本文件只被 rfs_trimmed 的 kshell 线程调用。
 */
#include <cstdarg>
#include <cstddef>

#include "init/ravenfs/rfs_platform.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "log/vprintkv2.h"
#include "log/printk.h"
#include "ktime.h"
#include "arch/x86_64/core_hardwares/rtc.h"      // macro_tm_to_epoch_sec

/* ── 环境装配（rfs_env_t）：与上面四个自由函数并存的第二形态 ──
 * 页框 = FreePagesAllocator（kernel_pinned）、窗 = PHYACC_VA、日志 = klog::printk、
 * 墙钟 = ktime::GetTime_in_os、堆 = 内核全局 operator new/delete
 * （kpoolmemmgr，OOM 由 operator new 直接 panic —— 内核既有语义）。 */
#include "abi/env_page_space.h"        /* page_space_4k：字节/ppn 对齐换算 */
#include "init/ravenfs/rfs_env.h"      /* rfs_env_t / rfs_env_complete */

// kernel.elf 的全局 operator new/delete（定义在 memory/out_surfaces.cpp）。
void* operator new(size_t size);
void operator delete(void* ptr) noexcept;
void operator delete(void* ptr, size_t) noexcept;

namespace rfs {

bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr) return false;
    *out = dma_mem{};
    if (bytes == 0) return false;

    const uint64_t pages = (bytes + 0xFFFull) >> 12;

    /* 分配器只接受 log2 对齐，下限 4K、上限 1G（与 init 侧实现同一口径）。 */
    uint32_t align_log2 = 12;
    while ((1ull << align_log2) < (uint64_t)align && align_log2 < 30) {
        ++align_log2;
    }

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = (uint8_t)align_log2;

    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        pages << 12, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        return false;
    }

    void* va = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    auto* z = static_cast<volatile uint8_t*>(va);
    for (uint64_t i = 0; i < (pages << 12); ++i) {
        z[i] = 0;
    }

    out->va    = va;
    out->pa    = pa;
    out->bytes = pages << 12;
    return true;
}

void platform_dma_free(dma_mem m)
{
    if (!m.valid()) return;
    const uint64_t pages = (m.bytes + 0xFFFull) >> 12;
    if (pages == 0) return;
    (void)FreePagesAllocator::free(m.pa, pages << 12);
}

void platform_log(const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];

    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(buf)) n = (uint32_t)sizeof(buf) - 1;
    buf[n] = '\0';

    klog::printk(klog::level::INFO, "%s", buf);
}

void platform_time_now(wall_clock_point_t* out)
{
    if (out == nullptr) return;
    out->posix_s = 0;
    out->nanoseconds = 0;

    /* GetTime_in_os() 是 kernel.elf 唯一已锚定的墙钟：首次调用读 CMOS RTC，
     * 之后用 HPET（TCG）/ TSC（KVM/BARE）外推。它只给毫秒余数，所以纳秒
     * 字段按 ms × 1e6 填——这是该时钟的真实精度，不编造更细的位数。
     *
     * RTC 读失败时 rtc_read_time 把结构体清零 → year==0；按契约 posix_s 留 0
     * （“本世界没有墙钟”），绝不把 1970 当合法时间戳。 */
    macro_tm t = ktime::GetTime_in_os();
    if (t.year < 1970) {
        return;
    }

    const uint64_t sec = macro_tm_to_epoch_sec(&t);
    if (sec == 0) {
        return;
    }

    out->posix_s = sec;
    uint32_t ns = (uint32_t)t.millisecond * 1000000u;
    out->nanoseconds = (ns < 1000000000u) ? ns : 0;
}

/* ══════════════════════════════════════════════════════════════════
 * rfs_env_t 装配（生产路径）
 * ══════════════════════════════════════════════════════════════════
 * 与 init / panic 两份同构，差别只在底层出口：
 *   page   → FreePagesAllocator（kernel_pinned，OOM 通过 KURD 上报）
 *   window → PHYACC_VA（main_window_vbase）
 *   heap   → 内核全局 operator new/delete
 * ══════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kBadPpn = ~0ull;

/* ─────────────── 日志 ─────────────── */
void env_log(void* /*ctx*/, log_level_t level, const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];

    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(buf)) n = (uint32_t)sizeof(buf) - 1;
    buf[n] = '\0';

    /* log_level_t 与 klog::level_code 数值同域（1..5），0 视为 INFO。 */
    const klog::level_t lv = (level >= LOG_LEVEL_INFO && level <= LOG_LEVEL_FATAL)
                                 ? static_cast<klog::level_t>(level)
                                 : klog::level::INFO;
    klog::printk(lv, "%s", buf);
}

const log_env_t g_log_env = {nullptr, &env_log};

/* ─────────────── 墙钟 ─────────────── */
void env_clock_now(void* /*ctx*/, uint64_t* posix_s, uint32_t* nanoseconds)
{
    uint64_t s = 0;
    uint32_t ns = 0;

    /* 与 platform_time_now 同一读法：RTC 起锚、HPET/TSC 外推；
     * year < 1970 = RTC 未读到 → posix_s 留 0（"本世界没有墙钟"）。 */
    macro_tm t = ktime::GetTime_in_os();
    if (t.year >= 1970) {
        const uint64_t sec = macro_tm_to_epoch_sec(&t);
        if (sec != 0) {
            s = sec;
            const uint32_t n = (uint32_t)t.millisecond * 1000000u;
            ns = (n < 1000000000u) ? n : 0;
        }
    }

    if (posix_s != nullptr) *posix_s = s;
    if (nanoseconds != nullptr) *nanoseconds = ns;
}

const wall_clock_env_t g_clock_env = {nullptr, &env_clock_now};

/* ─────────────── 页框 ─────────────── */
phyaddr_t fpa_alloc_pages(uint64_t pgcount, uint8_t align_byte_log2, bool zero)
{
    if (pgcount == 0) return 0;

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = align_byte_log2;

    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        pgcount << page_space_4k::pg_size_log2, params,
        page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) return 0;

    if (zero) {
        auto* z = reinterpret_cast<volatile uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(pa)));
        for (uint64_t i = 0; i < (pgcount << page_space_4k::pg_size_log2); ++i)
            z[i] = 0;
    }
    return pa;
}

uint64_t env_page_alloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = fpa_alloc_pages(pgcount, page_space_4k::pg_size_log2,
                                         false);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = fpa_alloc_pages(pgcount, page_space_4k::pg_size_log2,
                                         true);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_alloc_align(void* /*ctx*/, uint64_t pgcount,
                              uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;   /* 1 GiB 上限，与驱动 dma 同口径 */
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = fpa_alloc_pages(pgcount, byte_log2, false);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc_align(void* /*ctx*/, uint64_t pgcount,
                               uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = fpa_alloc_pages(pgcount, byte_log2, true);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

void env_page_free(void* /*ctx*/, uint64_t base_ppn, uint64_t pgcount)
{
    if (base_ppn == kBadPpn || pgcount == 0) return;
    (void)FreePagesAllocator::free(
        base_ppn << page_space_4k::pg_size_log2,
        pgcount << page_space_4k::pg_size_log2);
}

const page_alloc_env_t g_page_env = {
    nullptr,
    page_space_4k::pg_size_log2,
    &env_page_alloc,
    &env_page_calloc,
    &env_page_alloc_align,
    &env_page_calloc_align,
    &env_page_free,
};

/* ─────────────── 物理窗 ─────────────── */
void* env_ram_va(void* /*ctx*/, uint64_t pa)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
}

const phys_window_env_t g_window_env = {nullptr, &env_ram_va};

/* ─────────────── 堆 ───────────────
 * 内核 operator new 只有 size 与 alloc_flags_t 两种入口，而 kshell 这条 TU 不该
 * 直接依赖 kpoolmemmgr 的 flag 语义；对齐分配用「多要一块 + 原指针存在前面」
 * 实现，free 一律回读那 8 字节：所有 alloc 系都走同一形态，解读方式唯一。
 */
void* heap_alloc_aligned(uint64_t size, uint8_t align_log2)
{
    if (size == 0) return nullptr;
    if (align_log2 < 3) align_log2 = 3;
    if (align_log2 > 32) return nullptr;
    const uint64_t align = 1ull << align_log2;
    if (size > ~0ull - align - sizeof(void*)) return nullptr;

    auto* raw = static_cast<uint8_t*>(
        ::operator new((size_t)(size + align + sizeof(void*))));

    const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
    const uintptr_t p = (base + (align - 1)) & ~(uintptr_t)(align - 1);
    reinterpret_cast<void**>(p)[-1] = raw;
    return reinterpret_cast<void*>(p);
}

void* env_heap_alloc(void* /*ctx*/, uint64_t size)
{
    return heap_alloc_aligned(size, 3);
}

void* env_heap_calloc(void* /*ctx*/, uint64_t size)
{
    void* p = heap_alloc_aligned(size, 3);
    if (p != nullptr) __builtin_memset(p, 0, (size_t)size);
    return p;
}

void* env_heap_alloc_align(void* /*ctx*/, uint64_t size, uint8_t align_log2)
{
    return heap_alloc_aligned(size, align_log2);
}

void* env_heap_calloc_align(void* /*ctx*/, uint64_t size, uint8_t align_log2)
{
    void* p = heap_alloc_aligned(size, align_log2);
    if (p != nullptr) __builtin_memset(p, 0, (size_t)size);
    return p;
}

void env_heap_free(void* /*ctx*/, void* ptr)
{
    if (ptr == nullptr) return;
    ::operator delete(reinterpret_cast<void**>(ptr)[-1]);
}

const heap_env_t g_heap_env = {
    nullptr,
    &env_heap_alloc,
    &env_heap_calloc,
    &env_heap_alloc_align,
    &env_heap_calloc_align,
    &env_heap_free,
};

/* ─────────────── 聚合 ─────────────── */
const rfs_env_t g_rfs_env = {
    .log    = &g_log_env,
    .clock  = &g_clock_env,
    .page   = &g_page_env,
    .window = &g_window_env,
    .heap   = &g_heap_env,
};

} // namespace

const rfs_env_t* env()
{
    return &g_rfs_env;
}

} // namespace rfs
