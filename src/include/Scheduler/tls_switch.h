#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * Scheduler/tls_switch.h — 逐 task 用户 FS/GS base 的切换（0.1 TLS）
 *
 * 依据：Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §3 / §8。
 *
 * 与 fpu::switch_out / switch_in 同一交接点（sched_commit_publish）：
 *   · switch_out(prev)：把 prev **活值**存回 prev->uctx；
 *   · switch_in(next) ：把 next->uctx 的值装进 MSR。
 *
 * 为什么 switch_out 读活值而不是信任 uctx->fs_base / gs_base：
 *   用户态拿到 CR4.FSGSBASE 后可以自己 WRFSBASE/WRGSBASE，内核缓存会过期。
 *   本实验里 FSGSBASE 未开，但纪律先立住（§5.3）。
 *
 * 内核态下「用户 GS base」的位置（swapgs 之后）：
 *   IA32_GS_BASE        = 内核 per-CPU base（%gs 正常访问 GS 复合体）
 *   IA32_KERNEL_GS_BASE = 当前用户任务的 GS base  ← 唯一正确读写对象
 * FS 没有 swapgs，IA32_FS_BASE 在内核态就是用户的。
 * ──────────────────────────────────────────────────────────────────────── */

struct task;

namespace tls {

void switch_out(task* prev);
void switch_in(task* next);

}  // namespace tls
