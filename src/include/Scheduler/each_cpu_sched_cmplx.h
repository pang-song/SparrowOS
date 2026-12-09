#pragma once
/**
 * each_cpu_sched_cmplx.h —— 每核调度域结构体（收归工程 跳 1）
 *
 * 设计权威：Docs/Sched/each_cpu_sched_cmplx_draft.md（设计方 2026-12-09 定稿）
 *
 * 目标：把「调度器业务」的每核状态从「4096 定长 .bss 标量数组 + 各自独立的
 * FPA 数组 + 散落指针」收归成一个每核大结构体数组
 * `g_each_cpu_sched_cmplx[logical_processor_count]`：
 *   · FPA 精确页分配（BUDDY_ALLOC_EXACT）+ 主窗口 PHYACC_VA 直接访问，
 *     不登记独立 VM 区间（与 NVMe DMA 数组同源）；
 *   · **内核生命周期、永不释放、明确不支持 CPU 热插拔** —— 没有 free 路径
 *     不是漏了释放，是设计如此；
 *   · 本头只声明：不新增 .cpp、不动 CMake；实现在 per_processor_scheduler.cpp。
 *
 * 收归跳 1 收 commit / running / leaving / in_sched 与核数快照；
 * 收归跳 2 收 sched 成员（溶解原每核调度器数组，get_other_scheduler()
 * 收口到 each_cpu_at() 的 0 容忍上界）—— 结构体至此是草案 §2 的完整形态。
 *
 * GS 槽：EACH_CPU_SCHED_CMPLX_GS_INDEX（=6），写入点只有 kinit.cpp 的
 * BSP（kernel_start）与 AP（ap_init）两处；槽 5 PROCESSOR_SCHEDULER_GS_INDEX
 * 语义不变（仍是 per_processor_scheduler*，取证工具读 GS[5] 找调度器），
 * 跳 2 起其值取 &each_cpu_self().sched（与槽 6 同一结构体的两个视图）。
 */
#include <stdint.h>
#include "Scheduler/per_processor_scheduler.h"   // per_processor_scheduler / task / Ktemplats（成员类型）
#include "arch/x86_64/cpuid_intel.h"            // read_gs_u64（本核热路径取 GS 槽 6）
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"   // EACH_CPU_SCHED_CMPLX_GS_INDEX

class task;

// ═══════════════════════════════════════════════════════════════════════════
// 交接提交区 —— 发布动作必须在「已经不在 prev 的栈上」之后执行
// （背景样本 fx003..fx008 与完整推导见 per_processor_scheduler.cpp 的交接段注释）
//
// 本结构每核一份：帧放提交区，发布函数在独立提交栈上跑，最后从 frame iretq。
// 发布之后本核对旧栈零读写 ⇒ 新属主再怎么踩旧栈都踩不到交接数据。
// ═══════════════════════════════════════════════════════════════════════════
struct sched_commit_area {
    x64_standard_context_v2 frame;              // 必须是首字段：asm 直接用 &area 当帧指针
    // 发布专用栈：领地内每核 4 KiB 可用页；[stack_base-4K, stack_base) 是未映射的
    // guard page，栈向低处长、踩穿即 #PF（not-present），不会再静默改写 frame。
    // stack_top 是 asm 的 rsi（初始 rsp）。
    vaddr_t  stack_base;
    vaddr_t  stack_top;
    per_processor_scheduler* sched;             // 本核调度器（补投 prev 要拿 sched_lock）
    task*    prev;
    task*    to_run;
    uint32_t cpu;
    uint32_t need_publish;                      // prev && prev != to_run
    // [方案 C] 预先分配好的 ready_queue 节点：由 sched() 在 prev 的内核栈上、
    // 任何自旋锁之外、cli 之前准备好；publish 在 4 KiB 提交栈上只做链接，不再分配。
    // 未用掉时留作本核下一次的备用节点（提交栈上不 free：释放路径同样可能变深）。
    // 只由本核 sched()/publish 触碰。
    Ktemplats::list_doubly<task*>::node_handle* ready_spare;
};
// ⚠️ 禁止重排 sched_commit_area 内部字段：src/scheduler/yield.asm 的
//    sched_commit_and_iret 里 r12 = &area → mov rsp, r12，把 &area 直接当帧指针，
//    frame 必须仍在偏移 0。

// ═══════════════════════════════════════════════════════════════════════════
// 每核调度域结构体（溶解原每核调度器数组 + .bss 三标量数组 + g_sched_commit 数组 + g_sched_ncpu）
// ═══════════════════════════════════════════════════════════════════════════
struct each_cpu_sched_cmplx {
    // 收归跳 2：溶解原每核调度器数组的元素（原独立 FPA 数组，kinit 逐核
    // placement new + placed_init）。字段顺序按草案 §2：sched / commit /
    // running / leaving / in_sched —— sched 放首字段，commit 内部布局不受
    // 外层影响（frame 仍在 sched_commit_area 偏移 0，见下方 asm 注记）。
    // 含 spinlock / task idle / list_doubly（非平凡）⇒ 随外层一起真构造。
    per_processor_scheduler sched;
    sched_commit_area       commit;   // 溶解 g_sched_commit[pid]（FPA exact 分配）
    // [FIX-F4 / MS-1/2/4/5] 每核「当前正在执行的任务」：sched() 完成交接后，该核
    // 占用的那片内核栈的属主。0/null = 本核尚无登记（启动早期）。只要一个 task
    // 仍登记在任一核的 running 里，就视为「还在跑」。
    task* volatile          running;
    // [FIX-H1] 每核「正在离开的任务栈」：sched() 已决定切走，但本核还没切到每核
    // 提交栈、也还没发布。此期间 prev 的栈【仍被本核使用】（iret 帧 + sched 局部
    // 变量）。只有 sched_commit_publish() 在提交栈上跑完才会清空。
    task* volatile          leaving;
    // [FIX-F3 / MS-2/14] 每核「正在调度」门：next_task_with_routine()/resched()
    // 入口置位，提交切换（iretq 飞走）前清位；resched 见到置位即跳过（不嵌套）。
    volatile uint8_t        in_sched;
};

// .bss 只留一个指针 + 一个核数快照（取代 g_sched_commit / g_sched_ncpu）。
// 定义在 per_processor_scheduler.cpp；由 sched_handoff_init() 分配并填充。
extern each_cpu_sched_cmplx* g_each_cpu_sched_cmplx;
extern uint32_t g_each_cpu_sched_cmplx_ncpu;

// ── 访问器（实现在 per_processor_scheduler.cpp）────────────────────────────
// 本核热路径一律用 each_cpu_self()（GS 槽 6 → &g_each_cpu_sched_cmplx[pid]，
// 无索引、无边界判断）；跨核扫描用 each_cpu_at(i)，上界 = g_each_cpu_sched_cmplx_ncpu。
//
// each_cpu_at 越界 **0 容忍直接 panic**（设计方裁决 5）：不兜底、不降级、
// 不只记录 —— pid 来自 task::belonged_processor_id，可被踩坏，越界后原本会
// 写野内存，把「索引被踩」当场定性为真 bug，宁可 panic 也不静默损坏。
each_cpu_sched_cmplx& each_cpu_self();
each_cpu_sched_cmplx& each_cpu_at(uint32_t pid);
