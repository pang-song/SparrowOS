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

} // namespace rfs
