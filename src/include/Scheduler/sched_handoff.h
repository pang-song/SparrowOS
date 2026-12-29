#pragma once
/**
 * sched_handoff.h —— 跨核 handoff 安全登记 + 调度不可重入门
 *
 * 背景（见 Docs/Debug/WRAITH/WRAITH_multischedule_review.md 与 Docs/Debug/WRAITH/WRAITH_static_review.md）：
 *   样本 w13 `0x2C700` / wh02 双核同爆 / wl02 `this=0` 能够被同一机制一次解释：
 *   「阻塞/退出者已经把自己的状态发布出去（blocked/zombie），但它还没真正切离本核的
 *     内核栈时，另一个核通过唤醒 + sched() 跨核偷取，把同一个 task（=同一片物理栈）
 *     恢复执行」→ 同一片栈被两核同时压栈。
 *
 * 本头提供三件最小、可独立回退的登记/门，供修复 F3/F4/F5 使用。收归工程跳 1
 * （Docs/Sched/each_cpu_sched_cmplx_draft.md）起，这三件登记 + 核数快照的**宿主
 * 统一为每核结构体 `each_cpu_sched_cmplx`**（定义与访问器见
 * Scheduler/each_cpu_sched_cmplx.h），本头只留交接侧的函数声明：
 *   · 每核 running —— [FIX-F4 / MS-1/2/4/5] 「某核当前占用哪片任务栈」的登记。
 *        sched() 完成交接时写入；只要一个 task 仍在任一核的该登记里，就视为「还在跑」。
 *   · 每核 leaving —— [FIX-H1] 「某核正在离开哪片栈」：sched() 决定换栈之后、
 *        真正在每核提交栈上完成发布之前，prev 仍占着本核旧栈（iret 帧与 sched 局部都在上面）。
 *        判定「task 是否仍占某片栈」必须同时看 running 与 leaving。
 *   · 每核 in_sched —— [FIX-F3 / MS-2/14] 每核「正在调度」门，使 resched 不可重入。
 *   · 核数快照 g_each_cpu_sched_cmplx_ncpu（取代旧 g_sched_ncpu）—— 跨核扫描的上界。
 *
 * 纪律：
 *   · 全部为「自持」的原子标量读写（对齐的指针/字节），不跨「飞走」的 iretq 持锁；
 *   · 这些登记由 sched()/交接点更新，此处只做读取与初始化；
 *   · 观测/判定函数只读，不改任何调度状态；
 *   · 本核热路径一律 each_cpu_self()（GS 槽 6），跨核扫描一律 each_cpu_at(i)
 *     （上界 = g_each_cpu_sched_cmplx_ncpu，越界 0 容忍直接 panic）。
 *
 * 依据：Docs/Debug/WRAITH/WRAITH_multischedule_review.md §0/§4.1/§4.3/§6；WRAITH_static_review.md §2.A/§2.B。
 */
#include "abi/base_types.h"

class task;

// 在 BSP 起 AP / 首次调度之前调用一次：FPA 精确分配每核结构体数组、逐核
// placement new、回填提交栈领地，并记下核数快照（无 free 路径，不支持热插拔）。
void sched_handoff_init();

// 返回 task 当前被登记在哪个核上执行；未在任何核上执行返回 -1。
// [FIX-H1] 同时查每核 leaving：正在离开本核栈的任务仍算「在核上」，
//          回收者不得在此时释放它的栈（否则就是栈 UAF）。
int sched_owner_cpu(const task* t);

// t 是否登记在「除 self_cpu 之外的某个核」上执行（= 仍在别核栈上，含「正在离开」）。
bool sched_running_off_cpu(const task* t, u32 self_cpu);
