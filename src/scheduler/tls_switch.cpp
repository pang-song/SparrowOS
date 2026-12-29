// ════════════════════════════════════════════════════════════════════════
// tls_switch.cpp — 0.1 TLS：逐 task FS/GS base 的保存 / 恢复
//
// 依据：Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §3（MSR 语义）、
//       §8（切换纪律）。
//
// 调用点与 fpu::switch_out / switch_in 完全同址（sched_commit_publish）：
//   · switch_out 必须在「本核宣告 prev 已离核」之前 —— 否则收尸可能先释放
//     prev->uctx，而这里还在往它写；
//   · switch_in 必须在 to_run 已 set_running 之后 —— 目标 task 不会被收尸。
// 该函数运行在每核提交栈上：不分配、不加锁，只 rdmsr / wrmsr。
//
// FS/GS 各自只有一个写入口（本文件），避免 R1「SET_GS 写错 MSR」扩散。
// ════════════════════════════════════════════════════════════════════════

#include "abi/base_types.h"
#include "Scheduler/tls_switch.h"

#include "Scheduler/task.h"                              // task / u_ctx_t
#include "arch/x86_64/abi/msr_offsets_definitions.h"     // IA32_FS_BASE 等
#include "arch/x86_64/cpuid_intel.h"                     // rdmsr / wrmsr_func

namespace tls {

namespace {

inline u64 read_user_fs_base()
{
    return rdmsr(msr::syscall::IA32_FS_BASE);
}

inline u64 read_user_gs_base()
{
    // 内核态 swapgs 之后，用户 GS base 在 KERNEL_GS_BASE；GS_BASE 是内核
    // 每核 base。读错会直接破坏「用户 base 保存」且不报错（R1）。
    return rdmsr(msr::syscall::IA32_KERNEL_GS_BASE);
}

}  // namespace

void switch_out(task* prev)
{
    if (prev == nullptr || prev->uctx == nullptr) return;   // 内核线程不碰 MSR
    u_ctx_t* u = prev->uctx;
    u->fs_base = read_user_fs_base();
    u->gs_base = read_user_gs_base();
}

void switch_in(task* next)
{
    if (next == nullptr || next->uctx == nullptr) return;   // 内核线程不碰 MSR
    const u_ctx_t* u = next->uctx;
    // 无条件写：首次切入必须覆盖 init 阶段留下的内核 base（§8.3）。
    wrmsr_func(msr::syscall::IA32_FS_BASE, u->fs_base);
    wrmsr_func(msr::syscall::IA32_KERNEL_GS_BASE, u->gs_base);
}

}  // namespace tls
