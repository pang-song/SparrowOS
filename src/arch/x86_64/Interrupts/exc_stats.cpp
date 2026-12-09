/* ════════════════════════════════════════════════════════════════════════
 * exc_stats.cpp — 每 CPU 硬件异常计数（v0.0.0.2）
 *
 * 见 include/arch/x86_64/Interrupt_system/exc_stats.h 的契约。
 * 纪律：
 *   · 计数路径在异常入口（IF=0），只做数组自增，不加锁、不分配、不打印；
 *   · 计数槽住在每核 gs_complex_t::exc_stats（无全局数组、无构造函数）；
 *   · 越界向量号静默丢弃：计数是旁路，不能把异常入口变成新的故障源。
 * ════════════════════════════════════════════════════════════════════════ */

#include "arch/x86_64/Interrupt_system/exc_stats.h"

#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/mem_init.h"      // conjucnt_GSs

extern uint32_t logical_processor_count;

namespace excstats {

void count(uint8_t vec, bool from_user)
{
    if (vec >= VECTOR_COUNT) return;
    exc_stats_t& s = get_gs_base()->exc_stats;

    ++s.count[vec];
    if (from_user) ++s.user_count[vec];
}

void record_user_kill(uint64_t tid, uint8_t vec, uint64_t errcode,
                      uint64_t rip, uint64_t cr2)
{
    if (vec >= VECTOR_COUNT) return;
    exc_stats_t& s = get_gs_base()->exc_stats;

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
    for (uint32_t p = 0; p < logical_processor_count; ++p) {
        gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() +
                                           p * GS_COMPLEX_STRIDE);
        __builtin_memset(&cx->exc_stats, 0, sizeof cx->exc_stats);
    }
}

}  // namespace excstats
