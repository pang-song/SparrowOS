#pragma once
// ════════════════════════════════════════════════════════════════════════
// fpu_switch.h — 每任务 xstate 的切换 / #NM 懒分配 / 退出回收（0.1.0 WP2-WP4）
//
// 契约来源：
//   Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §2.2 / §2.3 / §5
//   Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md §5.2–§5.6
//
// 三条不变量（storage draft §5.3）：
//   I1 任务状态只可能在两处：它的内核区，或当前 CPU 的寄存器；
//   I2 用过 FPU 的任务切出时状态必须已落到它的区（迁移安全）；
//   I3 内核任何时刻 CR0.TS=1，除非正在运行一个已把状态装入寄存器的用户任务。
//
// 只有 switch_in / switch_out / nm_restore 写 CR0.TS（boot 模板生成除外）。
// 本文件所有函数全程 GPR-only（xsave/xrstor 的操作数是内存区，不是向量
// 寄存器），不分配除 nm_restore 之外的任何内存。
// ════════════════════════════════════════════════════════════════════════

#include <stdint.h>

class task;

namespace fpu {

// 切出：把 prev 用过 FPU 的状态落到它的区，然后无条件 CR0.TS=1。
// 调用上下文：关中断、提交栈上（或等价的热路径），禁止堆分配。
void switch_out(task* prev);

// 切入：next 有区就 XRSTOR 并 CR0.TS=0；否则只 CR0.TS=1（首条 FPU 指令走 #NM）。
// 发现「有区却 TS==0」＝重复恢复 / 漏切出，panic 留证（0.1.0 这是 bug）。
void switch_in(task* next);

// #NM 用：必要时分配区 + 模板重灌 + XRSTOR + CR0.TS=0。
// 返回 false = 分配失败（由 #NM 走斩杀，不 panic 整机）。
// 分配只在 area == nullptr 时发生（每个任务恰好一条 lazy alloc 日志）。
bool nm_restore(task* t);

// 退出路径：整区置零 → 回 slab → 字段置空。必须在 delete t->uctx 之前调用。
void free_task_area(task* t);

} // namespace fpu
