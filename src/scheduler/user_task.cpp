/* ════════════════════════════════════════════════════════════════════════
 * scheduler/user_task.cpp — 用户任务上下文构造与目标核发布
 *
 * 2026-12-08 从 kthread_interfaces.cpp 拆出：该文件当时 891 行 / 28 个函数，
 * 混着 launch / save / block / wake / resched 五类原语。本文件只留
 * user_task_init / user_task_launch（与用户态 ABI 直接相关的一对）。
 *
 * 语义不变：填 ring3 iret 帧 + uctx（不碰 FPU / FS / GS / DR），
 * 然后 task_lock 置 ready + 目标核 sched_lock 入 ready_queue。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/task.h"
#include "Scheduler/process.h"

#include "memory/all_pages_arr.h"      // stack_alloc
#include "memory/memory_base.h"        // is_addr_kernel_address
#include "memory/kpoolmemmgr.h"        // ::operator new

#include "abi/os_error_definitions.h"
#include "abi/usercall_abi.h"                                // sparrow_thread_ctx / INIT rflags
#include "arch/x86_64/Interrupt_system/loacl_processor.h"   // U_cs_idx / U_ds_ss_idx
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"  // fred_support_catch_bit
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h" // USER_ABI_ENTER

namespace {

/* 与 kthread_interfaces.cpp 同值：SCHEDULER/KTHREADS 的空白 KURD。 */
static inline KURD_t kthreads_default_kurd()
{
    return KURD_t(0, 0, module_code::SCHEDULER, Scheduler::KTHREADS, 0, 0,
                  err_domain::CORE_MODULE);
}

}  // namespace

// v0.0.0：把 task 初始化成 ring3 用户执行流。
// 用户上下文只填 GPRs + iret 帧；FPU / FS / GS / DR 一律不碰（0.1 起再解禁）。
KURD_t user_task_init(task* t, process* p, uint64_t entry, uint64_t stack_top)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::task_launch_results::FAIL_REASONS;

    auto mkfail = [](uint16_t reason) -> KURD_t {
        KURD_t k = kthreads_default_kurd();
        k.result = result_code::FAIL;
        k.level = level_code::ERROR;
        k.event_code = Scheduler::KTHREADS_EVENTS::EVENT_CODE_TASK_LAUNCH;
        k.reason = reason;
        return k;
    };

    if (t == nullptr) return mkfail(fr::NULL_UCTX);
    if (p == nullptr || p->as == nullptr) return mkfail(fr::NULL_PROCESS);
    if (t->uctx != nullptr) return mkfail(fr::NULL_UCTX);

    // 内核栈：v0.0.0 先分配备用（syscall shadow / 未来懒分配要用）。
    if (!t->priv_stack_base) {
        KURD_t kurd;
        t->priv_stack_base = stack_alloc(&kurd, DEFAULT_PRIVSTACK_PGS_COUNT,
                                         "user_priv_stack");
        if (error_kurd(kurd)) return kurd;
        t->priv_stack_pages = DEFAULT_PRIVSTACK_PGS_COUNT;
    }

    u_ctx_t* u = new u_ctx_t{};
    if (u == nullptr) return mkfail(fr::UCTX_ALLOC_FAIL);

    __builtin_memset(&u->xtd_ctx, 0, sizeof u->xtd_ctx);
    if (fred_support_catch_bit) {
        /* FRED 路径：eretu 读 fred_complex。CS/SS 仍是 ring3 选择子。 */
        u->xtd_ctx.core_ctx.fred.rip    = entry;
        u->xtd_ctx.core_ctx.fred.cs     = (uint64_t(U_cs_idx) << 3) | 3;
        u->xtd_ctx.core_ctx.fred.rflags = INIT_DEFAULT_RFLAGS;
        u->xtd_ctx.core_ctx.fred.rsp    = stack_top;
        u->xtd_ctx.core_ctx.fred.ss     = (uint64_t(U_ds_ss_idx) << 3) | 3;
    } else {
        u->xtd_ctx.core_ctx.idtctx.iret.rip    = entry;
        u->xtd_ctx.core_ctx.idtctx.iret.cs     = (uint64_t(U_cs_idx) << 3) | 3;
        u->xtd_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;
        u->xtd_ctx.core_ctx.idtctx.iret.rsp    = stack_top;
        u->xtd_ctx.core_ctx.idtctx.iret.ss     = (uint64_t(U_ds_ss_idx) << 3) | 3;
    }
    u->as = p->as;
    u->proc = p;
    // 0.1 起：FPU/TLS 字段按任务保存；xcr0/cr4 已剪枝为 boot 全局，
    // DR 未启用（见 task.h 的字段注释）。
    u->fs_base    = 0;
    u->gs_base    = 0;
    u->xsave_area = nullptr;
    u->xsave_size = 0;
    u->as_ref_held = true;    // 0.1：每个用户线程持一份 AS 引用

    t->uctx = u;
    t->choose = task::ctx_choose::u_ctx;
    t->task_class = task::task_class_t::user;
    u->as->add_ref();          // 0.1：leader 持一份 AS 引用（refcount 0 → 1）

    KURD_t ok = kthreads_default_kurd();
    ok.result = result_code::SUCCESS;
    ok.level = level_code::INFO;
    ok.event_code = ev::EVENT_CODE_TASK_LAUNCH;
    return ok;
}

/* 0.1 thread_spawn：用户 thread_ctx → 入口帧（IDT / FRED 双路径）。
 *
 * 设计依据：spawn_thread_process_draft.md §3.3。
 *   · 入口 rflags 写死 INIT_DEFAULT_RFLAGS(0x202)，不从结构读；
 *   · 全部 GPR 按用户给定值落地（支持原子上下文指派 / 协程迁移）；
 *   · 两种模式都写 uctx->{fs_base,gs_base}；xsave_area 保持 nullptr（#NM 懒分配）。
 *   · 不在这里做地址合法性校验——调用方（syscall）已校验，非法值到达即内核 bug。
 */
void task_build_user_entry_frame(task* t, const sparrow_thread_ctx* u,
                                 bool fred_mode)
{
    if (t == nullptr || t->uctx == nullptr || u == nullptr) return;

    x64_standard_context_v2& f = t->uctx->xtd_ctx;
    __builtin_memset(&f, 0, sizeof f);

    f.rax = u->rax;
    f.rbx = u->rbx;
    f.rcx = u->rcx;
    f.rdx = u->rdx;
    f.rsi = u->rsi;
    f.rdi = u->rdi;
    f.r8  = u->r8;
    f.r9  = u->r9;
    f.r10 = u->r10;
    f.r11 = u->r11;
    f.r12 = u->r12;
    f.r13 = u->r13;
    f.r14 = u->r14;
    f.r15 = u->r15;
    f.rbp = u->rbp;

    if (fred_mode) {
        f.core_ctx.fred.rip    = u->rip;
        f.core_ctx.fred.cs     = (uint64_t(U_cs_idx) << 3) | 3;
        f.core_ctx.fred.rflags = INIT_DEFAULT_RFLAGS;
        f.core_ctx.fred.rsp    = u->rsp;
        f.core_ctx.fred.ss     = (uint64_t(U_ds_ss_idx) << 3) | 3;
    } else {
        f.core_ctx.idtctx.num.vec          = x86_softinterrupt_abi::USER_ABI_ENTER;
        f.core_ctx.idtctx.iret.rip         = u->rip;
        f.core_ctx.idtctx.iret.cs          = (uint64_t(U_cs_idx) << 3) | 3;
        f.core_ctx.idtctx.iret.rflags      = INIT_DEFAULT_RFLAGS;
        f.core_ctx.idtctx.iret.rsp         = u->rsp;
        f.core_ctx.idtctx.iret.ss          = (uint64_t(U_ds_ss_idx) << 3) | 3;
    }

    t->uctx->fs_base    = u->fs_base;
    t->uctx->gs_base    = u->gs_base;
    t->uctx->xsave_area = nullptr;
    t->uctx->xsave_size = 0;
}

KURD_t user_task_launch(task* t, uint32_t pid)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::task_launch_results::FAIL_REASONS;

    auto mkfail = [](uint16_t reason) -> KURD_t {
        KURD_t k = kthreads_default_kurd();
        k.result = result_code::FAIL;
        k.level = level_code::ERROR;
        k.event_code = Scheduler::KTHREADS_EVENTS::EVENT_CODE_TASK_LAUNCH;
        k.reason = reason;
        return k;
    };

    if (t == nullptr || t->get_tid() == INVALID_TID) return mkfail(fr::INVALID_TID);
    // 身份必须已声明（fail-safe：漏写身份的线程不发布）。必须在 set_ready 发布点之前。
    if (t->task_class == task::task_class_t::unset) return mkfail(fr::TASK_CLASS_UNSET);
    if (t->choose != task::ctx_choose::u_ctx) return mkfail(fr::NOT_USER_CTX);
    if (t->uctx == nullptr) return mkfail(fr::NULL_UCTX);

    uint64_t rip = 0, rsp = 0, cs = 0;
    if (fred_support_catch_bit) {
        rip = t->uctx->xtd_ctx.core_ctx.fred.rip;
        rsp = t->uctx->xtd_ctx.core_ctx.fred.rsp;
        cs  = t->uctx->xtd_ctx.core_ctx.fred.cs;
    } else {
        const auto& ir = t->uctx->xtd_ctx.core_ctx.idtctx.iret;
        rip = ir.rip;
        rsp = ir.rsp;
        cs  = ir.cs;
    }
    if ((cs & 0x3) != 0x3) return mkfail(fr::NOT_USER_CTX);
    if (rip == 0 || rsp == 0 ||
        is_addr_kernel_address((void*)rip) ||
        is_addr_kernel_address((void*)rsp) ||
        (rsp & 0xF) != 0) {
        return mkfail(fr::TARGET_NOT_USER_ADDR);
    }

    if (t->affinity != 0) {
        if (pid >= 64 || (t->affinity & (1ull << pid)) == 0)
            return mkfail(fr::LAUNCH_CPU_NOT_IN_AFFINITY);
    }

    per_processor_scheduler* target = get_other_scheduler(pid);
    if (target == nullptr) return mkfail(fr::STATE_TRANSITION_FAIL);

    {
        spinlock_interrupt_about_guard g(t->task_lock);
        if (!t->set_ready()) return mkfail(fr::STATE_TRANSITION_FAIL);
    }

    KURD_t kurd;
    {
        spinlock_interrupt_about_guard g(target->sched_lock);
        kurd = target->insert_ready_task(t, false);
    }
    return kurd;
}

