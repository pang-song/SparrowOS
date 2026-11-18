/**
 * rfs_platform_panic.cpp — 裁剪版 RavenFS 的平台钩子（panic.elf 世界）
 *
 * 契约见 `init/ravenfs/rfs_platform.h`，本 TU 只实现四个函数：
 *   · platform_dma_alloc — panic_pmem 分配物理连续页（mark = panic_property），
 *     经 bbs 物理访问窗（vbase + pa）拿 CPU VA；返回前整段清零。
 *   · platform_dma_free  — 交回 panic_pmem（按 journal 还原改标前的状态）。
 *     只有走完「转储 → 卸载手续」的路径才会调到这里；panic-in-panic 直接 halt，
 *     不存在"终态不回收"的例外。
 *   · platform_log       — klog::vprintkv2 格式化到栈缓冲，交 panic_log::printk
 *     （前缀 "rfs: "，串口上可与 init.elf 的 RavenFS 日志并排对账）。
 *   · platform_time_now  — panic_time_now（RTC 锚点 + TSC/HPET 外推）→
 *     wall_clock_point_t。RTC 读不到时 posix_s = 0，RavenFS 按"时间未知"写。
 *
 * 纪律：
 *   · 单线程世界，无锁、不重入保护；
 *   · 不做重试；失败只表示"没拿到"，回滚归 FS 核心；
 *   · 本 TU 只被 panic.elf 链接；init.elf 有自己的一份（rfs_platform_init.cpp）。
 *
 * 与 init.elf 那份的唯一实质差别 = 页框来源与窗口：
 *   init  → page_allocator_v2::free_ram_explore + PHYACC_VA
 *   panic → panic_pmem_alloc + g_pa_window_vbase
 * 状态标记也不同：init 标 dma（以后还会还），panic 标 panic_property（本次 panic
 * 会话独占）；归还也只是本次会话内的账本还原，不跨会话复用。
 */
#include "init/ravenfs/rfs_platform.h"

#include "panic/panic_pmem.h"     // 页框账本（唯一分配出口）
#include "panic/panic_printk.h"   // panic_log::printk
#include "panic/panic_time.h"     // panic_time_now（只读时间源）

#include "log/vprintkv2.h"

/* ── 环境装配（rfs_env_t）：与上面四个自由函数并存的第二形态 ──
 * 四张表照搬自由函数的实现口径（页框 = panic_pmem、窗 = g_pa_window_vbase、
 * 日志 = panic_log、墙钟 = panic_time_now）；heap 表走本世界的全局
 * operator new/delete（panic_heap.cpp 的 16 MiB 堆，OOM 直接停机是既有语义）。 */
#include "abi/env_page_space.h"        /* page_space_4k：字节/ppn 对齐换算 */
#include "init/ravenfs/rfs_env.h"      /* rfs_env_t / rfs_env_complete */

#include <stddef.h>                    /* size_t：operator new 签名 */

// panic.elf 的全局 operator new/delete（定义在 panic_heap.cpp）。
// panic_heap.h 不导出它们，这里按替换式分配函数的标准签名自行声明。
void* operator new(size_t size);
void operator delete(void* ptr) noexcept;
void operator delete(void* ptr, size_t) noexcept;

// bbs 物理访问窗基址（panic.elf 的唯一口径，main.cpp 定义）。
extern vaddr_t g_pa_window_vbase;

namespace rfs {

namespace {

constexpr uint64_t kPageBytes = 0x1000;

} // namespace

bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr) return false;
    *out = dma_mem{};
    if (bytes == 0) return false;

    const uint64_t pages = (bytes + (kPageBytes - 1)) >> 12;

    // 分配器只接受 log2，下限 12（4K 页）、上限 30（1G）；与 init 侧同规则。
    uint32_t align_log2 = 12;
    while ((1ull << align_log2) < (uint64_t)align && align_log2 < 30) {
        ++align_log2;
    }

    // panic_pmem 只接受 panic_property / kernel_pgtable —— 标 panic_property：
    // "panic 自己占住，后续分配不会再偷走"，与 panic_nvme 的 DMA 页同一口径。
    const phyaddr_t pa = panic_pmem_alloc(pages, (uint8_t)align_log2,
                                          page_state_t::panic_property);
    if (pa == 0) return false;

    volatile uint8_t* z = reinterpret_cast<volatile uint8_t*>(
        g_pa_window_vbase + pa);
    for (uint64_t i = 0; i < pages * kPageBytes; ++i) z[i] = 0;

    out->va    = const_cast<uint8_t*>(z);
    out->pa    = pa;
    out->bytes = pages * kPageBytes;
    return true;
}

void platform_dma_free(dma_mem m)
{
    if (!m.valid()) return;
    /* 页数反算与 platform_dma_alloc 同式：bytes 在分配时已向页取整，
     * 这里整除以 4K —— 非整页的残值只可能是调用方伪造的 dma_mem，按没归还处理。 */
    if ((m.bytes & (kPageBytes - 1)) != 0) return;
    (void)panic_pmem_free(m.pa, m.bytes >> 12);
}

void platform_log(const char* fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    va_end(ap);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    panic_log::printk("rfs: %s\n", buf);
}

void platform_time_now(wall_clock_point_t* out)
{
    if (out == nullptr) return;

    // panic_time 是 panic 世界唯一的墙钟：秒 + 秒内纳秒来自同一次采样，
    // 契约（wall_clock.h）要的正是这一点。未锚定时 posix_s = 0。
    panic_wall_clock wc{};
    panic_time_now(&wc);
    out->posix_s     = wc.posix_s;
    out->nanoseconds = wc.nanoseconds;
}

/* ══════════════════════════════════════════════════════════════════
 * rfs_env_t 装配（生产路径）
 * ══════════════════════════════════════════════════════════════════
 * 与 init.elf 那份的唯一实质差别仍是「页框从哪来、窗是谁」；对齐口径、
 * 清零语义、失败哨兵完全一致（全 1 = 失败，calloc 整段清零）。
 * ══════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kBadPpn = ~0ull;

/* ─────────────── 日志 ─────────────── */
void env_log(void* /*ctx*/, log_level_t /*level*/, const char* fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    va_end(ap);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    panic_log::printk("rfs: %s\n", buf);
}

const log_env_t g_log_env = {nullptr, &env_log};

/* ─────────────── 墙钟 ─────────────── */
void env_clock_now(void* /*ctx*/, uint64_t* posix_s, uint32_t* nanoseconds)
{
    panic_wall_clock wc{};
    panic_time_now(&wc);
    if (posix_s != nullptr) *posix_s = wc.posix_s;
    if (nanoseconds != nullptr) *nanoseconds = wc.nanoseconds;
}

const wall_clock_env_t g_clock_env = {nullptr, &env_clock_now};

/* ─────────────── 页框 ─────────────── */
phyaddr_t pmem_alloc_pages(uint64_t pgcount, uint8_t align_byte_log2, bool zero)
{
    if (pgcount == 0) return 0;
    // panic_pmem 只接受 panic_property / kernel_pgtable —— 与 platform_dma_alloc
    // 同一标记："panic 自己占住，后续分配不会再偷走"。
    const phyaddr_t pa = panic_pmem_alloc(pgcount, align_byte_log2,
                                          page_state_t::panic_property);
    if (pa == 0) return 0;

    if (zero) {
        auto* z = reinterpret_cast<volatile uint8_t*>(
            static_cast<uintptr_t>(g_pa_window_vbase + pa));
        for (uint64_t i = 0; i < (pgcount << page_space_4k::pg_size_log2); ++i)
            z[i] = 0;
    }
    return pa;
}

uint64_t env_page_alloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = pmem_alloc_pages(pgcount, page_space_4k::pg_size_log2,
                                          false);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = pmem_alloc_pages(pgcount, page_space_4k::pg_size_log2,
                                          true);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

/* align_log2 在 ppn 坐标上 → 字节坐标交给 page_space_4k；> 1 GiB 直接失败。 */
uint64_t env_page_alloc_align(void* /*ctx*/, uint64_t pgcount,
                              uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = pmem_alloc_pages(pgcount, byte_log2, false);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc_align(void* /*ctx*/, uint64_t pgcount,
                               uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = pmem_alloc_pages(pgcount, byte_log2, true);
    return (pa == 0) ? kBadPpn : (pa >> page_space_4k::pg_size_log2);
}

void env_page_free(void* /*ctx*/, uint64_t base_ppn, uint64_t pgcount)
{
    if (base_ppn == kBadPpn || pgcount == 0) return;
    (void)panic_pmem_free(base_ppn << page_space_4k::pg_size_log2, pgcount);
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
    return reinterpret_cast<void*>(
        static_cast<uintptr_t>(g_pa_window_vbase + pa));
}

const phys_window_env_t g_window_env = {nullptr, &env_ram_va};

/* ─────────────── 堆 ───────────────
 * panic 的堆只有 ::operator new / delete 两个入口（panic_heap.h 不导出
 * g_panic_heap），因此对齐分配用「多要一块 + 在原指针前保存原始地址」实现：
 *   [原始 raw 指针][padding][对齐后的用户区]
 * free 只认 alloc 系的原返回值——按契约它拿到的正是用户区起点，读回头的
 * 8 字节就是 raw，能真正还给堆。所有 alloc/calloc（包括非对齐的）都走
 * 这条路，保证 free 的解读方式唯一。
 */
void* heap_alloc_aligned(uint64_t size, uint8_t align_log2)
{
    if (size == 0) return nullptr;
    if (align_log2 < 3) align_log2 = 3;            /* 堆的最小粒度是 8B */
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
