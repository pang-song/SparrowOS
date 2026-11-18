/**
 * rfs_platform_init.cpp — 裁剪版 RavenFS 的平台钩子（init.elf 世界）
 *
 * 职责（只此四件）：
 *   · platform_dma_alloc — page_allocator_v2 分配物理连续页，标记 state=dma，
 *     经 PHYACC_VA 主窗口拿到 CPU VA；返回前整段清零（避免把上一手残留
 *     当元数据读进 FS 逻辑）。
 *   · platform_dma_free  — 把页翻回 free；无效值 no-op（调用方失败路径会
 *     无条件调用，不能被空值反噬）。
 *   · platform_log       — 走 klog::vprintkv2 格式化到栈缓冲，再交 init_printk
 *     广播（"[INIT] " 前缀由 init_printk 统一加，这里不重复）。
 *   · platform_time_now  — 转发 init_time_now（init 世界唯一的墙钟）。
 *
 * 纪律：
 *   · 单线程世界，无锁、不重入保护；
 *   · 不做重试；失败只表示“没拿到”，回滚归调用方；
 *   · 本 TU 只被 init.elf 链接；宿主自测有自己的一份实现。
 */
#include "init/page_allocator_v2.h"
/* init 世界的物理窗口基址是 g_phy_window_vbase（init/kernel_mmu.h），
 * 与 kernel.elf 的 main_window_vbase（memory/main_phyaddr_access_window.h）
 * 是两份互不相干的全局——init.elf 里只有前者被定义、被赋值。 */
#include "init/kernel_mmu.h"
#include "init/util/init_time.h"
#include "init/util/printk.h"
#include "log/vprintkv2.h"
#include "init/ravenfs/rfs_platform.h"

/* ── 环境装配（rfs_env_t）：与上面四个自由函数并存的第二形态 ──
 * 自由函数是迁移期回退路径（env == nullptr 时核心仍走它们），
 * 本文件新增的五张表是生产路径：构造 entity 时一次传入。
 * 两者共用同一批底层实现语义，不引入任何新行为。 */
#include "abi/env_page_space.h"        /* page_space_4k：字节/ppn 对齐换算 */
#include "init/init_heap_v3.h"         /* g_init_heap（含 align_require_log2） */
#include "init/ravenfs/rfs_env.h"      /* rfs_env_t / rfs_env_complete */

namespace rfs {

bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr) return false;
    *out = dma_mem{};
    if (bytes == 0) return false;

    /* 页数向上取整；平台契约只有页粒度，bytes 不要求是页整数倍 */
    const uint64_t pages = (bytes + 0xFFFull) >> 12;

    /* 对齐：分配器只接受 log2，且下限 12（4K 页）、上限 30（1G） */
    uint32_t align_log2 = 12;
    while ((1ull << align_log2) < (uint64_t)align && align_log2 < 30) {
        ++align_log2;
    }

    const phyaddr_t pa = page_allocator_v2::free_ram_explore(pages, (uint8_t)align_log2);
    if (pa == 0) {
        return false;
    }
    if (page_allocator_v2::pages_set({pa, pages << 12}, page_state_t::dma) != 0) {
        /* 状态记账失败：不把这块交出去，页仍是分配器眼里的空闲 */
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
    (void)page_allocator_v2::pages_set({m.pa, pages << 12}, page_state_t::free);
}

void platform_log(const char* fmt, ...)
{
    /* vprintkv2 返回 [0:31] 写入字节数、不保证 NUL 结尾；按长度走 %.*s */
    char buf[klog::LOG_LINE_MAX];

    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(buf)) n = (uint32_t)sizeof(buf) - 1;

    init_printk("%.*s", (int)n, buf);
}

void platform_time_now(wall_clock_point_t* out)
{
    /* 只转发：init 世界只有一份墙钟（init_time_now，RTC 锚定 + TSC/HPET 外推）。
     * fullmemdump 的 note 时间窗口和 FS inode 时间戳必须同一个源，否则"转储里
     * 的时间"和"日志文件的时间"会互相矛盾，取证时没法用。
     * init_time_now 自己处理空指针与懒初始化，这里不重复判空/缓存。 */
    init_time_now(out);
}

/* ══════════════════════════════════════════════════════════════════
 * rfs_env_t 装配（生产路径）
 * ══════════════════════════════════════════════════════════════════
 * 五张表各自是「自由函数的表化版本」，映射关系：
 *   log    ← klog::vprintkv2 + init_printk（同 platform_log，级别不参与分流：
 *            init_printk 本身无 level，这是该世界的既有事实）
 *   clock  ← init_time_now（同 platform_time_now）
 *   page   ← page_allocator_v2::free_ram_explore + pages_set(dma)
 *   window ← PHYACC_VA（init 自己的 g_phy_window_vbase）
 *   heap   ← g_fs_heap（页分配器托管的 FS 专用堆，见下方「堆」段；
 *            与 init.elf 全局 operator new 的 g_init_heap 刻意分离）
 *
 * ctx 一律给 nullptr：本世界没有多实例，表也按"一世界一份"绑定全局。
 * ══════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kBadPpn = ~0ull;

/* ─────────────── 日志 ─────────────── */
void env_log(void* /*ctx*/, log_level_t /*level*/, const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];

    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(buf)) n = (uint32_t)sizeof(buf) - 1;

    init_printk("%.*s", (int)n, buf);
}

const log_env_t g_log_env = {nullptr, &env_log};

/* ─────────────── 墙钟 ─────────────── */
void env_clock_now(void* /*ctx*/, uint64_t* posix_s, uint32_t* nanoseconds)
{
    wall_clock_point_t t{};
    init_time_now(&t);
    if (posix_s != nullptr) *posix_s = t.posix_s;
    if (nanoseconds != nullptr) *nanoseconds = t.nanoseconds;
}

const wall_clock_env_t g_clock_env = {nullptr, &env_clock_now};

/* ─────────────── 页框 ─────────────── */
/* 字节对齐 log2 → 分配器能吃的形式；上限 30（1 GiB）与 free_ram_explore 同口径。 */
void zero_pa(phyaddr_t pa, uint64_t bytes)
{
    auto* z = reinterpret_cast<volatile uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    for (uint64_t i = 0; i < bytes; ++i) z[i] = 0;
}

/**
 * 分配 pgcount 页物理连续页并标 dma；返回 pa（0 = 失败）。
 * 与 platform_dma_alloc 的差别只有一处：不在这里决定是否清零。
 */
phyaddr_t explore_pages(uint64_t pgcount, uint8_t align_byte_log2, bool zero)
{
    if (pgcount == 0) return 0;
    const phyaddr_t pa = page_allocator_v2::free_ram_explore(pgcount,
                                                             align_byte_log2);
    if (pa == 0) return 0;
    if (page_allocator_v2::pages_set(
            {pa, pgcount << page_space_4k::pg_size_log2},
            page_state_t::dma) != 0) {
        return 0;
    }
    if (zero) zero_pa(pa, pgcount << page_space_4k::pg_size_log2);
    return pa;
}

uint64_t env_page_alloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = explore_pages(pgcount, page_space_4k::pg_size_log2,
                                       false);
    return (pa == 0) ? kBadPpn
                     : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc(void* /*ctx*/, uint64_t pgcount)
{
    const phyaddr_t pa = explore_pages(pgcount, page_space_4k::pg_size_log2,
                                       true);
    return (pa == 0) ? kBadPpn
                     : (pa >> page_space_4k::pg_size_log2);
}

/**
 * alloc_alignlog2 的 align_log2 在 **ppn 坐标**上；分配器要的是字节坐标。
 * 换算交给 page_space_4k（唯一的口径来源），这里只挡掉超出 1 GiB 的请求。
 */
uint64_t env_page_alloc_align(void* /*ctx*/, uint64_t pgcount,
                              uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;   /* 1 << (12+18) = 1 GiB 上限 */
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = explore_pages(pgcount, byte_log2, false);
    return (pa == 0) ? kBadPpn
                     : (pa >> page_space_4k::pg_size_log2);
}

uint64_t env_page_calloc_align(void* /*ctx*/, uint64_t pgcount,
                               uint8_t align_log2)
{
    if (align_log2 > 18) return kBadPpn;
    const uint8_t byte_log2 = page_space_4k::align_bytes_log2(
        page_space_4k::ppn_align_bytes(align_log2));
    const phyaddr_t pa = explore_pages(pgcount, byte_log2, true);
    return (pa == 0) ? kBadPpn
                     : (pa >> page_space_4k::pg_size_log2);
}

void env_page_free(void* /*ctx*/, uint64_t base_ppn, uint64_t pgcount)
{
    if (base_ppn == kBadPpn || pgcount == 0) return;
    (void)page_allocator_v2::pages_set(
        {base_ppn << page_space_4k::pg_size_log2,
         pgcount << page_space_4k::pg_size_log2},
        page_state_t::free);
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
    /* init 的窗是 [0, dram_top) 整段铺开（phase_3a 的 init_table），
     * PHYACC_VA 是纯加法；与 platform_dma_alloc 的取 va 同一条路径。 */
    return reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
}

const phys_window_env_t g_window_env = {nullptr, &env_ram_va};

/* ─────────────── 堆（FS 专用，页分配器托管）───────────────
 * 为什么不再用 g_init_heap：FS 的堆需求由**盘面数据量**决定，不能和 init
 * 主堆抢固定预算。真实脏卷的 fr 快照可达数万条；两棵 RBTree 节点 ≈ 96 B/条，
 * 46,258 条 ≈ 4.4 MiB，再加常驻位图 640 KiB + 快照缓冲 724 KiB + iplane，
 * 2 MiB 的 init 堆必爆（2026-11-19 实测：#UD @ operator new trap）。
 *
 * 做法：向 page_allocator_v2 要 32 MiB 连续页（state=dma，不再被它发放），
 * 用 init_heap_v3 的算法在其上建第二个堆；env->heap 指向它。
 * **不动 init.ld**：init 的 2 MiB 主堆继续服务其余 init 逻辑，两者互不挤占。
 *
 * 容量依据：fr 硬上限（4096 块快照 ≈ 1M 条）理论上要 ~100 MiB；32 MiB 覆盖
 * ~30 万条，远超当前真实脏卷（4.6 万条）。超限时 insert 返回 false，
 * 挂载失败且盘面一位不改——不会踩内存、不会假成功。
 */
constexpr uint64_t kFsHeapBytes        = 32ull << 20;
constexpr uint64_t kFsHeapBitmapBytes  = kFsHeapBytes / 8 / 8;  /* 1 bit = 8B */
alignas(64) uint8_t g_fs_heap_bitmap[kFsHeapBitmapBytes];
init_heap g_fs_heap;
bool      g_fs_heap_ready = false;
phyaddr_t g_fs_heap_pa    = 0;
uint64_t  g_fs_heap_pages = 0;

bool fs_heap_bringup()
{
    if (g_fs_heap_ready) return true;

    const uint64_t pages = kFsHeapBytes >> 12;
    const phyaddr_t pa = page_allocator_v2::free_ram_explore(pages, 12);
    if (pa == 0) return false;
    /* 标记为 dma：这块内存由 FS 堆独占，page_allocator 不得再发出去 */
    if (page_allocator_v2::pages_set({pa, pages << 12}, page_state_t::dma) != 0)
        return false;

    auto* va = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    g_fs_heap.linktime_init((vaddr_t)(uintptr_t)va, (uint32_t)kFsHeapBytes,
                            (vaddr_t)(uintptr_t)g_fs_heap_bitmap);
    g_fs_heap_pa    = pa;
    g_fs_heap_pages = pages;
    g_fs_heap_ready = true;
    return true;
}

/**
 * 返还 FS 堆的物理页（init 世界在 sink 收尾时调用一次）。
 *
 * 为什么必须显式 teardown：page_allocator_v2 的页状态账本**跨世界交接**
 * （init → kernel 的 all_pages_arr 是同一份物理内存的表）。FS 堆页如果一直
 * 挂在 dma 态，kernel 接班后这 32 MiB 永远不可用；必须先归还成 free。
 *
 * 返还前置条件：堆内分配必须已全部归还（entity 析构顺序保证这一点）。
 * 仍有残留就**不返还**——把仍被引用的页交给 page_allocator 是直接踩内存，
 * 宁可这 32 MiB 漏在 dma 态，也不制造二次故障。
 */
void fs_heap_teardown_impl()
{
    if (!g_fs_heap_ready) return;

    const uint64_t used = (uint64_t)g_fs_heap.total_size() - g_fs_heap.free_bytes();
    if (used != 0) {
        rfs::platform_log("ravenfs heap: teardown 发现 %lu B 未归还，保留 %lu 页不返还",
                          (unsigned long)used, (unsigned long)g_fs_heap_pages);
        return;
    }

    (void)page_allocator_v2::pages_set(
        {g_fs_heap_pa, g_fs_heap_pages << 12}, page_state_t::free);
    /* 一行凭证：账本已交还给下一个世界（kernel 的 all_pages_arr 接班）。 */
    rfs::platform_log("ravenfs heap: 归还 %lu 页到 page_allocator_v2",
                      (unsigned long)g_fs_heap_pages);
    g_fs_heap_pa    = 0;
    g_fs_heap_pages = 0;
    g_fs_heap_ready = false;
}

void* heap_alloc_aligned(uint64_t size, uint8_t align_log2)
{
    if (size == 0) return nullptr;
    if (size > 0xFFFFFFFFull) return nullptr;      /* init_heap 尺寸域是 u32 */
    /* init_heap 的 align_require_log2 上限 15（32 KiB）。超出的请求**返回
     * nullptr** 而不是悄悄降级——降级会给出不满足调用方要求的指针。 */
    if (align_log2 > 15) return nullptr;
    if (!fs_heap_bringup()) return nullptr;

    alloc_flags_t flags = default_flags;
    flags.align_require_log2 = align_log2;
    return g_fs_heap.alloc((uint32_t)size, flags);
}

void* env_heap_alloc(void* /*ctx*/, uint64_t size)
{
    return heap_alloc_aligned(size, 3);            /* 8B，堆的默认对齐 */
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
    if (ptr == nullptr || !g_fs_heap_ready) return;
    (void)g_fs_heap.free(ptr);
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

/* 外部链接的收尾入口（匿名 namespace 里的实现只在本 TU 可见）。
 * sink 在 entity 析构之后调用一次，见 rfs_platform.h。 */
void fs_heap_teardown()
{
    fs_heap_teardown_impl();
}

const rfs_env_t* env()
{
    /* 表是常量初始化，无全局构造函数；env() 不做懒初始化。 */
    return &g_rfs_env;
}

} // namespace rfs
