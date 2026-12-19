#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/user_obs.h — 观测账本的计费 helper（header-only，无额外链接依赖）
 *
 * 使用方：
 *   · user/syscall.cpp            —— syscall 次数 / rdtsc / nr 位图
 *   · Interrupts/exceptions_handler.cpp —— ring3 #PF 进入
 *   · Interrupts/ummu_fault_terminal.cpp —— resolved / killed
 *   · ummu/ummu.cpp               —— anon 页分配 / 释放计费
 *   · user/proc_report.cpp        —— wait 收尸前打印
 *
 * 取「当前进程」走 GS 里的 PROCESSOR_NOW_RUNNING_TASK_GS_INDEX。teardown 在
 * kshell 会话线程里跑，此时取不到用户 process（uctx==nullptr）→ 匿名页释放
 * 不回扣，正好符合「reap 打印在 release 之前」的口径。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "Scheduler/obs.h"
#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "abi/usercall_abi.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"   /* read_gs_u64 */

inline uint64_t obs_rdtsc()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

inline task* obs_current_task()
{
    const uint64_t raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    return reinterpret_cast<task*>(static_cast<uintptr_t>(raw));
}

inline process* obs_current_process()
{
    task* t = obs_current_task();
    if (t == nullptr || t->uctx == nullptr) return nullptr;
    return t->uctx->proc;
}

inline void obs_note_syscall(task* t, uint64_t nr)
{
    if (t == nullptr) return;
    ++t->obs.syscall_count;
    if (nr < OBS_NR_MAX) {
        t->obs.nr_bitmap_printed_0_127[nr >> 6] |= 1ull << (nr & 63ull);
    }
}

inline void obs_note_syscall_cycles(task* t, uint64_t cycles)
{
    if (t == nullptr) return;
    t->obs.syscall_cycles += cycles;
}

inline void obs_note_pf(task* t)
{
    if (t != nullptr) ++t->obs.pf_count;
}

inline void obs_note_pf_resolved(task* t)
{
    if (t != nullptr) ++t->obs.pf_resolved;
}

inline void obs_note_pf_killed(task* t)
{
    if (t != nullptr) ++t->obs.pf_killed;
}

inline void obs_anon_alloc(process* p, uint64_t pages)
{
    if (p == nullptr || pages == 0) return;
    mem_obs& m = p->mem;
    m.anon_pages_cur += pages;
    m.anon_pages_total += pages;
    if (m.anon_pages_cur > m.anon_pages_peak) m.anon_pages_peak = m.anon_pages_cur;
}

inline void obs_anon_free(process* p, uint64_t pages)
{
    if (p == nullptr || pages == 0) return;
    mem_obs& m = p->mem;
    m.anon_pages_freed += pages;
    if (m.anon_pages_cur >= pages) m.anon_pages_cur -= pages;
    else m.anon_pages_cur = 0;
}

inline bool obs_nr_hit(const task_obs& o, uint64_t nr)
{
    if (nr >= OBS_NR_MAX) return false;
    return (o.nr_bitmap_printed_0_127[nr >> 6] & (1ull << (nr & 63ull))) != 0;
}

/* 把关心的调用号映射成稳定的功能位，供脚本 grep `feat=`。 */
inline uint64_t obs_feature_mask(const task_obs& o)
{
    uint64_t m = 0;
    if (obs_nr_hit(o, LINUX_NR_MMAP))      m |= OBS_FEAT_MMAP;
    if (obs_nr_hit(o, LINUX_NR_MUNMAP))    m |= OBS_FEAT_MUNMAP;
    if (obs_nr_hit(o, LINUX_NR_MPROTECT))  m |= OBS_FEAT_MPROTECT;
    if (obs_nr_hit(o, LINUX_NR_BRK))       m |= OBS_FEAT_BRK;
    if (obs_nr_hit(o, LINUX_NR_NANOSLEEP)) m |= OBS_FEAT_NANOSLEEP;
    if (obs_nr_hit(o, LINUX_NR_EXIT))      m |= OBS_FEAT_EXIT;
    return m;
}
