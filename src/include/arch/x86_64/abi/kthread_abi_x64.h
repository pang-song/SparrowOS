#pragma once
#include "abi/base_types.h"
#include "arch/x86_64/abi/pt_regs.h"

class task;

// x86_64 架构侧 kthread ABI 入口声明（带 x64 中断帧 / 用户帧参数）。
// 业务层不应为了这些声明被迫包含 pt_regs.h；需要调用本层入口的架构代码
// 与用户态 syscall wrapper 显式包含本头文件。
extern "C" {
// 用户 task 的 class-2 nanosleep：传用户帧，按 CS.RPL 分流保存到 uctx；
// 永不返回（返回 = 调度器在 blocked 路径上折返，就地 panic）。
[[noreturn]] void user_task_sleep_hres(task* t, x64_standard_context_v2* frame, u64 us);
// [FIX-F3 / MS-2/14] 取消 [[noreturn]]：每核调度门命中时 resched 会直接返回。
void resched(x64_standard_context_v2* frame);
// raw #PF body → uctx：把已冻结的 ring3 现场存进 task->uctx 并切换 choose。
void save_user_frame_to_uctx(task* task_ptr, x64_standard_context_v2* frame);
}

// 架构保存原语（实现在 src/scheduler/kthread_interfaces.cpp；表内 wrapper 与
// 唤醒/抢占路径共用）。
void kthread_common_save(x64_standard_context_v2* frame, bool expect_running, task* task_ptr);
