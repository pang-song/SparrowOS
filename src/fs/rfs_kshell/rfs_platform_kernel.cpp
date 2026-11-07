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

#include "init/ravenfs/rfs_platform.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "log/vprintkv2.h"
#include "log/printk.h"
#include "ktime.h"
#include "arch/x86_64/core_hardwares/rtc.h"      // macro_tm_to_epoch_sec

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

} // namespace rfs
