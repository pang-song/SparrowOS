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

} // namespace rfs
