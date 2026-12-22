/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupts/user_fault.cpp — ring3 异常终止策略（0.1 线程语义）
 *
 * 2026-12-08 从 exceptions_handler.cpp 拆出（该文件 520 行 / 28 个函数，
 * 混着 20+ 向量桩与路由器）。2026-12-10（M-7T）改为线程级结算：
 * 留证 → 只写本线程退出码/终止现场 → thread_count 原子递减、归零者才写
 * process 级 termination / zombie → 释放本线程 AS 引用 → 切走收尸。
 * ════════════════════════════════════════════════════════════════════════ */

#include "arch/x86_64/Interrupt_system/user_fault.h"

#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/cpuid_intel.h"

#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "debug/wraith_probe.h"       // WRAITH 首帧留证
#include "util/OS_utils.h"
#include "util/lock.h"

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/per_processor_scheduler.h"   // get_self_scheduler
#include "arch/x86_64/Interrupt_system/exc_stats.h"
#include "user/group_terminate.h"      // 组终止：fault 与 exit_group 共享核心
#include "user/uproc.h"                // uproc::errno_name（kill why 符号名）

namespace {

const char* fault_why_name(int32_t why)
{
    return (why != 0) ? uproc::errno_name((int)why) : "-";
}

/* 故障 kill 诊断暂存进 process->termination（kill_tag / kill_why）。
 * 只锁先手：termination_locked 之后不覆盖；group_terminate_main 的 fault
 * 快照会在 threads_lock 内取走这两项并随 rec 写入权威记录。 */
void record_fault_kill_diag(process* p, const char* tag, int32_t why)
{
    if (p == nullptr) return;
    spinlock_interrupt_about_guard g(p->threads_lock);
    if (!p->termination_locked) {
        p->termination.kill_tag = tag;
        p->termination.kill_why = why;
    }
}

/* ────────────────────────────────────────────────────────────────────────
 * ring3 故障的线程级结算（0.1 1 process : N task，T1）
 *
 * 与 do_thread_exit 同一套记账，**只退当前线程**：
 *   1) 本线程：exit_status / termination 不写进程字段；priv_ctx.rdi 与
 *      uctx 副本同步 128+vec；
 *   2) task_lock 内结算离线时间片 + set_zombie；
 *   3) threads_lock 内原子递减 thread_count；**归零者才**写 process 级
 *      exit_status / termination / zombie（最后一条终止原因生效）；
 *   4) 释放本线程的 AS 引用（as_ref_held 只放一次）。
 *
 * 锁序：task_lock 与 process::threads_lock 不嵌套（先放 task_lock 再取
 * threads_lock）；thread_count 本身用原子，读侧无需持锁。
 *
 * T1 取舍（进程级 termination 只有一条）：最后退出的线程决定 kind/status。
 *   · 前面的线程正常 exit、最后一个 fault → 记 fault；
 *   · 前面的线程 fault、最后一个正常 exit → 记 exited（fault 现场仍可在
 *     该线程的 priv_ctx / 串口 USER-FAULT 留证里查到）。
 * 真「任一线程 fault 即整组 fault」需要信号系统，属 T2。
 * ──────────────────────────────────────────────────────────────────────── */
[[maybe_unused]] uint64_t settle_user_thread_fault(task* t, process* p, uint8_t vec,
                                  uint32_t errcode, uint64_t cr2, bool cr2_valid,
                                  uint64_t rip, x64_standard_context_v2* frame)
{
    const uint64_t status = 128ull + vec;

    t->exit_status = status;
    t->priv_ctx.rdi = status;
    if (t->uctx != nullptr) t->uctx->xtd_ctx.rdi = status;

    bool ok = false;
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        t->task_event_shift(task::event_type_t::offline);
        ok = t->set_zombie();
    }
    if (!ok) {
        panic_v2(frame,
                 "user fault: set_zombie rejected state (vec=%u tid=%llx)",
                 (unsigned)vec, (unsigned long long)t->get_tid());
    }

    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        const uint32_t rem = __atomic_sub_fetch(&p->thread_count, 1u,
                                                __ATOMIC_ACQ_REL);
        if (rem == 0) {
            p->exit_status         = status;
            p->termination.kind    = (uint8_t)termination_kind_t::fault;
            p->termination.vector  = vec;
            p->termination.errcode = errcode;
            p->termination.address = cr2_valid ? cr2 : 0;
            p->termination.rip     = rip;
            p->zombie              = true;
        }
    }

    if (t->uctx != nullptr && t->uctx->as_ref_held) {
        t->uctx->as_ref_held = false;
        t->uctx->as->put_ref();
    }

    return status;
}

}  // namespace

[[noreturn]] void user_fault_kill(const char* tag, uint8_t vec,
                                         x64_standard_context_v2* frame,
                                         uint64_t errcode, uint64_t cr2,
                                         bool cr2_valid, int32_t why)
{
    const uint64_t cs   = IDT_CS(frame);
    const uint64_t rip  = IDT_RIP(frame);
    const uint64_t rsp  = IDT_RSP(frame);
    const uint64_t ss   = IDT_SS(frame);
    const uint64_t rfl  = IDT_RFLAGS(frame);

    // 汇编入口已把 GS 换回内核区（IDT：EXCEPTION_ENTRY* 的 swapgs；
    // FRED：事件交付时硬件用 IA32_KERNEL_GS_BASE 换基址），
    // 所以这里的 read_gs_u64 读的是本核 gs_complex，不会碰用户 GS。
    const uint64_t tid = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    // pid / PCB 只做「只读反查」：task 指针先过内核高半区自证，uctx/proc 逐级
    // 判空。拿不到 PCB 就没有可标死的对象 —— 这类情况只能回到 panic 留证。
    uint64_t pid = 0;
    uint32_t pid_ok = 0;
    task* t = nullptr;
    process* p = nullptr;
    if (tid != 0 && wraith::kernel_va_ok((const void*)(uint64_t)tid)) {
        t = (task*)(uint64_t)tid;
        if (t->uctx != nullptr && t->uctx->proc != nullptr) {
            p = t->uctx->proc;
            pid = p->pid;
            pid_ok = 1;
        }
    }

    // 1) 中断黑匣子留证（与内核态 #PF/#GP 同一格式，便于事后 grep 对照）
    wraith::log_exc_frame(tag, frame, errcode, cr2_valid ? cr2 : 0);

    // 2) 串口/屏幕留证：USER-FAULT 前缀是本条纪律的检索锚点。
    //    级别从 FATAL 降为 ERROR：这不是内核致命错误，是进程级事件。
    pr_err("[USER-FAULT] vec=%u err=%llx cr2=%llx rip=%llx rsp=%llx "
           "cs=%llx ss=%llx rflags=%llx tid=%llx pid=%llu pid_ok=%u "
           "tag=%s why=%d(%s)\n",
           (unsigned)vec, (unsigned long long)errcode,
           (unsigned long long)(cr2_valid ? cr2 : ~0ULL),
           (unsigned long long)rip, (unsigned long long)rsp,
           (unsigned long long)cs, (unsigned long long)ss,
           (unsigned long long)rfl, (unsigned long long)tid,
           (unsigned long long)pid, (unsigned)pid_ok,
           (tag != nullptr) ? tag : "-", (int)why, fault_why_name(why));

    if (p == nullptr) {
        // 没有可标死的进程（内核线程 / uctx 已被拆）：不能假装能恢复。
        panic_v2(frame,
                 "user_context fault without a valid process (vec=%u) "
                 "[USER-FAULT: cannot attribute to a PCB]",
                 (unsigned)vec);
    }

    // 3) per-CPU 记账：向量计数 + 最近一次斩杀现场（excstat 可查）
    excstats::record_user_kill(tid, vec, errcode, rip,
                               cr2_valid ? cr2 : 0);

    // 4) 组终止（terminate 草案 §7.6）：把用户帧与 fault 现场存进 task/uctx，
    //    切到 priv shadow 上下文后由 group_terminate_main → do_group_terminate
    //    统一发起（与 exit_group 同源）。异常上下文不做广播 / 结算。
    if (t->uctx != nullptr) t->uctx->xtd_ctx = *frame;
    t->fault_vec       = vec;
    t->fault_err       = (uint32_t)errcode;
    t->fault_cr2       = cr2;
    t->fault_rip       = rip;
    t->fault_cr2_valid = cr2_valid;
    record_fault_kill_diag(p, tag, why);

    pr_notice("[USER-KILL] tid=%llx pid=%llu vec=%u -> group terminate via shadow\n",
              (unsigned long long)tid, (unsigned long long)pid, (unsigned)vec);

    user_prepare_group_terminate_redirect(t);
    asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
    t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

    panic_v2(frame, "fault shadow atomic_load returned (vec=%u)", (unsigned)vec);
}

/* ────────────────────────────────────────────────────────────────────────
 * 无 raw frame 的同一终止语义（UMMU #PF 上呼使用）。
 *
 * 现场来源换成 t->uctx->xtd_ctx：用户 iret 帧已在 raw #PF body 里存好，
 * 这里没有 x64_standard_context_v2 可交给 wraith::log_exc_frame（不伪造）。
 * 记账、写 PCB、标死、调度与 user_fault_kill 逐字段对应。
 * ──────────────────────────────────────────────────────────────────────── */
[[noreturn]] void user_fault_kill_from_uctx(const char* tag, task* t, uint8_t vec,
                                            uint64_t errcode, uint64_t cr2,
                                            bool cr2_valid, int32_t why)
{

    if (t == nullptr || t->uctx == nullptr) {
        panic_v2(nullptr,
                 "user_fault_kill_from_uctx: null task/uctx (vec=%u) "
                 "[USER-FAULT: cannot attribute to a PCB]",
                 (unsigned)vec);
    }

    const iret_complex_context& iret = t->uctx->xtd_ctx.core_ctx.idtctx.iret;
    const uint64_t rip = iret.rip;
    const uint64_t rsp = iret.rsp;
    const uint64_t cs  = iret.cs;
    const uint64_t ss  = iret.ss;
    const uint64_t rfl = iret.rflags;
    const uint64_t tid = t->get_tid();

    process* p = t->uctx->proc;

    // 1) 串口/屏幕留证：检索锚点与 user_fault_kill 一致。
    pr_err("[USER-FAULT] vec=%u err=%llx cr2=%llx rip=%llx rsp=%llx "
           "cs=%llx ss=%llx rflags=%llx tid=%llx pid=%llu pid_ok=%u "
           "tag=%s why=%d(%s)\n",
           (unsigned)vec, (unsigned long long)errcode,
           (unsigned long long)(cr2_valid ? cr2 : ~0ULL),
           (unsigned long long)rip, (unsigned long long)rsp,
           (unsigned long long)cs, (unsigned long long)ss,
           (unsigned long long)rfl, (unsigned long long)tid,
           (unsigned long long)(p != nullptr ? p->pid : 0),
           (unsigned)(p != nullptr ? 1 : 0),
           (tag != nullptr) ? tag : "-", (int)why, fault_why_name(why));

    if (p == nullptr) {
        panic_v2(nullptr,
                 "user_context fault without a valid process (vec=%u) "
                 "[USER-FAULT: cannot attribute to a PCB]",
                 (unsigned)vec);
    }

    // 2) per-CPU 记账：与硬件异常路径同口径。
    excstats::record_user_kill(tid, vec, errcode, rip,
                               cr2_valid ? cr2 : 0);

    // 3) 组终止：现场已在 uctx->xtd_ctx；填 fault 字段后切 priv shadow，
    //    由 group_terminate_main → do_group_terminate 统一发起。
    t->fault_vec       = vec;
    t->fault_err       = (uint32_t)errcode;
    t->fault_cr2       = cr2;
    t->fault_rip       = rip;
    t->fault_cr2_valid = cr2_valid;
    record_fault_kill_diag(p, tag, why);

    pr_notice("[USER-KILL] tid=%llx pid=%llu vec=%u -> group terminate via shadow\n",
              (unsigned long long)tid, (unsigned long long)p->pid, (unsigned)vec);

    user_prepare_group_terminate_redirect(t);
    asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
    t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

    panic_v2(nullptr, "fault shadow atomic_load returned (vec=%u)", (unsigned)vec);
}

