/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupts/ummu_fault_terminal.cpp
 *   — ummu/fault.h 的两个 terminal helper（#PF 上呼的唯一出口）
 *
 * resume：映射已建立 → 校验用户 iret → atomic_load() 单条 iretq 重试；
 * kill  ：判决失败 → 复用 0.0.0.2 终止语义（user_fault_kill_from_uctx）。
 *
 * 现场事实（vaddr / errcode / 归属链）来自 task->pf_ctx，用户寄存器现场
 * 在 task->uctx->xtd_ctx；本文件不伪造 raw frame。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/fault.h"

#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/Interrupt_system/user_fault.h"

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/per_processor_scheduler.h"   // get_self_scheduler

#include "boot/panic_v2.h"
#include "ummu/process_vm_table.h"              // USER_VA_ARENA_TOP
#include "log/printk.h"
#include "abi/os_error_definitions.h"           // kurd_get_raw
#include "user/user_obs.h"                      // #PF resolved / killed 观测

[[noreturn]] void ummu_fault_resume_user(const ummu_fault_ctx_t* ctx)
{
    task* t = (ctx != nullptr) ? ctx->t : nullptr;
    if (t == nullptr || t->uctx == nullptr) {
        panic_v2(nullptr,
                 "ummu_fault_resume_user: null task/uctx "
                 "[#PF resume without a user context]");
    }

    obs_note_pf_resolved(t);

    // 本 walk 结束：raw #PF body 递增的深度在此回收。
    if (t->fault_depth > 0) {
        t->fault_depth--;
    }

    // 从这里起不再接受中断：atomic_load() 只做 iretq，回用户后才重新开。
    asm volatile("cli" ::: "memory");

    const iret_complex_context& iret = t->uctx->xtd_ctx.core_ctx.idtctx.iret;
    const uint64_t rip = iret.rip;
    const uint64_t rsp = iret.rsp;
    const uint64_t cs  = iret.cs;
    const uint64_t ss  = iret.ss;

    // 只允许返回 ring3；且出口必须在用户 VA 窗口内。任何一条不满足都说明
    // uctx 已被踩坏 —— 不能把坏帧交给 iretq（会 #GP/#DF，丢掉现场归因）。
    if ((cs & 3ull) != 3ull || (ss & 3ull) != 3ull ||
        rip == 0 || rsp == 0 ||
        rip >= USER_VA_ARENA_TOP || rsp >= USER_VA_ARENA_TOP) {
        panic_v2(nullptr,
                 "ummu_fault_resume_user: bad user iret "
                 "(cs=%llx ss=%llx rip=%llx rsp=%llx)",
                 (unsigned long long)cs, (unsigned long long)ss,
                 (unsigned long long)rip, (unsigned long long)rsp);
    }

    t->choose = task::ctx_choose::u_ctx;
    t->atomic_load();   // u_ctx 分支：shift_addresSpace + idt_style_load，不返回

    panic_v2(nullptr,
             "ummu_fault_resume_user: atomic_load returned (rip=%llx)",
             (unsigned long long)rip);
}

[[noreturn]] void ummu_fault_kill_current(const ummu_fault_ctx_t* ctx, KURD_t why)
{
    if (ctx == nullptr) {
        panic_v2(nullptr,
                 "ummu_fault_kill_current: null ctx [#PF kill without context]");
    }

    task* t = ctx->t;
    obs_note_pf_killed(t);
    if (t != nullptr && t->fault_depth > 0) {
        t->fault_depth--;
    }

    pr_err("[USER-FAULT] why=0x%llx\n", (unsigned long long)kurd_get_raw(why));

    // #PF 恒有错误码；vec=14、cr2 有效。ctx->p 可能为空，
    // 由 from_uctx 统一判空并 panic。
    user_fault_kill_from_uctx("PF-user", ctx->t, 14, ctx->errcode,
                              ctx->vaddr, true);
}
