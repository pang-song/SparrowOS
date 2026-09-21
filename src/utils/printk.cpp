// ════════════════════════════════════════════════════════════════
// printk.cpp — kernel.elf runtime 日志面层（ring-only，显式 level arg0）
//
// 参照 init_printk（src/utils/init_printk.cpp）：同一 formatter（klog::vprintkv2）、
// 同一条继承环（kernel_ring() → g_ring）。差别只在：
//   · level 作为 arg0 显式传入（写进环记录头的 level 字段）；
//   · 后端【只向 g_ring 落账】——无 UART / GOP 广播（那是 boot 面层 init_printk 的事）；
//   · runtime 有并发：写环临界区必须 irq-save —— 先 interrupt_guard 关中断，
//     再 spinlock guard 上锁（NVMe AER 等 IRQ 上下文也会调 printk）。
// 单行上限 = klog::LOG_LINE_MAX（随 util/vprintkv2.h 双向共用）。
// ════════════════════════════════════════════════════════════════
#include "util/printk.h"
#include "util/init_printk.h"      // kernel_ring() → 继承环句柄 g_ring
#include "kcirclebufflogMgr.h"     // DmesgRingBuffer_v2 / log_record_head_compressed

namespace klog
{

namespace
{
// 串行化对继承环的写入。刻意【独立于环句柄】：环未 bringup（kernel_ring()==null）
// 时仍要能安全出入临界区，故不能拿环自身的 lock（那时无环可锁）。
spinlock_cpp_t g_printk_lock;
}

void printk(level_t level, const char* fmt, ...)
{
    // 1) 唯一 formatter：纯内存变换，无锁/无分配/无浮点（可在 IRQ / early / panic 共用）。
    char buf[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    uint64_t res = vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n = (uint32_t)(res & 0xFFFFFFFFu);   // body 字节数（不含结尾 NUL）
    if (n == 0) return;

    DmesgRingBuffer_v2* ring = kernel_ring();

    // 2) 落地临界区（irq-save + 并发安全）：先关中断，再上锁。
    //    这样同核不会「线程持锁 → IRQ 里 printk → 同核自旋死」，异核也不会并发写环。
    {
        interrupt_guard                g;
        spinlock_interrupt_about_guard l(g_printk_lock);

        if (ring)
        {
            log_record_head_compressed h =
                ring->record_add((uint16_t)n, (uint8_t)level);
            ring->putsk(buf, (uint16_t)n);
            // ring-only：ts/seq 由 record_add 写进记录头，runtime 无文本广播消费它们。
            (void)h;
        }
    }
}

}  // namespace klog
