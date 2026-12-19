#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/obs.h — 每任务 / 每进程的内核观测账本（POD，无依赖）
 *
 * 定位：只放数据结构与常量，不放行为。task / process 直接内嵌；
 *       计费与打印在 user/user_obs.h + user/proc_report.cpp。
 *
 * 为什么不做成 u_ctx_t 的字段：u_ctx_t 是「被调度器保存/恢复的用户 CPU
 * 现场」，会计数器不是上下文；且收尸打印发生在任务不再运行时，必须活到
 * reaper 之前。观测账本属于 task（syscall / #PF）与 process（匿名页）。
 *
 * 溢出：全部 u64，按「每任务一生」的量级不会溢出；不做饱和处理。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

/* 调用号位图覆盖 [0, OBS_NR_MAX)。0x1100 覆盖公开 nr（<256）与
 * 私有 nr（0x1000..0x10FF）；将来私有 nr 扩张时同步放大这个常量。 */
inline constexpr uint32_t OBS_NR_MAX   = 0x1100;
inline constexpr uint32_t OBS_NR_WORDS = OBS_NR_MAX / 64;   /* 68 */

/* 观测的功能位（reap 日志的 feat=）。稳定号码，脚本可直接断言。 */
enum obs_feature_bit : uint64_t {
    OBS_FEAT_MMAP      = 1ull << 0,
    OBS_FEAT_MUNMAP    = 1ull << 1,
    OBS_FEAT_MPROTECT  = 1ull << 2,
    OBS_FEAT_BRK       = 1ull << 3,
    OBS_FEAT_NANOSLEEP = 1ull << 4,
    OBS_FEAT_EXIT      = 1ull << 5,
};

/* 每 task：系统调用 / #PF 观测。 */
struct task_obs {
    uint64_t syscall_count    = 0;   /* 进入 dispatcher 的次数（含 exit / 不返回调用） */
    uint64_t syscall_cycles   = 0;   /* rdtsc 累计，advisory；不返回调用不计 */
    uint64_t pf_count         = 0;   /* 进入 priv shadow 的 ring3 #PF 次数 */
    uint64_t pf_resolved      = 0;   /* resume_user 的次数 */
    uint64_t pf_killed        = 0;   /* handler 判决斩杀（kill_current）的次数 */
    uint64_t shadow_count     = 0;   /* class 1 SHADOW 系统调用进入 priv_stack 的次数 */
    /* 全量覆盖 [0, OBS_NR_MAX)；对外 obs 日志只打印其中 [0,127] 子集（nr0/nr1）。
     * 字段名显式标明外部可见的是前 128 个调用的子集；行为与输出格式不变。 */
    uint64_t nr_bitmap_printed_0_127[OBS_NR_WORDS] = {};   /* nr -> bit */
};

/* 每 process：匿名内存账本。cur 在进程存活期间的分配/释放里维护；
 * teardown 由 reaper 释放时不再回扣（reap 打印在释放之前）。 */
struct mem_obs {
    uint64_t anon_pages_cur   = 0;   /* 当前驻留的 anon 页（本进程口径） */
    uint64_t anon_pages_peak  = 0;   /* 峰值 */
    uint64_t anon_pages_total = 0;   /* 累计分配页 */
    uint64_t anon_pages_freed = 0;   /* 累计释放页（进程存活期间） */
};
