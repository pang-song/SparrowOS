/* ════════════════════════════════════════════════════════════════════════
 * exc_stats.cpp — 每 CPU 硬件异常计数（v0.0.0.2）
 *
 * 见 include/arch/x86_64/Interrupt_system/exc_stats.h 的契约。
 * 纪律：
 *   · 计数路径在异常入口（IF=0），只做数组自增，不加锁、不分配、不打印；
 *   · 数组落 .bss（静态零初始化），无全局构造函数；
 *   · 越界 CPU / 向量号静默丢弃：计数是旁路，不能把异常入口变成新的故障源。
 * ════════════════════════════════════════════════════════════════════════ */

#include "arch/x86_64/Interrupt_system/exc_stats.h"

#include "arch/x86_64/cpuid_intel.h"   // fast_get_processor_id()

namespace excstats {

cpu_stats_t g_cpu[MAX_PROCESSORS_COUNT] = {};

void count(uint8_t vec, bool from_user)
{
    if (vec >= VECTOR_COUNT) return;
    const uint32_t cpu = fast_get_processor_id();
    if (cpu >= MAX_PROCESSORS_COUNT) return;

    ++g_cpu[cpu].count[vec];
    if (from_user) ++g_cpu[cpu].user_count[vec];
}

void record_user_kill(uint64_t tid, uint8_t vec, uint64_t errcode,
                      uint64_t rip, uint64_t cr2)
{
    if (vec >= VECTOR_COUNT) return;
    const uint32_t cpu = fast_get_processor_id();
    if (cpu >= MAX_PROCESSORS_COUNT) return;

    cpu_stats_t& s = g_cpu[cpu];
    s.last_tid     = tid;
    s.last_vector  = vec;
    s.last_errcode = errcode;
    s.last_rip     = rip;
    s.last_cr2     = cr2;
    /* 最后自增：读者看到 user_kills 变化时，现场字段已经写完。 */
    ++s.user_kills;
}

const char* vector_name(uint8_t vec)
{
    switch (vec) {
    case 0:  return "DE";
    case 1:  return "DB";
    case 2:  return "NMI";
    case 3:  return "BP";
    case 4:  return "OF";
    case 5:  return "BR";
    case 6:  return "UD";
    case 7:  return "NM";
    case 8:  return "DF";
    case 9:  return "CSO";
    case 10: return "TS";
    case 11: return "NP";
    case 12: return "SS";
    case 13: return "GP";
    case 14: return "PF";
    case 16: return "MF";
    case 17: return "AC";
    case 18: return "MC";
    case 19: return "XM";
    case 20: return "VE";
    case 21: return "CP";
    default: return "?";
    }
}

void reset()
{
    /* 原始字节区（per-CPU 计数槽），不是需要构造的对象。 */
    __builtin_memset(g_cpu, 0, sizeof g_cpu);
}

}  // namespace excstats
