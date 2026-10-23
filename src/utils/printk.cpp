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
//
// 另含 kout 下线后的两个替代原语：
//   · kurd_to_text / printk_kurd —— KURD_t 结构化解码（迁移自 kout::operator<<(KURD_t)）；
//   · panic_printk / panic_printk_kurd —— panic 旁路：不取锁，落环 + GOP 同步上屏。
// ════════════════════════════════════════════════════════════════
#include "log/printk.h"
#include "log/init_printk.h"      // kernel_ring() → 继承环句柄 g_ring
#include "kcirclebufflogMgr.h"     // DmesgRingBuffer_v2 / log_record_head_compressed
#include "console/textConsole.h"   // panic 旁路上屏（GOP 文本）

namespace klog
{

namespace
{
// 串行化对继承环的写入。刻意【独立于环句柄】：环未 bringup（kernel_ring()==null）
// 时仍要能安全出入临界区，故不能拿环自身的 lock（那时无环可锁）。
spinlock_cpp_t g_printk_lock;

// ── KURD_t 字段名表（等价旧 kout 的 __print_* / defalut_KURD_module_interpator）──
const char* level_name(uint8_t v)
{
    switch (v) {
        case level_code::INVALID: return "INVALID";
        case level_code::INFO:    return "INFO";
        case level_code::NOTICE:  return "NOTICE";
        case level_code::WARNING: return "WARNING";
        case level_code::ERROR:   return "ERROR";
        case level_code::FATAL:   return "FATAL";
        default:                  return "unknown";
    }
}

const char* result_name(uint8_t v)
{
    switch (v) {
        case result_code::SUCCESS:                 return "SUCCESS";
        case result_code::SUCCESS_BUT_SIDE_AFFECTS:return "SUCCESS_BUT_SIDE_AFFECTS";
        case result_code::PARTIAL_SUCCESS:         return "PARTIAL_SUCCESS";
        case result_code::FAIL:                    return "FAIL";
        case result_code::RETRY:                   return "RETRY";
        case result_code::FATAL:                   return "FATAL";
        default:                                   return "unknown";
    }
}

const char* domain_name(uint8_t v)
{
    switch (v) {
        case err_domain::INVALID:     return "INVALID";
        case err_domain::CORE_MODULE: return "CORE_MODULE";
        case err_domain::ARCH:        return "ARCH";
        case err_domain::USER:        return "USER";
        case err_domain::HYPERVISOR:  return "HYPERVISOR";
        case err_domain::OUT_MODULES: return "OUT_MODULES";
        case err_domain::FILE_SYSTEM: return "FILE_SYSTEM";
        case err_domain::HARDWARE:    return "HARDWARE";
        default:                      return "unknown";
    }
}

const char* module_name(uint8_t v)
{
    switch (v) {
        case module_code::INVALID:        return "INVALID";
        case module_code::MEMORY:         return "MEMORY";
        case module_code::SCHEDULER:      return "SCHEDULER";
        case module_code::INTERRUPT:      return "INTERRUPT";
        case module_code::FIRMWARE:       return "FIRMWARE";
        case module_code::VFS:            return "VFS";
        case module_code::VMM:            return "VMM";
        case module_code::INFRA:          return "INFRA";
        case module_code::DEVICE:         return "DEVICES";
        case module_code::DEVICES_CORE:   return "DEVICES_CORE";
        case module_code::HARDWARE_DEBUG: return "HARDWARE_DEBUG";
        case module_code::USER_KERNEL_ABI:return "USER_KERNEL_ABI";
        case module_code::TIME:           return "TIME";
        case module_code::PANIC:          return "PANIC";
        default:                          return "unknown";
    }
}

struct text_out {
    char*    b;
    uint32_t cap;
    uint32_t n;
    void ch(char c) { if (n < cap) b[n] = c; ++n; }
    void str(const char* p) { if (!p) p = "(null)"; for (; *p; ++p) ch(*p); }
    void hex8(uint8_t v) {
        static const char H[] = "0123456789ABCDEF";
        if (v < 16) { ch(H[v]); }
        else        { ch(H[v >> 4]); ch(H[v & 0xF]); }
    }
};
}  // namespace

uint32_t kurd_to_text(char* buf, uint32_t cap, const KURD_t& k)
{
    text_out o{buf, cap, 0};
    o.str("[level:");       o.str(level_name(k.level));    o.ch(']');
    o.str("[result:");      o.str(result_name(k.result));  o.ch(']');
    o.str("[err_domain:");  o.str(domain_name(k.domain));  o.ch(']');
    o.str("[module_code:"); o.str(module_name(k.module_code)); o.ch(']');
    o.str("[event:0x");     o.hex8(k.event_code);          o.ch(']');
    if (cap) buf[(o.n < cap) ? o.n : (cap - 1)] = '\0';
    return o.n;
}

void printk_kurd(const KURD_t& k)
{
    char b[192];
    kurd_to_text(b, (uint32_t)sizeof(b), k);
    printk(k.level ? k.level : (uint8_t)level_code::INFO, "%s", b);
}

void panic_printk(const char* fmt, ...)
{
    char buf[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    uint64_t res = vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);
    uint32_t n = (uint32_t)(res & 0xFFFFFFFFu);
    if (n == 0) return;

    // panic：其他核已冻结，单写者，【刻意不取锁】（持锁即死）。
    DmesgRingBuffer_v2* ring = kernel_ring();
    if (ring) {
        ring->record_add((uint16_t)n, (uint8_t)level_code::FATAL);
        ring->putsk(buf, (uint16_t)n);
    }
    // GOP 文本同步上屏（PutString 为同步直写，无锁）。
    if (textconsole_GoP::Ready()) {
        textconsole_GoP::PutString(buf, (uint64_t)n);
        textconsole_GoP::PutChar('\n');
    }
}

void panic_printk_kurd(const KURD_t& k)
{
    char b[192];
    kurd_to_text(b, (uint32_t)sizeof(b), k);
    panic_printk("%s", b);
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
